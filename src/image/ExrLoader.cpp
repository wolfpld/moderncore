#include <vector>

#include <ImfChromaticities.h>
#include <ImfRgbaFile.h>
#include <ImfStandardAttributes.h>
#include <lcms2.h>

#include "contrib/half.hpp"

#include "BitmapAccumSink.hpp"
#include "ExrLoader.hpp"
#include "RowSink.hpp"
#include "TonemappingSink.hpp"
#include "util/Bitmap.hpp"
#include "util/BitmapHdr.hpp"
#include "util/Colorspace.hpp"
#include "util/DataBuffer.hpp"
#include "util/FileWrapper.hpp"
#include "util/Panic.hpp"
#include "util/TaskDispatch.hpp"
#include "util/Tonemapper.hpp"

static void FixAlpha( half_float::half* ptr, size_t sz )
{
    if( !sz ) return;
    ptr += 3;
    do
    {
        *ptr = 1;
        ptr += 4;
    }
    while( --sz );
}

class ExrStream : public Imf::IStream
{
public:
    explicit ExrStream( std::shared_ptr<FileWrapper>&& file )
        : Imf::IStream( "<unknown>" )
        , m_file( std::move( file ) )
    {
        fseek( *m_file, 0, SEEK_SET );
    }

    bool isMemoryMapped() const override { return false; }
    bool read( char c[], int n ) override { fread( c, 1, n, *m_file ); return !feof( *m_file ); }
    uint64_t tellg() override { return ftell( *m_file ); }
    void seekg( uint64_t pos ) override { fseek( *m_file, pos, SEEK_SET ); }

private:
    std::shared_ptr<FileWrapper> m_file;
};

struct ExrThreadSetter
{
    ExrThreadSetter()
    {
        Imf::setGlobalThreadCount( std::max( 1u, std::thread::hardware_concurrency() ) );
    }
};

ExrLoader::ExrLoader( std::shared_ptr<FileWrapper> file, ToneMap::Operator tonemap, TaskDispatch* td )
    : m_td( td )
    , m_tonemap( tonemap )
{
    static ExrThreadSetter setter;

    try
    {
        m_stream = std::make_unique<ExrStream>( std::move( file ) );
        m_exr = std::make_unique<Imf::RgbaInputFile>( *m_stream );
        m_valid = true;
    }
    catch( const std::exception& )
    {
        m_valid = false;
    }
}

class ExrBuffer : public Imf::IStream
{
public:
    explicit ExrBuffer( std::shared_ptr<DataBuffer>&& buffer )
        : Imf::IStream( "<unknown>" )
        , m_buffer( std::move( buffer ) )
        , m_pos( 0 )
    {
    }

    bool isMemoryMapped() const override { return false; }
    bool read( char c[], int n ) override
    {
        const auto sz = std::min<size_t>( n, m_buffer->size() - m_pos );
        memcpy( c, m_buffer->data() + m_pos, sz );
        m_pos += sz;
        return m_pos < m_buffer->size();
    }
    uint64_t tellg() override { return m_pos; }
    void seekg( uint64_t pos ) override { m_pos = pos; }

private:
    std::shared_ptr<DataBuffer> m_buffer;
    size_t m_pos;
};

ExrLoader::ExrLoader( std::shared_ptr<DataBuffer> buffer, ToneMap::Operator tonemap, TaskDispatch* td )
    : m_td( td )
    , m_tonemap( tonemap )
{
    static ExrThreadSetter setter;

    try
    {
        m_stream = std::make_unique<ExrBuffer>( std::move( buffer ) );
        m_exr = std::make_unique<Imf::RgbaInputFile>( *m_stream );
        m_valid = true;
    }
    catch( const std::exception& )
    {
        m_valid = false;
    }
}

ExrLoader::~ExrLoader()
{
}

bool ExrLoader::IsValidSignature( const uint8_t* buf, size_t size )
{
    if( size < 4 ) return false;
    return memcmp( buf, "\x76\x2f\x31\x01", 4 ) == 0;
}

bool ExrLoader::IsValid() const
{
    return m_valid;
}

std::unique_ptr<Bitmap> ExrLoader::Load()
{
    BitmapAccumSink acc;
    TonemappingSink tone( acc, m_tonemap, m_td );
    if( !LoadChunksHdr( tone, Colorspace::BT709 ) ) return nullptr;
    return acc.TakeBitmap();
}

std::unique_ptr<BitmapHdr> ExrLoader::LoadHdr( Colorspace colorspace )
{
    BitmapAccumSink sink;
    if( !LoadChunksHdr( sink, colorspace ) ) return nullptr;
    return sink.TakeBitmapHdr();
}

