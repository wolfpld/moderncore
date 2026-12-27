#include <algorithm>
#include <array>
#include <limits>
#include <lcms2.h>
#include <math.h>
#include <memory>
#include <png.h>
#include <stdexcept>
#include <string.h>
#include <vector>
#include <zlib.h>

#include "contrib/half.hpp"

#include "BitmapAccumSink.hpp"
#include "PngLoader.hpp"
#include "RowSink.hpp"
#include "TiffReader.hpp"
#include "TonemappingSink.hpp"
#include "util/Bitmap.hpp"
#include "util/BitmapAnim.hpp"
#include "util/BitmapHdr.hpp"
#include "util/MemoryBuffer.hpp"
#include "util/Colorspace.hpp"
#include "util/FileBuffer.hpp"
#include "util/FileWrapper.hpp"
#include "util/HalfConv.hpp"
#include "util/HdrEotf.hpp"
#include "util/IccTransform.hpp"
#include "util/Panic.hpp"
#include "util/PixelBytes.hpp"
#include "util/TransferCurve.hpp"

PngLoader::PngLoader( const std::shared_ptr<FileWrapper>& file, ToneMap::Operator tonemap, TaskDispatch* td )
    : PngLoader( std::make_shared<FileBuffer>( file ), tonemap, td )
{
}

PngLoader::PngLoader( std::shared_ptr<DataBuffer> buf, ToneMap::Operator tonemap, TaskDispatch* td )
    : m_td( td ), m_tonemap( tonemap )
{
    if( buf->size() < 8 ) return;
    if( png_sig_cmp( (png_const_bytep)buf->data(), 0, 8 ) != 0 ) return;
    m_buf = std::move( buf );
    m_offset = 8;
}

bool PngLoader::IsValidSignature( const uint8_t* buf, size_t size )
{
    if( size < 8 ) return false;
    if( png_sig_cmp( (png_const_bytep)buf, 0, 8 ) != 0 ) return false;
    return true;
}

bool PngLoader::IsValid() const
{
    return m_buf != nullptr;
}

namespace
{

struct PngError : std::runtime_error
{
    explicit PngError( const char* msg ) : std::runtime_error( msg ) {}
};

void PngThrow( png_structp, png_const_charp msg )
{
    throw PngError( msg );
}

void PngWarn( png_structp, png_const_charp msg )
{
    mclog( LogLevel::Warning, "PNG warning: %s", msg );
}

template<typename F>
void WalkPngChunks( const uint8_t* buf, size_t size, F visit )
{
    size_t pos = 8;
    while( pos + 12 <= size )
    {
        uint32_t length;
        memcpy( &length, buf + pos, 4 );
        length = ntohl( length );
        if( length > size - pos - 12 ) break;  // chunk extends past the buffer
        const uint8_t* name = buf + pos + 4;
        if( !visit( name, name + 4, length ) ) break;
        if( memcmp( name, "IEND", 4 ) == 0 ) break;
        pos += 12 + length;
    }
}

uint16_t ReadBE16( const uint8_t* ptr )
{
    return uint16_t( ptr[0] ) << 8 | ptr[1];
}

uint32_t ReadBE32( const uint8_t* ptr )
{
    return uint32_t( ptr[0] ) << 24 | uint32_t( ptr[1] ) << 16 | uint32_t( ptr[2] ) << 8 | ptr[3];
}

void AppendBE32( std::vector<char>& buf, uint32_t value )
{
    buf.push_back( char( value >> 24 ) );
    buf.push_back( char( value >> 16 ) );
    buf.push_back( char( value >> 8 ) );
    buf.push_back( char( value ) );
}

bool AppendPngChunk( std::vector<char>& out, const char* name, const uint8_t* data, size_t size )
{
    if( size > std::numeric_limits<uint32_t>::max() ) return false;

    AppendBE32( out, uint32_t( size ) );
    out.insert( out.end(), name, name + 4 );

    if( size > 0 ) out.insert( out.end(), (const char*)data, (const char*)data + size );

    uLong crc = crc32( 0L, Z_NULL, 0 );
    crc = crc32( crc, (const Bytef*)name, 4 );
    if( size > 0 ) crc = crc32( crc, data, uInt( size ) );
    AppendBE32( out, uint32_t( crc ) );
    return true;
}

struct ApngFrameData
{
    uint32_t width;
    uint32_t height;
    uint32_t xOffset;
    uint32_t yOffset;
    uint16_t delayNum;
    uint16_t delayDen;
    uint8_t disposeOp;
    uint8_t blendOp;
    std::vector<uint8_t> data;
};

struct ApngChunk
{
    char name[4];
    std::vector<uint8_t> data;
};

struct ApngInfo
{
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t numFrames = 0;
    uint32_t numPlays = 0;
    uint8_t bitDepth = 0;
    uint8_t colorType = 0;
    uint8_t compression = 0;
    uint8_t filter = 0;
    uint8_t interlace = 0;
    std::vector<ApngChunk> chunks;
    std::vector<ApngFrameData> frames;
};

bool IsFrameColorChunk( const uint8_t* name )
{
    return memcmp( name, "PLTE", 4 ) == 0 ||
           memcmp( name, "tRNS", 4 ) == 0 ||
           memcmp( name, "iCCP", 4 ) == 0 ||
           memcmp( name, "sRGB", 4 ) == 0 ||
           memcmp( name, "gAMA", 4 ) == 0 ||
           memcmp( name, "cHRM", 4 ) == 0 ||
           memcmp( name, "cICP", 4 ) == 0;
}

bool ParseApng( const uint8_t* buf, size_t size, ApngInfo& info )
{
    if( size < 8 || memcmp( buf, "\x89PNG\r\n\x1a\n", 8 ) != 0 ) return false;

    size_t pos = 8;
    bool seenHeader = false;
    bool seenActl = false;
    bool seenIdat = false;
    bool firstFrameUsesIdat = false;
    uint32_t expectedSequence = 0;

    while( pos + 12 <= size )
    {
        const uint32_t length = ReadBE32( buf + pos );
        if( length > size - pos - 12 ) return false;

        const uint8_t* name = buf + pos + 4;
        const uint8_t* data = buf + pos + 8;

        uLong crc = crc32( 0L, Z_NULL, 0 );
        crc = crc32( crc, name, 4 );
        if( length > 0 ) crc = crc32( crc, data, uInt( length ) );
        if( uint32_t( crc ) != ReadBE32( data + length ) ) return false;

        pos += 12 + length;

        if( memcmp( name, "IHDR", 4 ) == 0 )
        {
            if( seenHeader || length != 13 ) return false;
            info.width = ReadBE32( data );
            info.height = ReadBE32( data + 4 );
            if( info.width == 0 || info.height == 0 ) return false;
            info.bitDepth = data[8];
            info.colorType = data[9];
            info.compression = data[10];
            info.filter = data[11];
            info.interlace = data[12];
            seenHeader = true;
        }
        else if( memcmp( name, "acTL", 4 ) == 0 )
        {
            if( !seenHeader || seenActl || seenIdat || length != 8 ) return false;
            info.numFrames = ReadBE32( data );
            info.numPlays = ReadBE32( data + 4 );
            if( info.numFrames == 0 ) return false;
            seenActl = true;
        }
        else if( memcmp( name, "fcTL", 4 ) == 0 )
        {
            if( !seenHeader || !seenActl || length != 26 ) return false;
            if( ReadBE32( data ) != expectedSequence++ ) return false;

            ApngFrameData frame {};
            frame.width = ReadBE32( data + 4 );
            frame.height = ReadBE32( data + 8 );
            frame.xOffset = ReadBE32( data + 12 );
            frame.yOffset = ReadBE32( data + 16 );
            frame.delayNum = ReadBE16( data + 20 );
            frame.delayDen = ReadBE16( data + 22 );
            frame.disposeOp = data[24];
            frame.blendOp = data[25];

            if( frame.width == 0 || frame.height == 0 ) return false;
            if( frame.disposeOp > 2 || frame.blendOp > 1 ) return false;
            if( uint64_t( frame.xOffset ) + frame.width > info.width ||
                uint64_t( frame.yOffset ) + frame.height > info.height ) return false;

            info.frames.push_back( std::move( frame ) );
            if( !seenIdat && info.frames.size() == 1 ) firstFrameUsesIdat = true;
        }
        else if( memcmp( name, "IDAT", 4 ) == 0 )
        {
            if( !seenHeader ) return false;
            seenIdat = true;
            if( firstFrameUsesIdat && info.frames.size() == 1 )
            {
                auto& frameData = info.frames[0].data;
                frameData.insert( frameData.end(), data, data + length );
            }
        }
        else if( memcmp( name, "fdAT", 4 ) == 0 )
        {
            if( !seenHeader || !seenActl || info.frames.empty() || length < 4 ) return false;
            if( ReadBE32( data ) != expectedSequence++ ) return false;

            auto& frameData = info.frames.back().data;
            frameData.insert( frameData.end(), data + 4, data + length );
        }
        else if( memcmp( name, "IEND", 4 ) == 0 )
        {
            break;
        }
        else if( !seenIdat && seenHeader && IsFrameColorChunk( name ) )
        {
            ApngChunk chunk;
            memcpy( chunk.name, name, 4 );
            chunk.data.assign( data, data + length );
            info.chunks.push_back( std::move( chunk ) );
        }
    }

    if( !seenHeader || !seenActl ) return false;
    if( info.frames.size() != info.numFrames ) return false;
    for( const auto& frame : info.frames )
    {
        if( frame.data.empty() ) return false;
    }
    return true;
}

std::vector<char> BuildFramePng( const ApngInfo& info, const ApngFrameData& frame )
{
    std::vector<char> out;
    out.reserve( 128 + frame.data.size() );

    static constexpr char signature[] = "\x89PNG\r\n\x1a\n";
    out.insert( out.end(), signature, signature + 8 );

    std::array<uint8_t, 13> ihdr;
    ihdr[0] = uint8_t( frame.width >> 24 );
    ihdr[1] = uint8_t( frame.width >> 16 );
    ihdr[2] = uint8_t( frame.width >> 8 );
    ihdr[3] = uint8_t( frame.width );
    ihdr[4] = uint8_t( frame.height >> 24 );
    ihdr[5] = uint8_t( frame.height >> 16 );
    ihdr[6] = uint8_t( frame.height >> 8 );
    ihdr[7] = uint8_t( frame.height );
    ihdr[8] = info.bitDepth;
    ihdr[9] = info.colorType;
    ihdr[10] = info.compression;
    ihdr[11] = info.filter;
    ihdr[12] = info.interlace;

    if( !AppendPngChunk( out, "IHDR", ihdr.data(), ihdr.size() ) ) return {};
    for( const auto& chunk : info.chunks )
    {
        if( !AppendPngChunk( out, chunk.name, chunk.data.data(), chunk.data.size() ) ) return {};
    }
    if( !AppendPngChunk( out, "IDAT", frame.data.data(), frame.data.size() ) ) return {};
    if( !AppendPngChunk( out, "IEND", nullptr, 0 ) ) return {};

    return out;
}

void BlendOver( uint8_t* dst, const uint8_t* src )
{
    const uint32_t sa = src[3];
    if( sa == 0 ) return;
    if( sa == 255 )
    {
        memcpy( dst, src, 4 );
        return;
    }

    const uint32_t da = dst[3];
    const uint32_t inv = 255 - sa;
    const uint32_t oaNum = sa * 255 + da * inv;
    const uint32_t oa = ( oaNum + 127 ) / 255;
    if( oa == 0 )
    {
        dst[0] = dst[1] = dst[2] = dst[3] = 0;
        return;
    }

    for( int c = 0; c < 3; c++ )
    {
        const uint32_t num = uint32_t( src[c] ) * sa * 255 + uint32_t( dst[c] ) * da * inv;
        dst[c] = uint8_t( ( num + oaNum / 2 ) / oaNum );
    }
    dst[3] = uint8_t( oa );
}

int FindPngOrientation( const uint8_t* buf, size_t size )
{
    int orientation = 0;
    WalkPngChunks( buf, size, [&orientation]( const uint8_t* name, const uint8_t* data, uint32_t length )
    {
        if( memcmp( name, "eXIf", 4 ) == 0 )
        {
            const int found = FindExifOrientation( data, length );
            if( found > 0 )
            {
                orientation = found;
                return false;
            }
        }
        return true;
    } );
    return orientation;
}

cmsHPROFILE BuildCicpProfile( int primaries, int transfer )
{
    const cmsCIExyY* white = &white709;
    const cmsCIExyYTRIPLE* primariesXy = &primaries709;
    switch( primaries )
    {
    case 9:
        primariesXy = &primaries2020;
        break;
    case 11:
        primariesXy = &primariesDciP3;
        white = &whiteDciP3;
        break;
    case 12:
        primariesXy = &primariesDciP3;
        break;
    case 1:
    case 2:
        break;
    default:
        mclog( LogLevel::Error, "PNG colour primaries %d not implemented, assuming BT.709", primaries );
        break;
    }

    auto curve = BuildTransferToneCurve( transfer, "PNG" );

    cmsToneCurve* curves[3] = { curve, curve, curve };
    auto profile = cmsCreateRGBProfile( white, primariesXy, curves );
    cmsFreeToneCurve( curve );
    return profile;
}

cmsHPROFILE BuildColourProfile( png_structp png, png_infop info, int cicpPrimaries, int cicpTransfer, int cicpRange )
{
    if( cicpTransfer >= 0 )
    {
        mclog( LogLevel::Info, "PNG cICP: primaries %d, transfer %d", cicpPrimaries, cicpTransfer );
        if( cicpRange != 1 ) mclog( LogLevel::Warning, "PNG cICP narrow-range flag ignored" );
        const bool srgbSignalled = ( cicpPrimaries == 1 || cicpPrimaries == 2 ) && cicpTransfer == 13;
        return srgbSignalled ? nullptr : BuildCicpProfile( cicpPrimaries, cicpTransfer );
    }

    png_charp iccName = nullptr;
    png_bytep iccData = nullptr;
    png_uint_32 iccSize = 0;
    int compression = 0;
    int intent = 0;
    double gamma = 0;
    double wx = 0, wy = 0, rx = 0, ry = 0, gx = 0, gy = 0, bx = 0, by = 0;
    if( png_get_iCCP( png, info, &iccName, &compression, &iccData, &iccSize ) )
    {
        mclog( LogLevel::Info, "ICC profile size: %u", iccSize );
        return cmsOpenProfileFromMem( iccData, iccSize );
    }
    if( !png_get_sRGB( png, info, &intent ) && png_get_gAMA( png, info, &gamma ) )
    {
        cmsCIExyY white = { 0.3127, 0.3290, 1.0 };
        cmsCIExyYTRIPLE primaries = { { 0.64, 0.33, 1.0 }, { 0.30, 0.60, 1.0 }, { 0.15, 0.06, 1.0 } };
        if( png_get_cHRM( png, info, &wx, &wy, &rx, &ry, &gx, &gy, &bx, &by ) )
        {
            white = { wx, wy, 1.0 };
            primaries = { { rx, ry, 1.0 }, { gx, gy, 1.0 }, { bx, by, 1.0 } };
        }
        cmsToneCurve* curve = cmsBuildGamma( nullptr, (cmsFloat64Number)1.0 / gamma );
        cmsToneCurve* curves[3] = { curve, curve, curve };
        auto profile = cmsCreateRGBProfile( &white, &primaries, curves );
        cmsFreeToneCurve( curve );
        return profile;
    }
    return nullptr;
}

struct PngReadCtx
{
    png_structp png = nullptr;
    png_infop info = nullptr;
    ~PngReadCtx()
    {
        if( png ) png_destroy_read_struct( &png, &info, nullptr );
    }
};

bool IccGamutIsWide( cmsHPROFILE prof )
{
    if( cmsGetColorSpace( prof ) != cmsSigRgbData ) return false;
    const cmsCIEXYZ* wtpt = (const cmsCIEXYZ*)cmsReadTag( prof, cmsSigMediaWhitePointTag );
    const cmsCIEXYZ* col[3] = {
        (const cmsCIEXYZ*)cmsReadTag( prof, cmsSigRedColorantTag ),
        (const cmsCIEXYZ*)cmsReadTag( prof, cmsSigGreenColorantTag ),
        (const cmsCIEXYZ*)cmsReadTag( prof, cmsSigBlueColorantTag )
    };
    if( !wtpt || !col[0] || !col[1] || !col[2] ) return false;

    const cmsCIEXYZ d65 = { white709.x / white709.y, 1, (1 - white709.x - white709.y) / white709.y };
    const cmsCIExyY tri[3] = { primaries709.Red, primaries709.Green, primaries709.Blue };
    float px[3], py[3];
    for( int i = 0; i < 3; i++ )
    {
        cmsCIEXYZ native;
        if( !cmsAdaptToIlluminant( &native, wtpt, &d65, col[i] ) ) return false;
        float sum = native.X + native.Y + native.Z;
        if( !(sum > 0) ) return false;
        px[i] = float( native.X / sum );
        py[i] = float( native.Y / sum );
    }

    constexpr float margin = 0.004f;
    for( int i = 0; i < 3; i++ )
    {
        const cmsCIExyY& a = tri[i];
        const cmsCIExyY& b = tri[(i + 1) % 3];
        const float ex = b.x - a.x, ey = b.y - a.y;
        const float len = sqrtf( ex * ex + ey * ey );
        for( int k = 0; k < 3; k++ )
        {
            if( ex * (py[k] - a.y) - ey * (px[k] - a.x) < -margin * len ) return true;
        }
    }
    return false;
}

} // namespace