bool ExrLoader::LoadChunksHdr( RowSink& sink, Colorspace colorspace )
{
    CheckPanic( m_exr, "Invalid EXR file" );
    CheckPanic( colorspace == Colorspace::BT709 || colorspace == Colorspace::BT2020, "Invalid colorspace" );

    const auto dw = m_exr->dataWindow();
    const auto width = dw.max.x - dw.min.x + 1;
    const auto height = dw.max.y - dw.min.y + 1;
    if( width < 1 || height < 1 )
    {
        mclog( LogLevel::Error, "EXR: empty or inverted data window" );
        sink.Abort();
        return false;
    }

    cmsHTRANSFORM transform = nullptr;
    cmsHPROFILE profileIn = nullptr;
    cmsHPROFILE profileOut = nullptr;
    std::vector<Imf::Rgba> chunkBuf;
    std::vector<half_float::half> out;
    try
    {
        const auto chroma = m_exr->header().findTypedAttribute<OPENEXR_IMF_INTERNAL_NAMESPACE::ChromaticitiesAttribute>( "chromaticities" );
        const bool fastPath = !chroma && colorspace == Colorspace::BT709;

        if( !sink.Begin( width, height, colorspace, 0, true ) )
        {
            sink.Abort();
            return false;
        }

        if( !fastPath )
        {
            cmsToneCurve* linear = cmsBuildGamma( nullptr, 1 );
            cmsToneCurve* linear3[3] = { linear, linear, linear };
            if( chroma )
            {
                const auto neutral = m_exr->header().findTypedAttribute<IMATH_NAMESPACE::V2f>( "adoptedNeutral" );
                const auto white = neutral ? cmsCIExyY { neutral->x, neutral->y, 1 } : cmsCIExyY { 0.3127f, 0.329f, 1 };
                const cmsCIExyYTRIPLE primaries = {
                    { chroma->value().red.x, chroma->value().red.y, 1 },
                    { chroma->value().green.x, chroma->value().green.y, 1 },
                    { chroma->value().blue.x, chroma->value().blue.y, 1 }
                };
                profileIn = cmsCreateRGBProfile( &white, &primaries, linear3 );
                profileOut = cmsCreateRGBProfile( &white709, colorspace == Colorspace::BT709 ? &primaries709 : &primaries2020, linear3 );
            }
            else
            {
                profileIn = cmsCreateRGBProfile( &white709, &primaries709, linear3 );
                profileOut = cmsCreateRGBProfile( &white709, &primaries2020, linear3 );
            }
            transform = cmsCreateTransform( profileIn, TYPE_RGBA_HALF_FLT, profileOut, TYPE_RGBA_HALF_FLT, INTENT_PERCEPTUAL, 0 );
            cmsFreeToneCurve( linear );
            if( !transform )
            {
                mclog( LogLevel::Warning, "EXR: color transform unavailable for declared chromaticities, left uncorrected" );
                if( profileIn )
                {
                    cmsCloseProfile( profileIn );
                    profileIn = nullptr;
                }
                if( profileOut )
                {
                    cmsCloseProfile( profileOut );
                    profileOut = nullptr;
                }
            }
        }

        const auto chunkBudget = (int64_t)( 1024 * 1024 ) / std::max( int64_t( width ) * 8, int64_t( 1 ) );
        const uint32_t chunkRows = (uint32_t)std::max<int64_t>( 1, std::min<int64_t>( height, chunkBudget ) );

        chunkBuf.resize( (size_t)width * chunkRows );
        if( !fastPath && transform ) out.resize( (size_t)width * 4 * chunkRows );

        for( int y = 0; y < height; y += chunkRows )
        {
            const int n = std::min<int>( chunkRows, height - y );
            const int scanFirst = dw.min.y + y;
            m_exr->setFrameBuffer( chunkBuf.data() - dw.min.x - int64_t( scanFirst ) * width, 1, width );
            m_exr->readPixels( scanFirst, scanFirst + n - 1 );

            if( fastPath || !transform )
            {
                FixAlpha( (half_float::half*)chunkBuf.data(), (size_t)width * n );
                sink.Push( chunkBuf.data(), n );
            }
            else
            {
                auto dst = out.data();
                if( m_td )
                {
                    auto src = chunkBuf.data();
                    size_t sz = (size_t)width * n;
                    size_t off = 0;
                    while( sz > 0 )
                    {
                        const auto chunk = std::min( sz, size_t( 16 * 1024 ) );
                        m_td->Queue( [src, dst, off, chunk, transform] {
                            cmsDoTransform( transform, src + off, dst + off * 4, chunk );
                            FixAlpha( dst + off * 4, chunk );
                        } );
                        off += chunk;
                        sz -= chunk;
                    }
                    m_td->Sync();
                }
                else
                {
                    cmsDoTransform( transform, chunkBuf.data(), dst, (size_t)width * n );
                    FixAlpha( dst, (size_t)width * n );
                }
                sink.Push( dst, n );
            }
        }

        sink.Finish();

        if( transform ) cmsDeleteTransform( transform );
        if( profileIn ) cmsCloseProfile( profileIn );
        if( profileOut ) cmsCloseProfile( profileOut );

        return true;
    }
    catch( const std::exception& ex )
    {
        mclog( LogLevel::Error, "EXR: chunk decode failed: %s", ex.what() );
        if( m_td ) m_td->Sync();
        if( transform ) cmsDeleteTransform( transform );
        if( profileIn ) cmsCloseProfile( profileIn );
        if( profileOut ) cmsCloseProfile( profileOut );
        sink.Abort();
        return false;
    }
}