bool PngLoader::IsAnimated()
{
    if( !m_buf ) return false;
    m_buf->MakeReady();

    bool animated = false;
    WalkPngChunks( (const uint8_t*)m_buf->data(), m_buf->size(), [&]( const uint8_t* name, const uint8_t* data, uint32_t length )
    {
        if( memcmp( name, "acTL", 4 ) == 0 )
        {
            if( length == 8 ) animated = ReadBE32( data ) > 1;
            return false;
        }
        if( memcmp( name, "IDAT", 4 ) == 0 ) return false;
        return true;
    } );
    return animated;
}

std::unique_ptr<BitmapAnim> PngLoader::LoadAnim()
{
    if( !m_buf ) return nullptr;
    m_buf->MakeReady();

    ApngInfo info;
    if( !ParseApng( (const uint8_t*)m_buf->data(), m_buf->size(), info ) ) return nullptr;
    if( info.frames.size() <= 1 ) return nullptr;

    const int orientation = FindPngOrientation( (const uint8_t*)m_buf->data(), m_buf->size() );
    const uint64_t canvasPixels = uint64_t( info.width ) * info.height;
    if( canvasPixels > std::numeric_limits<size_t>::max() / 4 ) return nullptr;
    const size_t canvasSize = size_t( canvasPixels ) * 4;

    std::vector<uint8_t> canvas( canvasSize, 0 );
    std::vector<uint8_t> previous;
    auto anim = std::make_unique<BitmapAnim>( uint32_t( info.frames.size() ) );

    for( size_t i = 0; i < info.frames.size(); i++ )
    {
        const auto& frame = info.frames[i];

        auto png = BuildFramePng( info, frame );
        if( png.empty() )
        {
            mclog( LogLevel::Error, "APNG frame %zu couldn't be assembled", i );
            return nullptr;
        }

        auto buf = std::make_shared<MemoryBuffer>( std::move( png ) );
        PngLoader frameLoader( buf, m_tonemap, m_td );
        if( !frameLoader.IsValid() ) return nullptr;

        auto bmp = frameLoader.Load();
        if( !bmp || bmp->Width() != frame.width || bmp->Height() != frame.height )
        {
            mclog( LogLevel::Error, "APNG frame %zu decode failed", i );
            return nullptr;
        }

        const uint64_t rectPixels = uint64_t( frame.width ) * frame.height;
        if( rectPixels > std::numeric_limits<size_t>::max() / 4 ) return nullptr;
        const size_t rectBytes = size_t( rectPixels ) * 4;

        if( frame.disposeOp == 2 )
        {
            previous.resize( rectBytes );
            for( uint32_t y = 0; y < frame.height; y++ )
            {
                const size_t dstOffset = size_t( y ) * frame.width * 4;
                const size_t srcOffset = ( size_t( frame.yOffset + y ) * info.width + frame.xOffset ) * 4;
                memcpy( previous.data() + dstOffset, canvas.data() + srcOffset, size_t( frame.width ) * 4 );
            }
        }

        const uint8_t* src = bmp->Data();
        for( uint32_t y = 0; y < frame.height; y++ )
        {
            uint8_t* dst = canvas.data() + ( size_t( frame.yOffset + y ) * info.width + frame.xOffset ) * 4;
            const uint8_t* srcRow = src + size_t( y ) * frame.width * 4;
            if( frame.blendOp == 0 )
            {
                memcpy( dst, srcRow, size_t( frame.width ) * 4 );
            }
            else
            {
                for( uint32_t x = 0; x < frame.width; x++ )
                {
                    BlendOver( dst + x * 4, srcRow + x * 4 );
                }
            }
        }

        auto out = std::make_shared<Bitmap>( info.width, info.height, orientation );
        memcpy( out->Data(), canvas.data(), canvasSize );
        // EXIF orientation applies to the composed canvas, not individual APNG frame rectangles.
        // Frames keep stored pixels and carry the orientation tag.

        const uint32_t den = frame.delayDen == 0 ? 100 : frame.delayDen;
        const uint64_t delayUs64 = uint64_t( frame.delayNum ) * 1000000ull / den;
        const uint32_t delayUs = delayUs64 > std::numeric_limits<uint32_t>::max() ? std::numeric_limits<uint32_t>::max() : uint32_t( delayUs64 );
        anim->AddFrame( std::move( out ), delayUs );

        if( frame.disposeOp == 1 )
        {
            for( uint32_t y = 0; y < frame.height; y++ )
            {
                uint8_t* row = canvas.data() + ( size_t( frame.yOffset + y ) * info.width + frame.xOffset ) * 4;
                memset( row, 0, size_t( frame.width ) * 4 );
            }
        }
        else if( frame.disposeOp == 2 )
        {
            for( uint32_t y = 0; y < frame.height; y++ )
            {
                uint8_t* dst = canvas.data() + ( size_t( frame.yOffset + y ) * info.width + frame.xOffset ) * 4;
                memcpy( dst, previous.data() + size_t( y ) * frame.width * 4, size_t( frame.width ) * 4 );
            }
        }
    }

    return anim;
}

void PngLoader::ReadFromBuffer( png_structp png, png_bytep data, png_size_t length )
{
    auto self = (PngLoader*)png_get_io_ptr( png );
    if( self->m_offset + length > self->m_buf->size() ) png_error( png, "Read error" );
    memcpy( data, self->m_buf->data() + self->m_offset, length );
    self->m_offset += length;
}

std::unique_ptr<Bitmap> PngLoader::Load()
{
    BitmapAccumSink sink;
    if( !LoadChunks( sink ) ) return nullptr;
    return sink.TakeBitmap();
}

bool PngLoader::LoadChunks( RowSink& sink )
{
    CheckPanic( m_buf, "Invalid PNG file" );
    QueryHeader();
    m_buf->MakeReady();

    if( m_cicpTransfer == 16 || m_cicpTransfer == 18 )
    {
        TonemappingSink tone( sink, m_tonemap, m_td );
        return LoadChunksHdr( tone, Colorspace::BT709 );
    }

    cmsHPROFILE profileIn = nullptr;
    cmsHTRANSFORM transform = nullptr;
    std::unique_ptr<FastIccTransform> fast;
    std::vector<uint8_t> chunkBufs[2];
    std::vector<png_bytep> rowPtrs;

    PngReadCtx ctx;
    png_uint_32 width = 0, height = 0;
    try
    {
        ctx.png = png_create_read_struct( PNG_LIBPNG_VER_STRING, nullptr, &PngThrow, &PngWarn );
        ctx.info = png_create_info_struct( ctx.png );
        if( !ctx.png || !ctx.info ) return false;

        png_set_read_fn( ctx.png, this, &PngLoader::ReadFromBuffer );
        png_set_sig_bytes( ctx.png, 8 );

        png_read_info( ctx.png, ctx.info );

        int bitDepth, colorType, interlace = PNG_INTERLACE_NONE;
        png_get_IHDR( ctx.png, ctx.info, &width, &height, &bitDepth, &colorType, &interlace, nullptr, nullptr );

        if( bitDepth == 16 ) png_set_strip_16( ctx.png );

        bool trans = png_get_valid( ctx.png, ctx.info, PNG_INFO_tRNS ) != 0;
        if( trans ) png_set_tRNS_to_alpha( ctx.png );

        switch( colorType )
        {
        case PNG_COLOR_TYPE_PALETTE:
            png_set_palette_to_rgb( ctx.png );
            if( !trans ) png_set_filler( ctx.png, 0xFF, PNG_FILLER_AFTER );
            break;
        case PNG_COLOR_TYPE_GRAY:
            if( bitDepth < 8 ) png_set_expand_gray_1_2_4_to_8( ctx.png );
            png_set_gray_to_rgb( ctx.png );
            if( !trans ) png_set_filler( ctx.png, 0xFF, PNG_FILLER_AFTER );
            break;
        case PNG_COLOR_TYPE_GRAY_ALPHA:
            png_set_gray_to_rgb( ctx.png );
            break;
        case PNG_COLOR_TYPE_RGB:
            if( !trans ) png_set_filler( ctx.png, 0xFF, PNG_FILLER_AFTER );
            break;
        default:
            break;
        }

        const bool adam7 = interlace != PNG_INTERLACE_NONE;
        int passes = 1;
        if( adam7 ) passes = png_set_interlace_handling( ctx.png );
        png_read_update_info( ctx.png, ctx.info );

        const int orientation = FindPngOrientation( (const uint8_t*)m_buf->data(), m_buf->size() );
        if( orientation ) mclog( LogLevel::Info, "PNG orientation: %d", orientation );
        if( !sink.Begin( width, height, Colorspace::BT709, orientation, false ) )
        {
            sink.Abort();
            return false;
        }

        const size_t rowBytes = png_get_rowbytes( ctx.png, ctx.info );
        CheckPanic( rowBytes == (size_t)width * 4, "PNG transforms produced an unexpected row layout" );

        const uint32_t chunkRows = std::clamp( 1024 * 1024 / (uint32_t)rowBytes, 1u, height );
        chunkBufs[0].resize( rowBytes * ( adam7 ? height : chunkRows ) );
        if( !adam7 ) chunkBufs[1].resize( rowBytes * chunkRows );
        rowPtrs.resize( adam7 ? height : chunkRows );

        profileIn = BuildColourProfile( ctx.png, ctx.info, m_cicpPrimaries, m_cicpTransfer, m_cicpRange );
        if( profileIn )
        {
            auto profileOut = cmsCreate_sRGBProfile();
            if( profileOut )
            {
                fast = std::make_unique<FastIccTransform>( profileIn, profileOut );
                if( !fast->PrepareU8() ) fast.reset();
            }
            if( !fast ) transform = cmsCreateTransform( profileIn, TYPE_RGBA_8, profileOut, TYPE_RGBA_8, INTENT_PERCEPTUAL, 0 );
            if( !fast && !transform ) mclog( LogLevel::Warning, "PNG colour profile not transformable, left uncorrected" );
            cmsCloseProfile( profileOut );
        }

        const bool identity = fast && fast->IsIdentityU8();

        if( adam7 )
        {
            for( int pass = 0; pass < passes; pass++ )
            {
                for( uint32_t i = 0; i < height; i++ ) rowPtrs[i] = chunkBufs[0].data() + (size_t)i * rowBytes;
                png_read_rows( ctx.png, rowPtrs.data(), nullptr, height );
            }
            if( fast && !identity ) fast->RunU8( m_td, chunkBufs[0].data(), PixelCount( width, height ) );
            else if( transform ) CmsTransform( m_td, transform, chunkBufs[0].data(), chunkBufs[0].data(), PixelCount( width, height ) );
            for( png_uint_32 y = 0; y < height; y += chunkRows )
            {
                const uint32_t n = (uint32_t)std::min<png_uint_32>( chunkRows, height - y );
                sink.Push( chunkBufs[0].data() + (size_t)y * rowBytes, n );
            }
        }
        else
        {
            const bool pipeline = m_td && fast && !identity;
            int slot = 0;
            int pendingSlot = -1;
            uint32_t pendingRows = 0;
            auto flushPending = [&] {
                if( pendingSlot < 0 ) return;
                m_td->Sync();
                sink.Push( chunkBufs[pendingSlot].data(), pendingRows );
                pendingSlot = -1;
            };

            for( png_uint_32 y = 0; y < height; y += chunkRows )
            {
                const uint32_t n = (uint32_t)std::min<png_uint_32>( chunkRows, height - y );
                auto& buf = chunkBufs[slot];
                for( uint32_t i = 0; i < n; i++ ) rowPtrs[i] = buf.data() + (size_t)i * rowBytes;
                png_read_rows( ctx.png, rowPtrs.data(), nullptr, n );
                flushPending();
                if( pipeline )
                {
                    fast->QueueU8( m_td, buf.data(), PixelCount( width, n ) );
                    pendingSlot = slot;
                    pendingRows = n;
                }
                else
                {
                    if( fast && !identity ) fast->RunU8( nullptr, buf.data(), PixelCount( width, n ) );
                    else if( transform ) CmsTransform( m_td, transform, buf.data(), buf.data(), PixelCount( width, n ) );
                    sink.Push( buf.data(), n );
                }
                slot ^= 1;
            }
            flushPending();
        }

        try
        {
            png_read_end( ctx.png, nullptr );
        }
        catch( const PngError& e )
        {
            mclog( LogLevel::Warning, "PNG trailer error: %s", e.what() );
        }

        fast.reset();
        if( transform ) { cmsDeleteTransform( transform ); transform = nullptr; }
        if( profileIn ) { cmsCloseProfile( profileIn ); profileIn = nullptr; }
        sink.Finish();
        return true;
    }
    catch( const PngError& e )
    {
        mclog( LogLevel::Error, "PNG decode failed: %s", e.what() );
    }
    catch( const std::bad_alloc& )
    {
        mclog( LogLevel::Error, "PNG decode failed: out of memory for %ux%u image", width, height );
    }
    if( m_td ) m_td->Sync();
    fast.reset();
    if( transform ) cmsDeleteTransform( transform );
    if( profileIn ) cmsCloseProfile( profileIn );
    sink.Abort();
    return false;
}

void PngLoader::QueryHeader()
{
    if( m_headerParsed ) return;
    m_headerParsed = true;
    if( !IsValid() ) return;
    WalkPngChunks( (const uint8_t*)m_buf->data(), m_buf->size(), [this]( const uint8_t* name, const uint8_t* data, uint32_t length )
    {
        if( memcmp( name, "IHDR", 4 ) == 0 && length >= 13 )
        {
            m_bitDepth = data[8];
        }
        else if( memcmp( name, "cICP", 4 ) == 0 && length == 4 )
        {
            m_cicpPrimaries = data[0];
            m_cicpTransfer = data[1];
            m_cicpRange = data[3];
            return false;
        }
        return true;
    } );
}

bool PngLoader::HasWideGamutIcc()
{
    if( m_iccChecked ) return m_iccWide;
    m_iccChecked = true;
    if( !IsValid() ) return false;

    const size_t savedOffset = m_offset;
    PngReadCtx ctx;
    auto probe = [&]() -> bool
    {
        ctx.png = png_create_read_struct( PNG_LIBPNG_VER_STRING, nullptr, &PngThrow, &PngWarn );
        ctx.info = png_create_info_struct( ctx.png );
        if( !ctx.png || !ctx.info ) return false;
        if( setjmp( png_jmpbuf( ctx.png ) ) ) return false;
        png_set_read_fn( ctx.png, this, &PngLoader::ReadFromBuffer );
        png_set_sig_bytes( ctx.png, 8 );
        png_read_info( ctx.png, ctx.info );

        png_charp name;
        int compressionType;
        png_bytep profile;
        png_uint_32 size;
        if( !png_get_iCCP( ctx.png, ctx.info, &name, &compressionType, &profile, &size ) ) return false;

        cmsHPROFILE prof = cmsOpenProfileFromMem( profile, size );
        if( !prof ) return false;
        const bool wide = IccGamutIsWide( prof );
        cmsCloseProfile( prof );
        return wide;
    };

    bool wide = false;
    try
    {
        wide = probe();
    }
    catch( const PngError& e )
    {
        mclog( LogLevel::Warning, "PNG ICC inspection failed: %s", e.what() );
    }
    catch( const std::bad_alloc& )
    {
        mclog( LogLevel::Warning, "PNG ICC inspection failed: out of memory" );
    }
    m_offset = savedOffset;
    m_iccWide = wide;
    return wide;
}

bool PngLoader::IsHdr()
{
    QueryHeader();
    if( m_bitDepth == 16 || m_cicpTransfer == 16 || m_cicpTransfer == 18 ) return true;
    if( m_cicpPrimaries >= 0 ) return m_cicpPrimaries == 9 || m_cicpPrimaries == 11 || m_cicpPrimaries == 12;
    return HasWideGamutIcc();
}

std::unique_ptr<BitmapHdr> PngLoader::LoadHdr( Colorspace colorspace )
{
    BitmapAccumSink sink;
    if( !LoadChunksHdr( sink, colorspace ) ) return nullptr;
    return sink.TakeBitmapHdr();
}

bool PngLoader::LoadChunksHdr( RowSink& sink, Colorspace colorspace )
{
    CheckPanic( m_buf, "Invalid PNG file" );
    QueryHeader();
    m_buf->MakeReady();

    PngReadCtx ctx;
    png_uint_32 width = 0, height = 0;
    struct Slot
    {
        std::unique_ptr<uint8_t[]> src;
        std::unique_ptr<half_float::half[]> out;
        std::unique_ptr<float[]> scratch;
        std::vector<png_bytep> ptrs;
    };
    Slot slots[2];
    cmsToneCurve* linear = nullptr;
    cmsHPROFILE profileIn = nullptr;
    cmsHPROFILE profileOut = nullptr;
    std::unique_ptr<IccTransform> icc;
    try
    {
        ctx.png = png_create_read_struct( PNG_LIBPNG_VER_STRING, nullptr, &PngThrow, &PngWarn );
        ctx.info = png_create_info_struct( ctx.png );
        if( !ctx.png || !ctx.info ) return false;

        png_set_read_fn( ctx.png, this, &PngLoader::ReadFromBuffer );
        png_set_sig_bytes( ctx.png, 8 );

        png_read_info( ctx.png, ctx.info );

        int bitDepth, colorType;
        png_get_IHDR( ctx.png, ctx.info, &width, &height, &bitDepth, &colorType, nullptr, nullptr, nullptr );

        const bool trans = png_get_valid( ctx.png, ctx.info, PNG_INFO_tRNS ) != 0;
        if( trans ) png_set_tRNS_to_alpha( ctx.png );

        int outDepth = bitDepth;
        switch( colorType )
        {
        case PNG_COLOR_TYPE_PALETTE:
            png_set_palette_to_rgb( ctx.png );
            outDepth = 8;
            if( !trans ) png_set_filler( ctx.png, 0xFF, PNG_FILLER_AFTER );
            break;
        case PNG_COLOR_TYPE_GRAY:
            if( bitDepth < 8 )
            {
                png_set_expand_gray_1_2_4_to_8( ctx.png );
                outDepth = 8;
            }
            png_set_gray_to_rgb( ctx.png );
            if( !trans ) png_set_filler( ctx.png, outDepth == 16 ? 0xFFFF : 0xFF, PNG_FILLER_AFTER );
            break;
        case PNG_COLOR_TYPE_GRAY_ALPHA:
            png_set_gray_to_rgb( ctx.png );
            break;
        case PNG_COLOR_TYPE_RGB:
            if( !trans ) png_set_filler( ctx.png, bitDepth == 16 ? 0xFFFF : 0xFF, PNG_FILLER_AFTER );
            break;
        default:
            break;
        }
        int interlaceHdr = PNG_INTERLACE_NONE;
        {
            png_uint_32 iw, ih; int ib, ic;
            png_get_IHDR( ctx.png, ctx.info, &iw, &ih, &ib, &ic, &interlaceHdr, nullptr, nullptr );
        }
        const bool adam7 = interlaceHdr != PNG_INTERLACE_NONE;
        int passes = 1;
        if( adam7 ) passes = png_set_interlace_handling( ctx.png );
        png_read_update_info( ctx.png, ctx.info );

        const int orientation = FindPngOrientation( (const uint8_t*)m_buf->data(), m_buf->size() );
        if( orientation ) mclog( LogLevel::Info, "PNG orientation: %d", orientation );

        const size_t rowBytes = png_get_rowbytes( ctx.png, ctx.info );
        const png_uint_32 chunkRows = std::clamp( 65536 / width, 1u, height );

        if( !sink.Begin( width, height, colorspace, orientation, true ) )
        {
            sink.Abort();
            return false;
        }

        linear = cmsBuildGamma( nullptr, 1.0 );
        cmsToneCurve* linear3[3] = { linear, linear, linear };
        const cmsCIExyYTRIPLE* dstPrimaries = colorspace == Colorspace::BT2020 ? &primaries2020 : &primaries709;
        profileOut = cmsCreateRGBProfile( &white709, dstPrimaries, linear3 );

        if( m_cicpTransfer == 16 || m_cicpTransfer == 18 )
        {
            mclog( LogLevel::Info, "PNG HDR: applying %s transfer function", m_cicpTransfer == 16 ? "PQ" : "HLG" );
        }
        else
        {
            profileIn = BuildColourProfile( ctx.png, ctx.info, m_cicpPrimaries, m_cicpTransfer, m_cicpRange );
            if( !profileIn ) profileIn = cmsCreate_sRGBProfile();
        }

        if( !profileIn && ( m_cicpTransfer == 16 || m_cicpTransfer == 18 ) )
        {
            // After the HDR EOTF the pixels are linear in whatever primaries cICP declared.
            const cmsCIExyY* srcWhite = m_cicpPrimaries == 11 ? &whiteDciP3 : &white709;
            const cmsCIExyYTRIPLE* srcPrimaries = &primaries709;
            if( m_cicpPrimaries == 9 ) srcPrimaries = &primaries2020;
            else if( m_cicpPrimaries == 11 || m_cicpPrimaries == 12 ) srcPrimaries = &primariesDciP3;
            if( srcPrimaries != dstPrimaries || srcWhite != &white709 ) profileIn = cmsCreateRGBProfile( srcWhite, srcPrimaries, linear3 );
        }

        if( profileIn ) icc = std::make_unique<IccTransform>( profileIn, profileOut );

        const int inputBits = outDepth == 16 ? 16 : 8;
        const bool codedFast = icc && !( m_cicpTransfer == 16 || m_cicpTransfer == 18 ) &&
            ( inputBits == 8 || PixelCount( width, height ) >= 16384 ) &&
            icc->PrepareCodedInput( inputBits );

        const float inv = outDepth == 16 ? 1.f / 65535.f : 1.f / 255.f;
        const auto processChunk = [width, rowBytes, inv, outDepth, inputBits, transfer = m_cicpTransfer, iccPtr = icc.get(), codedFast]( const png_byte* src, half_float::half* dst, float* scratch, png_uint_32 rowN )
        {
            const size_t pixels = PixelCount( width, rowN );
            if( codedFast )
            {
                CheckPanic( iccPtr->RunCodedInput( nullptr, src, inputBits, scratch, pixels ), "PNG coded colour transform failed" );
            }
            else
            {
                auto ptr = scratch;
                for( png_uint_32 y = 0; y < rowN; y++ )
                {
                    const png_byte* row = src + (size_t)y * rowBytes;
                    for( size_t i = 0; i < (size_t)width * 4; i++ )
                    {
                        const png_uint_32 sample = outDepth == 16 ? (uint32_t)( ( row[i * 2] << 8 ) | row[i * 2 + 1] ) : row[i];
                        *ptr++ = sample * inv;
                    }
                }
                if( transfer == 16 ) LinearizePq( scratch, pixels, 1.0f / 203.f );
                else if( transfer == 18 ) LinearizeHlg( scratch, pixels );
                if( iccPtr ) iccPtr->RunFloat( nullptr, scratch, scratch, pixels );
            }
            HalfConv::FloatToHalf( scratch, dst, PixelChannelCount( width, rowN ) );
        };

        const uint32_t srcRows = adam7 ? height : chunkRows;
        const size_t chunkPixels = (size_t)width * chunkRows;
        for( int i = 0; i < 2; i++ )
        {
            if( !( adam7 && i == 1 ) ) slots[i].src.reset( new uint8_t[rowBytes * srcRows] );
            slots[i].out.reset( new half_float::half[chunkPixels * 4] );
            slots[i].scratch.reset( new float[chunkPixels * 4] );
            slots[i].ptrs.resize( srcRows );
        }

        if( adam7 )
        {
            for( int pass = 0; pass < passes; pass++ )
            {
                auto& sl = slots[0];
                for( uint32_t i = 0; i < height; i++ ) sl.ptrs[i] = sl.src.get() + (size_t)i * rowBytes;
                png_read_rows( ctx.png, sl.ptrs.data(), nullptr, height );
            }
            for( png_uint_32 y = 0; y < height; y += chunkRows )
            {
                const uint32_t rowN = (uint32_t)std::min<png_uint_32>( chunkRows, height - y );
                processChunk( slots[0].src.get() + (size_t)y * rowBytes, slots[1].out.get(), slots[0].scratch.get(), rowN );
                sink.Push( slots[1].out.get(), rowN );
            }
        }

        uint32_t cur = 0;
        bool pending = false;
        uint32_t pendingSlot = 0, pendingRows = 0;
        if( !adam7 )
        {
            for( png_uint_32 y = 0; y < height; y += chunkRows )
            {
                auto& sl = slots[cur];
                const uint32_t rowN = (uint32_t)std::min<png_uint_32>( chunkRows, height - y );
                for( uint32_t i = 0; i < rowN; i++ ) sl.ptrs[i] = sl.src.get() + (size_t)i * rowBytes;
                png_read_rows( ctx.png, sl.ptrs.data(), nullptr, rowN );

                if( m_td )
                {
                    m_td->Sync();
                    if( pending )
                    {
                        sink.Push( slots[pendingSlot].out.get(), pendingRows );
                        pending = false;
                    }
                    const auto* srcPtr = sl.src.get();
                    auto* dstPtr = sl.out.get();
                    auto* scratchPtr = sl.scratch.get();
                    m_td->Queue( [processChunk, srcPtr, dstPtr, scratchPtr, rowN] { processChunk( srcPtr, dstPtr, scratchPtr, rowN ); } );
                    pending = true;
                    pendingSlot = cur;
                    pendingRows = rowN;
                }
                else
                {
                    processChunk( sl.src.get(), sl.out.get(), sl.scratch.get(), rowN );
                    sink.Push( sl.out.get(), rowN );
                }
                cur ^= 1;
            }
        }
        if( m_td )
        {
            m_td->Sync();
            if( pending ) sink.Push( slots[pendingSlot].out.get(), pendingRows );
        }

        try
        {
            png_read_end( ctx.png, nullptr );
        }
        catch( const PngError& e )
        {
            mclog( LogLevel::Warning, "PNG trailer error: %s", e.what() );
        }

        icc.reset();
        if( profileIn ) { cmsCloseProfile( profileIn ); profileIn = nullptr; }
        cmsCloseProfile( profileOut );
        profileOut = nullptr;
        cmsFreeToneCurve( linear );
        linear = nullptr;

        sink.Finish();
        return true;
    }
    catch( const PngError& e )
    {
        mclog( LogLevel::Error, "PNG HDR decode failed: %s", e.what() );
    }
    catch( const std::bad_alloc& )
    {
        mclog( LogLevel::Error, "PNG HDR decode failed: out of memory for %ux%u image", width, height );
    }
    if( m_td ) m_td->Sync();
    icc.reset();
    if( profileIn ) cmsCloseProfile( profileIn );
    if( profileOut ) cmsCloseProfile( profileOut );
    if( linear ) cmsFreeToneCurve( linear );
    sink.Abort();
    return false;
}
