#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <stdio.h>
#include <thread>
#include <jpeglib.h>
#include <jerror.h>
#include <lcms2.h>
#include <math.h>
#include <setjmp.h>
#include <stb_image_resize2.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <type_traits>

#include "BitmapAccumSink.hpp"
#include "JpgLoader.hpp"
#include "RowSink.hpp"
#include "TiffReader.hpp"
#include "util/Bitmap.hpp"
#include "util/BitmapHdr.hpp"
#include "util/Colorspace.hpp"
#include "util/EmbedData.hpp"
#include "util/FileBuffer.hpp"
#include "util/FileWrapper.hpp"
#include "util/HalfConv.hpp"
#include "util/IccTransform.hpp"
#include "util/Panic.hpp"
#include "util/PixelBytes.hpp"
#include "util/Simd.hpp"
#include "util/TaskDispatch.hpp"

#include "data/CmykIcm.hpp"

using HalfPlane = std::unique_ptr<half_float::half[], decltype(&free)>;

JpgLoader::JpgLoader( const std::shared_ptr<FileWrapper>& file, TaskDispatch* td )
    : m_td( td )
    , m_cinfo( nullptr )
    , m_iccData( nullptr )
    , m_cmyk( false )
    , m_grayScale( false )
    , m_gainMapOffset( -1 )
{
    m_buf = std::make_unique<FileBuffer>( file );
    m_buf->MakeReady();

    const auto* mapped = MappedData();
    m_valid = mapped && m_buf->size() >= 2 && mapped[0] == 0xFF && mapped[1] == 0xD8;
}

JpgLoader::~JpgLoader()
{
    free( m_iccData );
    if( m_cinfo )
    {
        jpeg_destroy_decompress( m_cinfo );
        delete m_cinfo;
    }
}

const uint8_t* JpgLoader::MappedData() const
{
    return reinterpret_cast<const uint8_t*>( m_buf->data() );
}

bool JpgLoader::IsValidSignature( const uint8_t* buf, size_t size )
{
    if( size < 2 ) return false;
    if( buf[0] != 0xFF || buf[1] != 0xD8 ) return false;
    return true;
}

bool JpgLoader::IsValid() const
{
    return m_valid;
}

bool JpgLoader::IsHdr()
{
    if( !m_cinfo && !Open() ) return false;
    return !m_grayScale && ( m_iccData || m_gainMapOffset >= 0 );
}

struct JpgErrorMgr
{
    jpeg_error_mgr pub;
    jmp_buf setjmp_buffer;
};

// Decodes gain-map rows into a bounded ring of reusable chunks. The producer
// thread fills slots as the consumer releases them, so the full-resolution gain
// plane never has to be materialized in memory.
struct GainMapStream
{
    struct Chunk
    {
        HalfPlane data{ nullptr, free };
        uint32_t row = 0;
        uint32_t rows = 0;
        bool ready = false;
    };

    GainMapStream( uint32_t width, uint32_t height, uint32_t rowsPerChunk, bool gray, size_t slots )
        : m_height( height )
        , m_rowsPerChunk( rowsPerChunk )
        , m_chunks( slots )
    {
        const size_t channels = gray ? 1 : 4;
        for( auto& chunk : m_chunks )
        {
            chunk.data.reset( PixelAllocUninitialized<half_float::half>( width, rowsPerChunk, channels ) );
        }
    }

    ~GainMapStream()
    {
        Abort();
        Join();
    }

    [[nodiscard]] Chunk* ProduceSlot( uint32_t chunkIndex )
    {
        std::unique_lock lock( m_mutex );
        auto& chunk = m_chunks[chunkIndex % m_chunks.size()];
        m_cv.wait( lock, [&chunk, this] { return m_aborted || !chunk.ready; } );
        if( m_aborted ) return nullptr;
        return &chunk;
    }

    void PublishSlot( Chunk& chunk, uint32_t row, uint32_t rows )
    {
        std::lock_guard lock( m_mutex );
        chunk.row = row;
        chunk.rows = rows;
        chunk.ready = true;
        m_cv.notify_all();
    }

    [[nodiscard]] bool Acquire( uint32_t row, half_float::half*& data, uint32_t& rows )
    {
        std::unique_lock lock( m_mutex );
        if( row >= m_height ) return false;
        auto& chunk = m_chunks[( row / m_rowsPerChunk ) % m_chunks.size()];
        m_cv.wait( lock, [&chunk, row, this] { return m_aborted || m_failed || ( chunk.ready && chunk.row == row ); } );
        if( m_aborted || m_failed || !chunk.ready || chunk.row != row ) return false;
        data = chunk.data.get();
        rows = chunk.rows;
        return true;
    }

    void Release( uint32_t row )
    {
        std::lock_guard lock( m_mutex );
        auto& chunk = m_chunks[( row / m_rowsPerChunk ) % m_chunks.size()];
        chunk.ready = false;
        m_cv.notify_all();
    }

    void Fail()
    {
        std::lock_guard lock( m_mutex );
        m_failed = true;
        m_cv.notify_all();
    }

    void Abort()
    {
        std::lock_guard lock( m_mutex );
        m_aborted = true;
        m_cv.notify_all();
    }

    [[nodiscard]] bool Aborted()
    {
        std::lock_guard lock( m_mutex );
        return m_aborted;
    }

    [[nodiscard]] bool Failed()
    {
        std::lock_guard lock( m_mutex );
        return m_failed;
    }

    void Join()
    {
        if( thread.joinable() ) thread.join();
    }

    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::vector<Chunk> m_chunks;
    uint32_t m_height;
    uint32_t m_rowsPerChunk;
    bool m_failed = false;
    bool m_aborted = false;
    std::thread thread;
};

bool HasJpegColorspaceExtensions()
{
#ifdef JCS_EXTENSIONS
    static const bool supported = [] {
        jpeg_compress_struct cinfo{};
        JpgErrorMgr jerr;
        cinfo.err = jpeg_std_error( &jerr.pub );
        jerr.pub.error_exit = []( j_common_ptr ci ) {
            longjmp( ( (JpgErrorMgr*)ci->err )->setjmp_buffer, 1 );
        };
        if( setjmp( jerr.setjmp_buffer ) )
        {
            jpeg_destroy_compress( &cinfo );
            return false;
        }
        jpeg_create_compress( &cinfo );
        cinfo.input_components = 3;
        jpeg_set_defaults( &cinfo );
        cinfo.in_color_space = JCS_EXT_RGB;
        jpeg_default_colorspace( &cinfo );
        jpeg_destroy_compress( &cinfo );
        return true;
    }();
    return supported;
#else
    return false;
#endif
}

namespace
{

struct CmsProfileHandle
{
    explicit CmsProfileHandle( cmsHPROFILE h = nullptr ) : handle( h ) {}
    ~CmsProfileHandle() { if( handle ) cmsCloseProfile( handle ); }
    CmsProfileHandle( const CmsProfileHandle& ) = delete;
    CmsProfileHandle& operator=( const CmsProfileHandle& ) = delete;

    [[nodiscard]] cmsHPROFILE get() const { return handle; }
    explicit operator bool() const { return handle != nullptr; }
    void reset( cmsHPROFILE h = nullptr ) { if( handle ) cmsCloseProfile( handle ); handle = h; }

    cmsHPROFILE handle;
};

struct CmsTransformHandle
{
    explicit CmsTransformHandle( cmsHTRANSFORM h = nullptr ) : handle( h ) {}
    ~CmsTransformHandle() { if( handle ) cmsDeleteTransform( handle ); }
    CmsTransformHandle( const CmsTransformHandle& ) = delete;
    CmsTransformHandle& operator=( const CmsTransformHandle& ) = delete;

    [[nodiscard]] cmsHTRANSFORM get() const { return handle; }
    explicit operator bool() const { return handle != nullptr; }
    void reset( cmsHTRANSFORM h = nullptr ) { if( handle ) cmsDeleteTransform( handle ); handle = h; }

    cmsHTRANSFORM handle;
};

struct CmsToneCurveHandle
{
    explicit CmsToneCurveHandle( cmsToneCurve* h = nullptr ) : handle( h ) {}
    ~CmsToneCurveHandle() { if( handle ) cmsFreeToneCurve( handle ); }
    CmsToneCurveHandle( const CmsToneCurveHandle& ) = delete;
    CmsToneCurveHandle& operator=( const CmsToneCurveHandle& ) = delete;

    [[nodiscard]] cmsToneCurve* get() const { return handle; }

    cmsToneCurve* handle;
};

uint32_t ReadJpegRows( jpeg_decompress_struct* cinfo, uint8_t* chunkBuf, JSAMPROW* rowPtrs, uint8_t* rowBuf,
                       uint32_t width, uint32_t want, bool direct, uint32_t comps )
{
    if( direct )
    {
        for( uint32_t i = 0; i < want; i++ ) rowPtrs[i] = chunkBuf + (size_t)i * width * 4;
        uint32_t n = 0;
        while( n < want )
        {
            const JDIMENSION got = jpeg_read_scanlines( cinfo, rowPtrs + n, want - n );
            if( got == 0 ) break;
            n += (uint32_t)got;
        }
        return n;
    }

    uint8_t* ptr = chunkBuf;
    uint32_t n = 0;
    while( n < want )
    {
        JSAMPROW rp = rowBuf;
        if( jpeg_read_scanlines( cinfo, &rp, 1 ) != 1 ) break;
        if( comps == 1 )
        {
            for( uint32_t x = 0; x < width; x++ )
            {
                const uint32_t col = uint32_t( rowBuf[x] ) * 0x010101u | 0xFF000000u;
                memcpy( ptr, &col, 4 );
                ptr += 4;
            }
        }
        else
        {
            for( uint32_t x = 0; x < width; x++ )
            {
                uint32_t col;
                memcpy( &col, rowBuf + x * 3, 4 );
                col |= 0xFF000000;
                memcpy( ptr, &col, 4 );
                ptr += 4;
            }
        }
        n++;
    }
    return n;
}

void ConvertToHalf( TaskDispatch* td, const float* src, half_float::half* dst, size_t sz )
{
    if( !td )
    {
        HalfConv::FloatToHalf( src, dst, sz );
        return;
    }
    size_t off = 0;
    while( sz > 0 )
    {
        const auto chunk = std::min( sz, size_t( 64 * 1024 ) );
        td->Queue( [src, dst, off, chunk] { HalfConv::FloatToHalf( src + off, dst + off, chunk ); } );
        off += chunk;
        sz -= chunk;
    }
    td->Sync();
}

// Decodes restart-marker-delimited JPEG bands in parallel. Each band is fed to
// a fresh libjpeg instance as a standalone sequential JPEG whose SOF height is
// the height of that band; restart markers reset all entropy state, so bands
// decode identically to a full sequential pass. Vertical fancy upsampling reads
// the neighbouring iMCU rows, so those rows are decoded as halos and discarded.
struct JpgBandDecoder
{
    static std::unique_ptr<JpgBandDecoder> Create( jpeg_decompress_struct* cinfo, const uint8_t* data, size_t size,
                                                   TaskDispatch* td, size_t queue, bool gainMap = false,
                                                   bool direct = false ) try
    {
        if( !cinfo || !data || size < 4 || !td || td->NumWorkers() < 2 ) return nullptr;
        if( cinfo->progressive_mode || cinfo->arith_code || cinfo->data_precision != 8 ) return nullptr;
        if( cinfo->image_width == 0 || cinfo->image_height == 0 ) return nullptr;
        if( uint64_t( cinfo->image_width ) * cinfo->image_height < 128 * 1024 ) return nullptr;

        const int comps = cinfo->num_components;
        J_COLOR_SPACE outSpace;
        int bpp;
        if( gainMap && comps == 1 && cinfo->jpeg_color_space == JCS_GRAYSCALE )
        {
            outSpace = JCS_GRAYSCALE;
            bpp = 1;
        }
        else
        {
#ifdef JCS_EXTENSIONS
            static const bool extensions = HasJpegColorspaceExtensions();
            if( !extensions ) return nullptr;
            if( comps != 3 || cinfo->jpeg_color_space != JCS_YCbCr ) return nullptr;
            if( gainMap )
            {
                outSpace = JCS_EXT_RGB;
                bpp = 3;
            }
            else
            {
                if( cinfo->out_color_space != JCS_EXT_RGBX ) return nullptr;
                outSpace = JCS_EXT_RGBX;
                bpp = 4;
            }
#else
            return nullptr;
#endif
        }

        if( data[0] != 0xFF || data[1] != 0xD8 ) return nullptr;

        auto be16 = []( const uint8_t* p ) { return (unsigned)( p[0] << 8 ) | p[1]; };
        std::vector<uint8_t> header;
        header.reserve( 1024 );
        header.push_back( 0xFF );
        header.push_back( 0xD8 );

        unsigned dri = 0, w = 0, h = 0, hmax = 0, vmax = 0;
        int sofComps = 0;
        size_t sofHeightOffset = 0;
        size_t prefixEnd = 0;
        size_t pos = 2;
        bool sawSof = false;
        while( pos + 2 <= size )
        {
            if( data[pos] != 0xFF ) return nullptr;
            while( pos < size && data[pos] == 0xFF ) pos++;
            if( pos >= size ) return nullptr;
            const unsigned marker = data[pos++];
            if( marker == 0xD9 ) return nullptr;
            if( marker == 0xD8 || marker == 0x01 || ( marker >= 0xD0 && marker <= 0xD7 ) ) continue;
            if( pos + 2 > size ) return nullptr;
            const size_t len = be16( data + pos );
            if( len < 2 || pos + len > size ) return nullptr;
            const uint8_t* seg = data + pos + 2;
            const size_t slen = len - 2;

            if( marker == 0xDA )
            {
                if( !sawSof || !dri || !w || !h || !hmax || !vmax ) return nullptr;
                const size_t sosHeaderLen = size_t( 1 ) + size_t( comps ) * 2 + 3;
                if( slen < 1 || seg[0] != (uint8_t)comps || slen != sosHeaderLen ) return nullptr;
                if( seg[1 + comps * 2] != 0 || seg[2 + comps * 2] != 63 || seg[3 + comps * 2] != 0 ) return nullptr;
                if( cinfo->image_width != w || cinfo->image_height != h || cinfo->num_components != comps ) return nullptr;
                if( cinfo->comps_in_scan != comps || cinfo->restart_interval != dri ) return nullptr;
                header.push_back( 0xFF );
                header.push_back( 0xDA );
                header.push_back( data[pos] );
                header.push_back( data[pos + 1] );
                header.insert( header.end(), seg, seg + slen );
                prefixEnd = pos + len;
                break;
            }
            const bool colorMarker = ( marker == 0xE0 && slen >= 5 && memcmp( seg, "JFIF\0", 5 ) == 0 ) ||
                                     ( marker == 0xEE && slen >= 12 && memcmp( seg, "Adobe", 5 ) == 0 );
            if( marker == 0xDB || marker == 0xC4 || marker == 0xDD || marker == 0xC0 || marker == 0xC1 || colorMarker )
            {
                if( marker == 0xDD )
                {
                    if( slen < 2 ) return nullptr;
                    dri = be16( seg );
                }
                else if( marker == 0xC0 || marker == 0xC1 )
                {
                    if( sawSof || slen < 8 ) return nullptr;
                    sawSof = true;
                    if( seg[0] != 8 ) return nullptr;
                    h = be16( seg + 1 );
                    w = be16( seg + 3 );
                    sofComps = seg[5];
                    if( sofComps != comps || slen < size_t( 6 ) + size_t( comps ) * 3 ) return nullptr;
                    hmax = 0;
                    vmax = 0;
                    for( int c = 0; c < comps; c++ )
                    {
                        const unsigned hv = seg[7 + c * 3];
                        hmax = std::max( hmax, hv >> 4 );
                        vmax = std::max( vmax, hv & 15 );
                    }
                    if( hmax == 0 || vmax == 0 || hmax > 4 || vmax > 4 ) return nullptr;
                    header.push_back( 0xFF );
                    header.push_back( (uint8_t)marker );
                    header.push_back( data[pos] );
                    header.push_back( data[pos + 1] );
                    const size_t payloadStart = header.size();
                    header.insert( header.end(), seg, seg + slen );
                    sofHeightOffset = payloadStart + 1;
                }
                else
                {
                    header.push_back( 0xFF );
                    header.push_back( (uint8_t)marker );
                    header.push_back( data[pos] );
                    header.push_back( data[pos + 1] );
                    header.insert( header.end(), seg, seg + slen );
                }
            }
            pos += len;
        }
        if( !prefixEnd || !sofHeightOffset ) return nullptr;
        // Libjpeg uses 8x8 MCUs for single-component scans, regardless of sampling factors.
        if( comps == 1 && ( hmax != 1 || vmax != 1 ) ) return nullptr;

        const uint32_t mcuRowW = ( w + 8 * hmax - 1 ) / ( 8 * hmax );
        if( dri == 0 || dri % mcuRowW != 0 ) return nullptr;
        const uint32_t intervalRows = dri / mcuRowW;  // MCU rows per restart interval
        if( intervalRows == 0 ) return nullptr;
        const uint32_t mcuRowH = 8 * vmax;
        const uint32_t mcuRows = ( h + mcuRowH - 1 ) / mcuRowH;
        const uint32_t totalIntervals = ( mcuRows + intervalRows - 1 ) / intervalRows;
        if( totalIntervals < 2 ) return nullptr;

        std::vector<size_t> rsts;
        std::vector<size_t> rstStarts;
        rsts.reserve( totalIntervals );
        rstStarts.reserve( totalIntervals );
        size_t scanEnd = 0;
        size_t eoiMarkerStart = 0;
        size_t p = prefixEnd;
        while( p + 1 < size )
        {
            const uint8_t* ff = (const uint8_t*)memchr( data + p, 0xFF, size - p - 1 );
            if( !ff ) return nullptr;
            p = (size_t)( ff - data );
            size_t q = p;
            while( q < size && data[q] == 0xFF ) q++;
            if( q >= size ) return nullptr;
            const unsigned c = data[q];
            if( c == 0x00 )
            {
                p = q + 1;
                continue;
            }
            if( c == 0xD9 )
            {
                scanEnd = q - 1;
                eoiMarkerStart = p;
                break;
            }
            if( c >= 0xD0 && c <= 0xD7 )
            {
                if( (unsigned)( c - 0xD0 ) != ( rsts.size() & 7 ) ) return nullptr;
                rsts.push_back( q - 1 );
                rstStarts.push_back( p );
                p = q + 1;
                continue;
            }
            return nullptr;  // Another scan or an unexpected marker in the scan data.
        }
        if( !scanEnd || !eoiMarkerStart || rsts.size() + 1 < totalIntervals || rsts.size() > totalIntervals ) return nullptr;
        size_t intervalStart = prefixEnd;
        for( size_t i = 0; i < rsts.size(); i++ )
        {
            if( rstStarts[i] <= intervalStart ) return nullptr;
            intervalStart = rsts[i] + 2;
        }
        if( rsts.size() == totalIntervals )
        {
            if( eoiMarkerStart != intervalStart ) return nullptr;
            scanEnd = rsts.back();
        }
        else if( eoiMarkerStart <= intervalStart )
        {
            return nullptr;
        }

        // Choose a band size that balances restart-interval granularity,
        // halo overhead, setup cost and slot memory. A wave of bands is decoded
        // and consumed together; the main thread participates in each wave.
        // Direct decoding writes every band straight to its final rows, so it
        // has no slot memory limit and runs all bands in one task batch.
        const uint32_t haloIntervals = vmax > 1 ? 1 : 0;
        constexpr size_t slotBudget = size_t( 12 ) * 1024 * 1024;
        constexpr double setupCost = 0.5;
        const uint32_t participants = (uint32_t)td->NumWorkers() + 1;
        uint32_t bestG = 0, bestBands = 0;
        double bestCost = 1e100;
        for( uint32_t g = 1; g <= totalIntervals; g++ )
        {
            const uint32_t bands = ( totalIntervals + g - 1 ) / g;
            const uint32_t slots = std::min<uint32_t>( participants, bands );
            if( !direct )
            {
                const uint64_t rowsPerBand = uint64_t( g ) * intervalRows * mcuRowH;
                const uint64_t bytes = uint64_t( slots ) * rowsPerBand * w * bpp;
                if( bytes > slotBudget ) continue;
            }
            const uint32_t waves = ( bands + slots - 1 ) / slots;
            const double cost = double( waves ) * ( double( g ) + 2.0 * haloIntervals + setupCost );
            if( cost < bestCost )
            {
                bestCost = cost;
                bestG = g;
                bestBands = bands;
            }
        }
        if( !bestG || bestBands < 2 || bestCost >= double( totalIntervals ) ) return nullptr;

        auto decoder = std::unique_ptr<JpgBandDecoder>( new JpgBandDecoder( data, std::move( header ), sofHeightOffset,
                                                                            prefixEnd, scanEnd, w, h, dri, mcuRowH, intervalRows,
                                                                            vmax, totalIntervals, bestG, bestBands,
                                                                            std::move( rsts ), td, queue, outSpace, bpp, direct ) );
        mclog( LogLevel::Debug, "JPEG: parallel band decode enabled: %u bands, %u rows per band%s%s",
               bestBands, bestG * intervalRows * mcuRowH, gainMap ? ", gain map" : "", direct ? ", direct" : "" );
        return decoder;
    }
    catch( const std::bad_alloc& )
    {
        return nullptr;
    }

    ~JpgBandDecoder()
    {
        if( m_td ) m_td->Sync( m_queue );
    }
    NoCopy( JpgBandDecoder );

    [[nodiscard]] uint32_t Slots() const { return (uint32_t)m_slots.size(); }

    [[nodiscard]] bool DecodeAll( uint8_t* dst )
    {
        for( uint32_t b = 0; b < m_bands; b++ )
        {
            const uint32_t y0 = b * m_rowsPerBand;
            m_td->Queue( [this, b, dst, y0] { DecodeBand( b, dst + (size_t)y0 * m_width * m_bpp ); }, m_queue );
        }
        m_td->Sync( m_queue );
        return !m_failed.load( std::memory_order_relaxed );
    }

    [[nodiscard]] bool NeedsWave() const
    {
        if( m_row >= m_height ) return false;
        const uint32_t band = m_row / m_rowsPerBand;
        return band < m_waveStart || band >= m_waveStart + m_waveCount;
    }

    [[nodiscard]] bool ReadRowsView( uint8_t*& data, uint32_t& rows, uint32_t want )
    {
        if( m_row >= m_height || want == 0 ) return false;
        if( m_failed.load( std::memory_order_relaxed ) ) return false;
        const uint32_t band = m_row / m_rowsPerBand;
        if( band < m_waveStart || band >= m_waveStart + m_waveCount )
        {
            m_td->Sync( m_queue );
            if( m_failed.load( std::memory_order_relaxed ) ) return false;
            m_waveStart = band;
            m_waveCount = std::min<uint32_t>( (uint32_t)m_slots.size(), m_bands - band );
            for( uint32_t i = 0; i < m_waveCount; i++ )
            {
                const uint32_t b = band + i;
                uint8_t* slot = m_slots[i].get();
                m_td->Queue( [this, b, slot] { DecodeBand( b, slot ); }, m_queue );
            }
            m_td->Sync( m_queue );
            if( m_failed.load( std::memory_order_relaxed ) ) return false;
        }
        const uint32_t y0 = band * m_rowsPerBand;
        const uint32_t off = m_row - y0;
        rows = std::min<uint32_t>( std::min<uint32_t>( want, m_height - m_row ), m_rowsPerBand - off );
        data = m_slots[band - m_waveStart].get() + (size_t)off * m_width * m_bpp;
        m_row += rows;
        return true;
    }

    uint32_t ReadRows( uint8_t* dst, uint32_t want )
    {
        uint32_t n = 0;
        while( n < want )
        {
            uint8_t* src = nullptr;
            uint32_t rows = 0;
            if( !ReadRowsView( src, rows, want - n ) ) break;
            memcpy( dst + (size_t)n * m_width * m_bpp, src, (size_t)rows * m_width * m_bpp );
            n += rows;
        }
        return n;
    }

    [[nodiscard]] bool Finish()
    {
        m_td->Sync( m_queue );
        return !m_failed.load( std::memory_order_relaxed ) && m_row == m_height;
    }

private:
    struct BandSrc
    {
        jpeg_source_mgr pub;
        const uint8_t* p[3];
        size_t n[3];
        int stage = 0;
    };

    static void InitSrc( j_decompress_ptr cinfo )
    {
        auto* s = (BandSrc*)cinfo->src;
        s->stage = -1;
        s->pub.next_input_byte = s->p[0];
        s->pub.bytes_in_buffer = 0;
        FillSrc( cinfo );
    }

    static boolean FillSrc( j_decompress_ptr cinfo )
    {
        auto* s = (BandSrc*)cinfo->src;
        while( ++s->stage < 3 )
        {
            if( s->n[s->stage] == 0 ) continue;
            s->pub.next_input_byte = s->p[s->stage];
            s->pub.bytes_in_buffer = s->n[s->stage];
            return TRUE;
        }
        cinfo->err->error_exit( (j_common_ptr)cinfo );
        return FALSE;
    }

    static void SkipSrc( j_decompress_ptr cinfo, long len )
    {
        if( len <= 0 ) return;
        auto* s = (BandSrc*)cinfo->src;
        while( (size_t)len > s->pub.bytes_in_buffer )
        {
            len -= (long)s->pub.bytes_in_buffer;
            if( !FillSrc( cinfo ) ) return;
        }
        s->pub.next_input_byte += len;
        s->pub.bytes_in_buffer -= (size_t)len;
    }

    static boolean ResyncSrc( j_decompress_ptr cinfo, int )
    {
        // A band starts after a restart marker, so its marker numbering no
        // longer matches libjpeg's expectation starting at RST0. Accept any RST.
        if( cinfo->unread_marker >= 0xD0 && cinfo->unread_marker <= 0xD7 )
        {
            cinfo->unread_marker = 0;
            return TRUE;
        }
        cinfo->err->error_exit( (j_common_ptr)cinfo );
        return FALSE;
    }

    static void TermSrc( j_decompress_ptr ) {}

    JpgBandDecoder( const uint8_t* data, std::vector<uint8_t> header, size_t sofHeightOffset,
                    size_t prefixEnd, size_t scanEnd, uint32_t width, uint32_t height, unsigned dri,
                    uint32_t mcuRowH, uint32_t intervalRows, uint32_t vmax, uint32_t totalIntervals,
                    uint32_t intervalsPerBand, uint32_t bands, std::vector<size_t> rsts, TaskDispatch* td, size_t queue,
                    J_COLOR_SPACE outSpace, int bpp, bool direct )
        : m_data( data )
        , m_header( std::move( header ) )
        , m_sofHeightOffset( sofHeightOffset )
        , m_prefixEnd( prefixEnd )
        , m_scanEnd( scanEnd )
        , m_width( width )
        , m_height( height )
        , m_dri( dri )
        , m_mcuRowH( mcuRowH )
        , m_intervalRows( intervalRows )
        , m_vmax( vmax )
        , m_totalIntervals( totalIntervals )
        , m_intervalsPerBand( intervalsPerBand )
        , m_rowsPerBand( intervalsPerBand * intervalRows * mcuRowH )
        , m_bands( bands )
        , m_rsts( std::move( rsts ) )
        , m_td( td )
        , m_queue( queue )
        , m_outSpace( outSpace )
        , m_bpp( bpp )
    {
        if( direct ) return;
        const uint32_t slots = std::min<uint32_t>( (uint32_t)td->NumWorkers() + 1, bands );
        m_slots.resize( slots );
        const size_t slotBytes = (size_t)m_width * m_bpp * m_rowsPerBand;
        for( uint32_t i = 0; i < slots; i++ )
        {
            m_slots[i].reset( new uint8_t[slotBytes] );
        }
    }

    void DecodeBand( uint32_t band, uint8_t* dst )
    {
        static const uint8_t eoi[2] = { 0xFF, 0xD9 };
        const uint32_t startInt = band * m_intervalsPerBand;
        const uint32_t endInt = std::min<uint32_t>( startInt + m_intervalsPerBand, m_totalIntervals );
        const uint32_t halo = m_vmax > 1 ? 1 : 0;
        const uint32_t decStartInt = startInt > 0 ? startInt - halo : 0;
        const uint32_t decEndInt = endInt < m_totalIntervals ? endInt + halo : endInt;

        const size_t slStart = decStartInt == 0 ? m_prefixEnd : m_rsts[decStartInt - 1] + 2;
        const size_t slEnd = decEndInt < m_totalIntervals ? m_rsts[decEndInt - 1] + 2 : m_scanEnd;
        if( slEnd <= slStart )
        {
            m_failed.store( true, std::memory_order_relaxed );
            return;
        }

        const uint32_t baseRow = decStartInt * m_intervalRows * m_mcuRowH;
        const uint32_t decodedEndRow = std::min<uint32_t>( decEndInt * m_intervalRows * m_mcuRowH, m_height );
        const uint32_t synthHeight = decodedEndRow - baseRow;

        auto header = m_header;
        const uint32_t sh = synthHeight;
        header[m_sofHeightOffset] = (uint8_t)( sh >> 8 );
        header[m_sofHeightOffset + 1] = (uint8_t)( sh & 0xFF );

        struct BandError
        {
            JpgErrorMgr err;
            bool truncated = false;
        } bandErr;

        auto cOwner = std::make_unique<jpeg_decompress_struct>();
        auto* c = cOwner.get();
        c->err = jpeg_std_error( &bandErr.err.pub );
        bandErr.err.pub.error_exit = []( j_common_ptr ci ) {
            longjmp( ( (JpgErrorMgr*)ci->err )->setjmp_buffer, 1 );
        };
        bandErr.err.pub.emit_message = []( j_common_ptr ci, int msg_level ) {
            if( msg_level < 0 )
            {
                if( ci->err->msg_code == JWRN_HIT_MARKER )
                {
                    ( (BandError*)ci->client_data )->truncated = true;
                }
                ci->err->output_message( ci );
            }
        };
        if( setjmp( bandErr.err.setjmp_buffer ) )
        {
            bandErr.err.pub.output_message( (j_common_ptr)c );
            jpeg_destroy_decompress( c );
            m_failed.store( true, std::memory_order_relaxed );
            return;
        }
        jpeg_create_decompress( c );
        c->client_data = &bandErr;

        BandSrc src{};
        src.p[0] = header.data();
        src.n[0] = header.size();
        src.p[1] = m_data + slStart;
        src.n[1] = slEnd - slStart;
        src.p[2] = eoi;
        src.n[2] = sizeof( eoi );
        src.pub.init_source = InitSrc;
        src.pub.fill_input_buffer = FillSrc;
        src.pub.skip_input_data = SkipSrc;
        src.pub.resync_to_restart = ResyncSrc;
        src.pub.term_source = TermSrc;
        c->src = &src.pub;

        jpeg_read_header( c, TRUE );
        c->out_color_space = m_outSpace;
        // Start with a zero restart counter so the first MCU initializes the
        // entropy decoder from a synthetic RST0; the real markers then follow.
        c->restart_interval = 0;
        jpeg_start_decompress( c );
        c->restart_interval = m_dri;
        c->unread_marker = 0xD0;

        if( c->output_width != m_width || c->output_height != synthHeight || c->output_components != m_bpp )
        {
            jpeg_destroy_decompress( c );
            m_failed.store( true, std::memory_order_relaxed );
            return;
        }

        const uint32_t y0 = startInt * m_intervalRows * m_mcuRowH;
        const uint32_t bandRows = std::min<uint32_t>( m_rowsPerBand, m_height - y0 );
        const uint32_t skipRows = y0 - baseRow;
        if( skipRows )
        {
            uint32_t s = 0;
            while( s < skipRows )
            {
                JSAMPROW rp = dst;
                if( jpeg_read_scanlines( c, &rp, 1 ) != 1 )
                {
                    jpeg_destroy_decompress( c );
                    m_failed.store( true, std::memory_order_relaxed );
                    return;
                }
                s++;
            }
        }

        uint32_t n = 0;
        while( n < bandRows )
        {
            JSAMPROW rows[64];
            const uint32_t batch = std::min<uint32_t>( 64, bandRows - n );
            for( uint32_t i = 0; i < batch; i++ )
            {
                rows[i] = dst + (size_t)( n + i ) * m_width * m_bpp;
            }
            const JDIMENSION got = jpeg_read_scanlines( c, rows, batch );
            if( got == 0 )
            {
                jpeg_destroy_decompress( c );
                m_failed.store( true, std::memory_order_relaxed );
                return;
            }
            n += (uint32_t)got;
        }

        // Bottom halo rows are intentionally left unread; decoding them would
        // only produce output that is discarded.
        jpeg_destroy_decompress( c );
        if( bandErr.truncated ) m_failed.store( true, std::memory_order_relaxed );
    }

    const uint8_t* m_data;
    std::vector<uint8_t> m_header;
    size_t m_sofHeightOffset;
    size_t m_prefixEnd;
    size_t m_scanEnd;
    uint32_t m_width;
    uint32_t m_height;
    unsigned m_dri;
    uint32_t m_mcuRowH;
    uint32_t m_intervalRows;
    uint32_t m_vmax;
    uint32_t m_totalIntervals;
    uint32_t m_intervalsPerBand;
    uint32_t m_rowsPerBand;
    uint32_t m_bands;
    std::vector<size_t> m_rsts;
    TaskDispatch* m_td;
    size_t m_queue;
    J_COLOR_SPACE m_outSpace;
    int m_bpp;
    std::vector<std::unique_ptr<uint8_t[]>> m_slots;
    uint32_t m_row = 0;
    uint32_t m_waveStart = 0;
    uint32_t m_waveCount = 0;
    std::atomic<bool> m_failed{ false };
};
}

struct BaseDecodeRing
{
    static constexpr size_t SlotCount = 4;

    BaseDecodeRing( jpeg_decompress_struct* cinfo, uint32_t width, uint32_t height, uint32_t chunkRows, bool direct, bool rgbx )
        : m_cinfo( cinfo )
        , m_width( width )
        , m_height( height )
        , m_chunkRows( chunkRows )
        , m_direct( direct )
        , m_rgbx( rgbx )
    {
        for( auto& s : m_slots ) s.reset( new uint8_t[(size_t)width * 4 * chunkRows] );
        m_rows.resize( SlotCount );
        m_rowCounts.resize( SlotCount );
        m_rowPtrs.resize( chunkRows );
        if( !direct ) m_rowBuf.reset( new uint8_t[(size_t)width * 4 + 1] );
    }

    ~BaseDecodeRing()
    {
        Stop();
    }

    void Start()
    {
        m_thread = std::thread( [this] { Run(); } );
    }

    bool WaitChunk( uint8_t*& buf, uint32_t& row, uint32_t& rows )
    {
        std::unique_lock lock( m_mutex );
        m_cvNotEmpty.wait( lock, [this] { return m_count > 0 || m_done || m_failed || m_stopped; } );
        if( m_failed || m_stopped || m_count == 0 ) return false;
        buf = m_slots[m_read].get();
        row = m_rows[m_read];
        rows = m_rowCounts[m_read];
        return true;
    }

    void ReleaseChunk()
    {
        std::lock_guard lock( m_mutex );
        m_read = ( m_read + 1 ) % SlotCount;
        --m_count;
        m_cvNotFull.notify_one();
    }

    void Join()
    {
        if( m_thread.joinable() ) m_thread.join();
    }

    [[nodiscard]] bool Failed()
    {
        std::lock_guard lock( m_mutex );
        return m_failed;
    }

private:
    void Stop()
    {
        {
            std::lock_guard lock( m_mutex );
            m_stopped = true;
        }
        m_cvNotFull.notify_all();
        Join();
    }

    void Fail()
    {
        std::lock_guard lock( m_mutex );
        m_failed = true;
        m_done = true;
        m_cvNotEmpty.notify_all();
        m_cvNotFull.notify_all();
    }

    void Run()
    {
        JpgErrorMgr jerr;
        m_cinfo->err = jpeg_std_error( &jerr.pub );
        jerr.pub.error_exit = []( j_common_ptr cinfo ) { longjmp( ((JpgErrorMgr*)cinfo->err)->setjmp_buffer, 1 ); };
        if( setjmp( jerr.setjmp_buffer ) )
        {
            jpeg_abort( (j_common_ptr)m_cinfo );
            Fail();
            return;
        }

#ifdef JCS_EXTENSIONS
        if( m_rgbx ) m_cinfo->out_color_space = JCS_EXT_RGBX;
#endif
        jpeg_start_decompress( m_cinfo );
        if( m_cinfo->output_width != m_width || m_cinfo->output_height != m_height )
        {
            Fail();
            return;
        }
        const auto comps = m_cinfo->output_components;
        uint32_t row = 0;
        while( row < m_height )
        {
            size_t slotIdx = 0;
            {
                std::unique_lock lock( m_mutex );
                m_cvNotFull.wait( lock, [this] { return m_count < SlotCount || m_stopped; } );
                if( m_stopped ) return;
                slotIdx = m_write;
            }
            const uint32_t want = std::min<uint32_t>( m_chunkRows, m_height - row );
            const uint32_t n = ReadJpegRows( m_cinfo, m_slots[slotIdx].get(), m_rowPtrs.data(), m_rowBuf.get(),
                                             m_width, want, m_direct, comps );
            if( n == 0 ) break;
            {
                std::lock_guard lock( m_mutex );
                m_rows[slotIdx] = row;
                m_rowCounts[slotIdx] = n;
                m_write = ( slotIdx + 1 ) % SlotCount;
                m_count++;
                m_cvNotEmpty.notify_one();
            }
            row += n;
        }
        if( row != m_height )
        {
            Fail();
            return;
        }
        jpeg_finish_decompress( m_cinfo );
        {
            std::lock_guard lock( m_mutex );
            m_done = true;
            m_cvNotEmpty.notify_all();
        }
    }

    jpeg_decompress_struct* m_cinfo;
    uint32_t m_width;
    uint32_t m_height;
    uint32_t m_chunkRows;
    bool m_direct;
    bool m_rgbx;

    std::unique_ptr<uint8_t[]> m_slots[SlotCount];
    std::vector<uint32_t> m_rows;
    std::vector<uint32_t> m_rowCounts;
    std::vector<JSAMPROW> m_rowPtrs;
    std::unique_ptr<uint8_t[]> m_rowBuf;

    std::mutex m_mutex;
    std::condition_variable m_cvNotEmpty;
    std::condition_variable m_cvNotFull;
    size_t m_read = 0;
    size_t m_write = 0;
    size_t m_count = 0;
    bool m_done = false;
    bool m_failed = false;
    bool m_stopped = false;
    std::thread m_thread;
};

std::unique_ptr<Bitmap> JpgLoader::LoadNoColorspace()
{
    if( !m_cinfo && !Open() ) return nullptr;

    static const bool extensions = HasJpegColorspaceExtensions();

    JpgErrorMgr jerr;
    m_cinfo->err = jpeg_std_error( &jerr.pub );
    jerr.pub.error_exit = []( j_common_ptr cinfo ) { longjmp( ((JpgErrorMgr*)cinfo->err)->setjmp_buffer, 1 ); };
    if( setjmp( jerr.setjmp_buffer ) ) return nullptr;

#ifdef JCS_EXTENSIONS
    if( extensions && !m_cmyk ) m_cinfo->out_color_space = JCS_EXT_RGBX;
#endif
    jpeg_start_decompress( m_cinfo );

    auto bmp = std::make_unique<Bitmap>( m_cinfo->output_width, m_cinfo->output_height, m_orientation );
    auto ptr = bmp->Data();

    if( m_cmyk || extensions )
    {
        while( m_cinfo->output_scanline < m_cinfo->output_height )
        {
            jpeg_read_scanlines( m_cinfo, &ptr, 1 );
            ptr += m_cinfo->output_width * 4;
        }
    }
    else
    {
        const auto comps = m_cinfo->output_components;
        auto row = new uint8_t[m_cinfo->output_width * comps + 1];
        while( m_cinfo->output_scanline < m_cinfo->output_height )
        {
            jpeg_read_scanlines( m_cinfo, &row, 1 );
            if( comps == 1 )
            {
                for( int i=0; i<m_cinfo->output_width; i++ )
                {
                    const uint32_t col = uint32_t( row[i] ) * 0x010101u | 0xFF000000u;
                    memcpy( ptr, &col, 4 );
                    ptr += 4;
                }
            }
            else
            {
                for( int i=0; i<m_cinfo->output_width; i++ )
                {
                    uint32_t col;
                    memcpy( &col, row + i * 3, 4 );
                    col |= 0xFF000000;
                    memcpy( ptr, &col, 4 );
                    ptr += 4;
                }
            }
        }
        delete[] row;
    }

    jpeg_finish_decompress( m_cinfo );
    return bmp;
}

std::unique_ptr<Bitmap> JpgLoader::DecodeSdrFull()
{
    auto bmp = LoadNoColorspace();
    if( !bmp ) return nullptr;
    ApplySdrTransform( bmp.get() );
    return bmp;
}

void JpgLoader::ApplySdrTransform( Bitmap* bmp )
{
    if( !m_iccData && !m_cmyk ) return;

    cmsHPROFILE profileIn = nullptr;
    auto profileOut = cmsCreate_sRGBProfile();
    if( m_iccData )
    {
        mclog( LogLevel::Info, "ICC profile size: %u", m_iccSz );
        profileIn = cmsOpenProfileFromMem( m_iccData, m_iccSz );
    }
    else if( m_cmyk )
    {
        Unembed( CmykIcm );
        profileIn = cmsOpenProfileFromMem( CmykIcm->data(), CmykIcm->size() );
    }

    const auto px = PixelCount( bmp->Width(), bmp->Height() );
    bool transformed = false;
    if( profileIn && profileOut && !m_cmyk )
    {
        FastIccTransform fast( profileIn, profileOut );
        if( fast.PrepareU8() )
        {
            if( fast.IsIdentityU8() || fast.RunU8( m_td, bmp->Data(), px ) ) transformed = true;
        }
    }
    if( !transformed && profileIn )
    {
        auto transform = cmsCreateTransform( profileIn, m_cmyk ? TYPE_CMYK_8_REV : TYPE_RGBA_8, profileOut, TYPE_RGBA_8, INTENT_PERCEPTUAL, m_cmyk ? 0 : cmsFLAGS_COPY_ALPHA );
        if( transform )
        {
            CmsTransform( m_td, transform, bmp->Data(), bmp->Data(), px );
            cmsDeleteTransform( transform );
        }
    }
    if( profileIn ) cmsCloseProfile( profileIn );
    cmsCloseProfile( profileOut );

    if( m_cmyk ) bmp->SetAlpha( 0xFF );
}

namespace
{
// Bounds-checked big-endian reader for the ISO 21496-1 metadata block.
struct BeReader
{
    const uint8_t* ptr;
    size_t left;

    bool ReadU8( uint8_t& v )
    {
        if( left < 1 ) return false;
        v = *ptr++;
        left -= 1;
        return true;
    }
    bool ReadU16( uint16_t& v )
    {
        if( left < 2 ) return false;
        memcpy( &v, ptr, 2 );
        v = ntohs( v );
        ptr += 2;
        left -= 2;
        return true;
    }
    bool ReadU32( uint32_t& v )
    {
        if( left < 4 ) return false;
        memcpy( &v, ptr, 4 );
        v = ntohl( v );
        ptr += 4;
        left -= 4;
        return true;
    }
    bool ReadI32( int32_t& v )
    {
        uint32_t u;
        if( !ReadU32( u ) ) return false;
        v = (int32_t)u;
        return true;
    }
    bool ReadBytes( void* dst, size_t n )
    {
        if( left < n ) return false;
        memcpy( dst, ptr, n );
        ptr += n;
        left -= n;
        return true;
    }
};
}

struct IsoChannel
{
    int32_t gainMapMinNumerator;
    uint32_t gainMapMinDenominator;
    int32_t gainMapMaxNumerator;
    uint32_t gainMapMaxDenominator;
    uint32_t gammaNumerator;
    uint32_t gammaDenominator;
    int32_t baseOffsetNumerator;
    uint32_t baseOffsetDenominator;
    int32_t alternateOffsetNumerator;
    uint32_t alternateOffsetDenominator;
};

struct Channel
{
    float gamma;
    float gainMapMin, gainMapMax;
    float offsetSdr, offsetHdr;
};

// Zero denominators divide to inf/nan and gamma 0 turns into 1/0 in the expansion powf,
// so finiteness plus a positive gamma reject every malformed value, parsed or computed.
// log2 gains beyond 32 would overflow exp2 to inf in the boost regardless of base values.
static bool ValidChannel( const Channel& ch )
{
    return isfinite( ch.gamma ) && isfinite( ch.gainMapMin ) && isfinite( ch.gainMapMax ) &&
           isfinite( ch.offsetSdr ) && isfinite( ch.offsetHdr ) && ch.gamma > 0.f &&
           fabsf( ch.gainMapMin ) < 32.f && fabsf( ch.gainMapMax ) < 32.f;
}

static bool ReadIsoChannel( BeReader& rd, Channel& out )
{
    IsoChannel ch;
    if( !rd.ReadBytes( &ch, sizeof( IsoChannel ) ) ) return false;

    ch.gainMapMinNumerator = ntohl( ch.gainMapMinNumerator );
    ch.gainMapMinDenominator = ntohl( ch.gainMapMinDenominator );
    ch.gainMapMaxNumerator = ntohl( ch.gainMapMaxNumerator );
    ch.gainMapMaxDenominator = ntohl( ch.gainMapMaxDenominator );
    ch.gammaNumerator = ntohl( ch.gammaNumerator );
    ch.gammaDenominator = ntohl( ch.gammaDenominator );
    ch.baseOffsetNumerator = ntohl( ch.baseOffsetNumerator );
    ch.baseOffsetDenominator = ntohl( ch.baseOffsetDenominator );
    ch.alternateOffsetNumerator = ntohl( ch.alternateOffsetNumerator );
    ch.alternateOffsetDenominator = ntohl( ch.alternateOffsetDenominator );

    out = {
        .gamma = float( ch.gammaNumerator ) / float( ch.gammaDenominator ),
        .gainMapMin = float( ch.gainMapMinNumerator ) / float( ch.gainMapMinDenominator ),
        .gainMapMax = float( ch.gainMapMaxNumerator ) / float( ch.gainMapMaxDenominator ),
        .offsetSdr = float( ch.baseOffsetNumerator ) / float( ch.baseOffsetDenominator ),
        .offsetHdr = float( ch.alternateOffsetNumerator ) / float( ch.alternateOffsetDenominator )
    };
    return ValidChannel( out );
}

#if defined __SSE4_1__ && defined __FMA__
static inline __m128 LoadGain4( const half_float::half* ptr )
{
#if defined __F16C__
    return _mm_cvtph_ps( _mm_loadl_epi64( reinterpret_cast<const __m128i*>( ptr ) ) );
#else
    return _mm_set_ps( float( ptr[3] ), float( ptr[2] ), float( ptr[1] ), float( ptr[0] ) );
#endif
}

#if defined __AVX2__
static inline __m256 LoadGain8( const half_float::half* ptr )
{
#if defined __F16C__
    return _mm256_cvtph_ps( _mm_loadu_si128( reinterpret_cast<const __m128i*>( ptr ) ) );
#else
    return _mm256_set_m128( LoadGain4( ptr + 4 ), LoadGain4( ptr ) );
#endif
}
#endif
#endif

#if defined __SSE4_1__ && defined __FMA__ && defined __AVX512F__
template<typename Out>
static inline void StoreHdr16( Out* dst, __m512 v )
{
    if constexpr( std::is_same_v<Out, half_float::half> )
    {
#ifdef __F16C__
        _mm256_storeu_si256( reinterpret_cast<__m256i*>( dst ), _mm512_cvtps_ph( v, _MM_FROUND_TO_NEAREST_INT ) );
#else
        alignas( 64 ) float tmp[16];
        _mm512_store_ps( tmp, v );
        for( int i = 0; i < 16; i++ ) dst[i] = half_float::half( tmp[i] );
#endif
    }
    else
    {
        _mm512_storeu_ps( dst, v );
    }
}
#endif

#if defined __SSE4_1__ && defined __FMA__ && defined __AVX2__
template<typename Out>
static inline void StoreHdr8( Out* dst, __m256 v )
{
    if constexpr( std::is_same_v<Out, half_float::half> )
    {
#ifdef __F16C__
        _mm_storeu_si128( reinterpret_cast<__m128i*>( dst ), _mm256_cvtps_ph( v, _MM_FROUND_TO_NEAREST_INT ) );
#else
        alignas( 32 ) float tmp[8];
        _mm256_store_ps( tmp, v );
        for( int i = 0; i < 8; i++ ) dst[i] = half_float::half( tmp[i] );
#endif
    }
    else
    {
        _mm256_storeu_ps( dst, v );
    }
}
#endif

#if defined __SSE4_1__ && defined __FMA__
template<typename Out>
static inline void StoreHdr4( Out* dst, __m128 v )
{
    if constexpr( std::is_same_v<Out, half_float::half> )
    {
#ifdef __F16C__
        _mm_storel_epi64( reinterpret_cast<__m128i*>( dst ), _mm_cvtps_ph( v, _MM_FROUND_TO_NEAREST_INT ) );
#else
        alignas( 16 ) float tmp[4];
        _mm_store_ps( tmp, v );
        for( int i = 0; i < 4; i++ ) dst[i] = half_float::half( tmp[i] );
#endif
    }
    else
    {
        _mm_storeu_ps( dst, v );
    }
}
#endif

template<typename Out>
static inline void StoreHdrPixel( Out* dst, float r, float g, float b )
{
    if constexpr( std::is_same_v<Out, half_float::half> )
    {
        dst[0] = half_float::half( r );
        dst[1] = half_float::half( g );
        dst[2] = half_float::half( b );
        dst[3] = half_float::half( 1.f );
    }
    else
    {
        dst[0] = r;
        dst[1] = g;
        dst[2] = b;
        dst[3] = 1.f;
    }
}

template<typename Out>
static void ApplyGainMapChunk( Out* dst, const float* sdr, const half_float::half* gm, size_t sz, const Channel* ch )
{
#if defined __SSE4_1__ && defined __FMA__
    const float gainMapMin[4] = { ch[0].gainMapMin, ch[1].gainMapMin, ch[2].gainMapMin, 0 };
    const float gainMapMax[4] = { ch[0].gainMapMax, ch[1].gainMapMax, ch[2].gainMapMax, 0 };
    const float offsetSdr[4] = { ch[0].offsetSdr, ch[1].offsetSdr, ch[2].offsetSdr, 0 };
    const float offsetHdr[4] = { ch[0].offsetHdr, ch[1].offsetHdr, ch[2].offsetHdr, 0 };

    __m128 vGainMapMin = _mm_loadu_ps( gainMapMin );
    __m128 vGainMapMax = _mm_loadu_ps( gainMapMax );
    __m128 vOffsetSdr = _mm_loadu_ps( offsetSdr );
    __m128 vOffsetHdr = _mm_loadu_ps( offsetHdr );

#  ifdef __AVX512F__
    __m512 vGainMapMin512 = _mm512_broadcast_f32x4( vGainMapMin );
    __m512 vGainMapMax512 = _mm512_broadcast_f32x4( vGainMapMax );
    __m512 vOffsetSdr512 = _mm512_broadcast_f32x4( vOffsetSdr );
    __m512 vOffsetHdr512 = _mm512_broadcast_f32x4( vOffsetHdr );

    while( sz >= 4 )
    {
        __m512 vGm = _mm512_cvtph_ps( _mm256_loadu_si256( reinterpret_cast<const __m256i*>( gm ) ) );
        __m512 vGm1 = _mm512_sub_ps( _mm512_set1_ps( 1.f ), vGm );
        __m512 vGm2 = _mm512_mul_ps( vGm, vGainMapMax512 );
        __m512 logBoost = _mm512_fmadd_ps( vGm1, vGainMapMin512, vGm2 );
        __m512 logBoostExp = _mm512_exp_ps( logBoost );

        __m512 vSdr = _mm512_loadu_ps( sdr );
        __m512 vSdr1 = _mm512_add_ps( vSdr, vOffsetSdr512 );
        __m512 vHdr = _mm512_fmsub_ps( vSdr1, logBoostExp, vOffsetHdr512 );
        __m512 vHdr1 = _mm512_mask_blend_ps( 0x8888, vHdr, _mm512_set1_ps( 1.f ) );

        StoreHdr16( dst, _mm512_max_ps( vHdr1, _mm512_setzero_ps() ) );

        dst += 16;
        gm += 16;
        sdr += 16;
        sz -= 4;
    }
#  endif

#  ifdef __AVX2__
    __m256 vGainMapMin256 = _mm256_set_m128( vGainMapMin, vGainMapMin );
    __m256 vGainMapMax256 = _mm256_set_m128( vGainMapMax, vGainMapMax );
    __m256 vOffsetSdr256 = _mm256_set_m128( vOffsetSdr, vOffsetSdr );
    __m256 vOffsetHdr256 = _mm256_set_m128( vOffsetHdr, vOffsetHdr );

    while( sz >= 2 )
    {
        __m256 vGm = LoadGain8( gm );
        __m256 vGm1 = _mm256_sub_ps( _mm256_set1_ps( 1.f ), vGm );
        __m256 vGm2 = _mm256_mul_ps( vGm, vGainMapMax256 );
        __m256 logBoost = _mm256_fmadd_ps( vGm1, vGainMapMin256, vGm2 );
        __m256 logBoostExp = _mm256_exp_ps( logBoost );

        __m256 vSdr = _mm256_loadu_ps( sdr );
        __m256 vSdr1 = _mm256_add_ps( vSdr, vOffsetSdr256 );
        __m256 vHdr = _mm256_fmsub_ps( vSdr1, logBoostExp, vOffsetHdr256 );
        __m256 vHdr1 = _mm256_blend_ps( vHdr, _mm256_set1_ps( 1.f ), 0x88 );

        StoreHdr8( dst, _mm256_max_ps( vHdr1, _mm256_setzero_ps() ) );

        gm += 8;
        sdr += 8;
        dst += 8;
        sz -= 2;
    }
#  endif

    while( sz-- > 0 )
    {
        __m128 vGm = LoadGain4( gm );
        __m128 vGm1 = _mm_sub_ps( _mm_set1_ps( 1.f ), vGm );
        __m128 vGm2 = _mm_mul_ps( vGm, vGainMapMax );
        __m128 logBoost = _mm_fmadd_ps( vGm1, vGainMapMin, vGm2 );
        __m128 logBoostExp = _mm_exp_ps( logBoost );

        __m128 vSdr = _mm_loadu_ps( sdr );
        __m128 vSdr1 = _mm_add_ps( vSdr, vOffsetSdr );
        __m128 vHdr = _mm_fmsub_ps( vSdr1, logBoostExp, vOffsetHdr );
        __m128 vHdr1 = _mm_blend_ps( vHdr, _mm_set1_ps( 1.f ), 0x8 );

        StoreHdr4( dst, _mm_max_ps( vHdr1, _mm_setzero_ps() ) );

        gm += 4;
        sdr += 4;
        dst += 4;
    }
#else
    while( sz-- > 0 )
    {
        const auto gmR = float( *gm++ );
        const auto gmG = float( *gm++ );
        const auto gmB = float( *gm++ );
        gm++;

        const auto logBoostR = ch[0].gainMapMin * ( 1.f - gmR ) + ch[0].gainMapMax * gmR;
        const auto logBoostG = ch[1].gainMapMin * ( 1.f - gmG ) + ch[1].gainMapMax * gmG;
        const auto logBoostB = ch[2].gainMapMin * ( 1.f - gmB ) + ch[2].gainMapMax * gmB;

        const auto r = ( *sdr++ + ch[0].offsetSdr ) * exp2( logBoostR ) - ch[0].offsetHdr;
        const auto g = ( *sdr++ + ch[1].offsetSdr ) * exp2( logBoostG ) - ch[1].offsetHdr;
        const auto b = ( *sdr++ + ch[2].offsetSdr ) * exp2( logBoostB ) - ch[2].offsetHdr;
        sdr++;

        StoreHdrPixel( dst, fmaxf( r, 0.f ), fmaxf( g, 0.f ), fmaxf( b, 0.f ) );
        dst += 4;
    }
#endif
}

template<typename Out>
static void ApplyGainMap( Out* dst, const float* sdr, const half_float::half* gm, size_t sz, Channel* ch, TaskDispatch* td )
{
    if( !td )
    {
        ApplyGainMapChunk( dst, sdr, gm, sz, ch );
        return;
    }
    while( sz > 0 )
    {
        auto chunk = std::min<size_t>( sz, 128 * 1024 );
        td->Queue( [dst, sdr, gm, chunk, ch] {
            ApplyGainMapChunk( dst, sdr, gm, chunk, ch );
        } );
        dst += chunk * 4;
        sdr += chunk * 4;
        gm += chunk * 4;
        sz -= chunk;
    }
    td->Sync();
}

template<typename Out>
static void ApplyGainMapGrayChunk( Out* dst, const float* sdr, const half_float::half* gm, size_t sz, const Channel* ch )
{
#if defined __SSE4_1__ && defined __FMA__
    const float gainMapMin[4] = { ch[0].gainMapMin, ch[1].gainMapMin, ch[2].gainMapMin, 0 };
    const float gainMapMax[4] = { ch[0].gainMapMax, ch[1].gainMapMax, ch[2].gainMapMax, 0 };
    const float offsetSdr[4] = { ch[0].offsetSdr, ch[1].offsetSdr, ch[2].offsetSdr, 0 };
    const float offsetHdr[4] = { ch[0].offsetHdr, ch[1].offsetHdr, ch[2].offsetHdr, 0 };

    __m128 vGainMapMin = _mm_loadu_ps( gainMapMin );
    __m128 vGainMapMax = _mm_loadu_ps( gainMapMax );
    __m128 vOffsetSdr = _mm_loadu_ps( offsetSdr );
    __m128 vOffsetHdr = _mm_loadu_ps( offsetHdr );

#  ifdef __AVX512F__
    __m512 vGainMapMin512 = _mm512_broadcast_f32x4( vGainMapMin );
    __m512 vGainMapMax512 = _mm512_broadcast_f32x4( vGainMapMax );
    __m512 vOffsetSdr512 = _mm512_broadcast_f32x4( vOffsetSdr );
    __m512 vOffsetHdr512 = _mm512_broadcast_f32x4( vOffsetHdr );
    const __m512i laneSel = _mm512_setr_epi32( 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3 );
    const __m512 one = _mm512_set1_ps( 1.f ), zero = _mm512_setzero_ps();

    if( ch[0].gainMapMin == ch[1].gainMapMin && ch[0].gainMapMin == ch[2].gainMapMin &&
        ch[0].gainMapMax == ch[1].gainMapMax && ch[0].gainMapMax == ch[2].gainMapMax &&
        ch[0].offsetSdr == ch[1].offsetSdr && ch[0].offsetSdr == ch[2].offsetSdr &&
        ch[0].offsetHdr == ch[1].offsetHdr && ch[0].offsetHdr == ch[2].offsetHdr )
    {
        const __m512 gainMapMin = _mm512_set1_ps( ch[0].gainMapMin );
        const __m512 gainMapMax = _mm512_set1_ps( ch[0].gainMapMax );
        const __m512 offsetSdr = _mm512_set1_ps( ch[0].offsetSdr );
        const __m512 offsetHdr = _mm512_set1_ps( ch[0].offsetHdr );
        const __m512i laneSel1 = _mm512_setr_epi32( 4, 4, 4, 4, 5, 5, 5, 5, 6, 6, 6, 6, 7, 7, 7, 7 );
        const __m512i laneSel2 = _mm512_setr_epi32( 8, 8, 8, 8, 9, 9, 9, 9, 10, 10, 10, 10, 11, 11, 11, 11 );
        const __m512i laneSel3 = _mm512_setr_epi32( 12, 12, 12, 12, 13, 13, 13, 13, 14, 14, 14, 14, 15, 15, 15, 15 );

        auto Blend = [&]( const float* s, __m512 boost ) -> __m512
        {
            const __m512 hdr = _mm512_fmsub_ps( _mm512_add_ps( _mm512_loadu_ps( s ), offsetSdr ), boost, offsetHdr );
            return _mm512_max_ps( _mm512_mask_blend_ps( 0x8888, hdr, one ), zero );
        };

        while( sz >= 16 )
        {
            const __m512 gm16 = _mm512_cvtph_ps( _mm256_loadu_si256( reinterpret_cast<const __m256i*>( gm ) ) );
            const __m512 logBoost = _mm512_fmadd_ps(
                _mm512_sub_ps( one, gm16 ), gainMapMin, _mm512_mul_ps( gm16, gainMapMax ) );
            const __m512 boost = _mm512_exp_ps( logBoost );
            StoreHdr16( dst, Blend( sdr, _mm512_permutexvar_ps( laneSel, boost ) ) );
            StoreHdr16( dst + 16, Blend( sdr + 16, _mm512_permutexvar_ps( laneSel1, boost ) ) );
            StoreHdr16( dst + 32, Blend( sdr + 32, _mm512_permutexvar_ps( laneSel2, boost ) ) );
            StoreHdr16( dst + 48, Blend( sdr + 48, _mm512_permutexvar_ps( laneSel3, boost ) ) );
            dst += 64;
            sdr += 64;
            gm += 16;
            sz -= 16;
        }
    }

    while( sz >= 4 )
    {
        __m512 vGm = _mm512_permutexvar_ps( laneSel, _mm512_castps128_ps512( LoadGain4( gm ) ) );
        __m512 vGm1 = _mm512_sub_ps( _mm512_set1_ps( 1.f ), vGm );
        __m512 vGm2 = _mm512_mul_ps( vGm, vGainMapMax512 );
        __m512 logBoost = _mm512_fmadd_ps( vGm1, vGainMapMin512, vGm2 );
        __m512 logBoostExp = _mm512_exp_ps( logBoost );

        __m512 vSdr = _mm512_loadu_ps( sdr );
        __m512 vSdr1 = _mm512_add_ps( vSdr, vOffsetSdr512 );
        __m512 vHdr = _mm512_fmsub_ps( vSdr1, logBoostExp, vOffsetHdr512 );
        __m512 vHdr1 = _mm512_mask_blend_ps( 0x8888, vHdr, _mm512_set1_ps( 1.f ) );

        StoreHdr16( dst, _mm512_max_ps( vHdr1, _mm512_setzero_ps() ) );

        dst += 16;
        sdr += 16;
        gm += 4;
        sz -= 4;
    }
#  endif

#  ifdef __AVX2__
    __m256 vGainMapMin256 = _mm256_set_m128( vGainMapMin, vGainMapMin );
    __m256 vGainMapMax256 = _mm256_set_m128( vGainMapMax, vGainMapMax );
    __m256 vOffsetSdr256 = _mm256_set_m128( vOffsetSdr, vOffsetSdr );
    __m256 vOffsetHdr256 = _mm256_set_m128( vOffsetHdr, vOffsetHdr );
    const __m256i laneSel256 = _mm256_setr_epi32( 0, 0, 0, 0, 1, 1, 1, 1 );

    while( sz >= 2 )
    {
        __m256 vGm = _mm256_permutevar8x32_ps(
            _mm256_castps128_ps256( _mm_set_ps( 0.f, 0.f, float( gm[1] ), float( gm[0] ) ) ), laneSel256 );
        __m256 vGm1 = _mm256_sub_ps( _mm256_set1_ps( 1.f ), vGm );
        __m256 vGm2 = _mm256_mul_ps( vGm, vGainMapMax256 );
        __m256 logBoost = _mm256_fmadd_ps( vGm1, vGainMapMin256, vGm2 );
        __m256 logBoostExp = _mm256_exp_ps( logBoost );

        __m256 vSdr = _mm256_loadu_ps( sdr );
        __m256 vSdr1 = _mm256_add_ps( vSdr, vOffsetSdr256 );
        __m256 vHdr = _mm256_fmsub_ps( vSdr1, logBoostExp, vOffsetHdr256 );
        __m256 vHdr1 = _mm256_blend_ps( vHdr, _mm256_set1_ps( 1.f ), 0x88 );

        StoreHdr8( dst, _mm256_max_ps( vHdr1, _mm256_setzero_ps() ) );

        dst += 8;
        sdr += 8;
        gm += 2;
        sz -= 2;
    }
#  endif

    while( sz-- > 0 )
    {
        __m128 vGm = _mm_set1_ps( float( *gm++ ) );
        __m128 vGm1 = _mm_sub_ps( _mm_set1_ps( 1.f ), vGm );
        __m128 vGm2 = _mm_mul_ps( vGm, vGainMapMax );
        __m128 logBoost = _mm_fmadd_ps( vGm1, vGainMapMin, vGm2 );
        __m128 logBoostExp = _mm_exp_ps( logBoost );

        __m128 vSdr = _mm_loadu_ps( sdr );
        __m128 vSdr1 = _mm_add_ps( vSdr, vOffsetSdr );
        __m128 vHdr = _mm_fmsub_ps( vSdr1, logBoostExp, vOffsetHdr );
        __m128 vHdr1 = _mm_blend_ps( vHdr, _mm_set1_ps( 1.f ), 0x8 );

        StoreHdr4( dst, _mm_max_ps( vHdr1, _mm_setzero_ps() ) );

        dst += 4;
        sdr += 4;
    }
#else
    while( sz-- > 0 )
    {
        const auto g = float( *gm++ );

        const auto logBoostR = ch[0].gainMapMin * ( 1.f - g ) + ch[0].gainMapMax * g;
        const auto logBoostG = ch[1].gainMapMin * ( 1.f - g ) + ch[1].gainMapMax * g;
        const auto logBoostB = ch[2].gainMapMin * ( 1.f - g ) + ch[2].gainMapMax * g;

        const auto r = ( *sdr++ + ch[0].offsetSdr ) * exp2( logBoostR ) - ch[0].offsetHdr;
        const auto g2 = ( *sdr++ + ch[1].offsetSdr ) * exp2( logBoostG ) - ch[1].offsetHdr;
        const auto b = ( *sdr++ + ch[2].offsetSdr ) * exp2( logBoostB ) - ch[2].offsetHdr;
        sdr++;

        StoreHdrPixel( dst, fmaxf( r, 0.f ), fmaxf( g2, 0.f ), fmaxf( b, 0.f ) );
        dst += 4;
    }
#endif
}

template<typename Out>
static void ApplyGainMapGray( Out* dst, const float* sdr, const half_float::half* gm, size_t sz, Channel* ch, TaskDispatch* td )
{
    if( !td )
    {
        ApplyGainMapGrayChunk( dst, sdr, gm, sz, ch );
        return;
    }
    while( sz > 0 )
    {
        auto chunk = std::min<size_t>( sz, 128 * 1024 );
        td->Queue( [dst, sdr, gm, chunk, ch] {
            ApplyGainMapGrayChunk( dst, sdr, gm, chunk, ch );
        } );
        dst += chunk * 4;
        sdr += chunk * 4;
        gm += chunk;
        sz -= chunk;
    }
    td->Sync();
}

static void BuildGainMapLut( const Channel& ch, half_float::half* lut )
{
    if( ch.gamma == 1.f )
    {
        for( int i = 0; i < 256; i++ ) lut[i] = half_float::half( i / 255.f );
        return;
    }
    const auto revGamma = 1.0f / ch.gamma;
    for( int i = 0; i < 256; i++ ) lut[i] = half_float::half( powf( i / 255.f, revGamma ) );
}

static void ConvertGainMapGrayRow( const uint8_t* src, half_float::half* dst, uint32_t width, const half_float::half* lut )
{
    for( uint32_t x = 0; x < width; x++ ) dst[x] = lut[src[x]];
}

static void ConvertGainMapRgbRow( const uint8_t* src, half_float::half* dst, uint32_t width, const half_float::half (*luts)[256] )
{
    const auto* l0 = reinterpret_cast<const uint16_t*>( luts[0] );
    const auto* l1 = reinterpret_cast<const uint16_t*>( luts[1] );
    const auto* l2 = reinterpret_cast<const uint16_t*>( luts[2] );
    const uint16_t one = [] {
        half_float::half h( 1.f );
        uint16_t bits;
        memcpy( &bits, &h, sizeof( bits ) );
        return bits;
    }();
    auto* out = reinterpret_cast<uint8_t*>( dst );
    for( uint32_t x = 0; x < width; x++ )
    {
        const uint64_t v = uint64_t( l0[src[0]] )
                         | ( uint64_t( l1[src[1]] ) << 16 )
                         | ( uint64_t( l2[src[2]] ) << 32 )
                         | ( uint64_t( one ) << 48 );
        memcpy( out, &v, sizeof( v ) );
        out += sizeof( v );
        src += 3;
    }
}

static HalfPlane ResizePlane( TaskDispatch* td, const half_float::half* plane, size_t inW, size_t inH, size_t outW, size_t outH )
{
    auto data = PixelAllocUninitialized<half_float::half>( outW, outH, 1 );
    STBIR_RESIZE resize;
    stbir_resize_init( &resize, plane, inW, inH, 0, data, outW, outH, 0, STBIR_1CHANNEL, STBIR_TYPE_HALF_FLOAT );
    if( !td )
    {
        CheckPanic( stbir_resize_extended( &resize ), "Failed to resize gain map" );
    }
    else
    {
        auto threads = td->NumWorkers() + 1;
        threads = stbir_build_samplers_with_splits( &resize, threads );
        CheckPanic( threads, "Failed to build resize samplers" );
        for( size_t i = 0; i < threads; i++ )
        {
            td->Queue( [i, &resize, threads] {
                CheckPanic( stbir_resize_extended_split( &resize, i, 1 ), "Failed to resize gain map" );
            } );
        }
        td->Sync();
        stbir_free_samplers( &resize );
    }
    return HalfPlane( data, free );
}

static HalfPlane ResizeGainMapRgba( TaskDispatch* td, const half_float::half* plane, size_t inW, size_t inH, size_t outW, size_t outH )
{
    auto data = PixelAllocUninitialized<half_float::half>( outW, outH, 4 );
    STBIR_RESIZE resize;
    stbir_resize_init( &resize, plane, inW, inH, 0, data, outW, outH, 0, STBIR_RGBA, STBIR_TYPE_HALF_FLOAT );
    stbir_set_non_pm_alpha_speed_over_quality( &resize, 1 );
    if( !td )
    {
        CheckPanic( stbir_resize_extended( &resize ), "Failed to resize gain map" );
        return HalfPlane( data, free );
    }
    auto threads = td->NumWorkers() + 1;
    threads = stbir_build_samplers_with_splits( &resize, threads );
    CheckPanic( threads, "Failed to build resize samplers" );
    for( size_t i=0; i<threads; i++ )
    {
        td->Queue( [i, &resize, threads] {
            CheckPanic( stbir_resize_extended_split( &resize, i, 1 ), "Failed to resize gain map" );
        } );
    }
    td->Sync();
    stbir_free_samplers( &resize );
    return HalfPlane( data, free );
}

static void SetOpaqueAlpha( float* ptr, size_t px )
{
    while( px-- > 0 )
    {
        ptr[3] = 1.f;
        ptr += 4;
    }
}

struct GainChunkTarget
{
    half_float::half* dst;
    uint32_t width;
    uint32_t y0;
    uint32_t channels;
};

static void GainChunkCallback( const void* ptr, int numPixels, int x, int y, void* user )
{
    auto* t = (GainChunkTarget*)user;
    memcpy( t->dst + ( (size_t)( y - t->y0 ) * t->width + x ) * t->channels, ptr,
            (size_t)numPixels * t->channels * sizeof( half_float::half ) );
}

// Resizes rows [row, row+rows) of a gain map into dst, using stb_image_resize's
// full-output mapping so tiled rows stay aligned with a whole-frame resize.
static bool ResizeGainMapChunk( TaskDispatch* td, const half_float::half* plane, uint32_t inW, uint32_t inH,
                                uint32_t outW, uint32_t outH, uint32_t row, uint32_t rows, bool gray,
                                half_float::half* dst )
{
    GainChunkTarget target{ dst, outW, row, gray ? 1u : 4u };
    STBIR_RESIZE resize;
    stbir_resize_init( &resize, plane, inW, inH, 0, nullptr, (int)outW, (int)outH, 0,
                       gray ? STBIR_1CHANNEL : STBIR_RGBA, STBIR_TYPE_HALF_FLOAT );
    stbir_set_pixel_callbacks( &resize, nullptr, GainChunkCallback );
    stbir_set_user_data( &resize, &target );
    if( !gray ) stbir_set_non_pm_alpha_speed_over_quality( &resize, 1 );
    if( !stbir_set_pixel_subrect( &resize, 0, (int)row, (int)outW, (int)rows ) ) return false;

    if( !td )
    {
        return stbir_resize_extended( &resize ) != 0;
    }
    auto threads = td->NumWorkers() + 1;
    auto splits = stbir_build_samplers_with_splits( &resize, threads );
    if( !splits ) return false;
    for( size_t i = 0; i < splits; i++ )
    {
        td->Queue( [i, &resize] {
            CheckPanic( stbir_resize_extended_split( &resize, i, 1 ), "Failed to resize gain map" );
        } );
    }
    td->Sync();
    stbir_free_samplers( &resize );
    return true;
}

namespace
{
cmsHPROFILE CreateLinearProfileFromICC( const void* icc, unsigned int size )
{
    auto src = cmsOpenProfileFromMem( icc, size );
    if( !src ) return nullptr;

    const cmsCIEXYZ* r = (const cmsCIEXYZ*)cmsReadTag( src, cmsSigRedColorantTag );
    const cmsCIEXYZ* g = (const cmsCIEXYZ*)cmsReadTag( src, cmsSigGreenColorantTag );
    const cmsCIEXYZ* b = (const cmsCIEXYZ*)cmsReadTag( src, cmsSigBlueColorantTag );
    const cmsCIEXYZ* wp = (const cmsCIEXYZ*)cmsReadTag( src, cmsSigMediaWhitePointTag );

    cmsHPROFILE out = nullptr;
    if( r && g && b )
    {
        const cmsCIEXYZ* cols[3] = { r, g, b };
        cmsCIExyYTRIPLE prim;
        cmsCIExyY* dst[3] = { &prim.Red, &prim.Green, &prim.Blue };
        bool ok = true;
        for( int i = 0; i < 3 && ok; i++ )
        {
            const auto sum = cols[i]->X + cols[i]->Y + cols[i]->Z;
            if( sum <= 1e-6 )
            {
                ok = false;
                break;
            }
            dst[i]->x = cols[i]->X / sum;
            dst[i]->y = cols[i]->Y / sum;
            dst[i]->Y = 1;
        }
        if( ok )
        {
            cmsCIExyY white = { 0.3457, 0.3585, 1 };
            if( wp && wp->X + wp->Y + wp->Z > 1e-6 )
            {
                const auto sum = wp->X + wp->Y + wp->Z;
                white.x = wp->X / sum;
                white.y = wp->Y / sum;
            }
            cmsToneCurve* linear = cmsBuildGamma( nullptr, 1 );
            cmsToneCurve* curves[3] = { linear, linear, linear };
            out = cmsCreateRGBProfile( &white, &prim, curves );
            cmsFreeToneCurve( linear );
        }
    }
    cmsCloseProfile( src );
    return out;
}
}

static bool ProbeAlternateSpace( const uint8_t* mapped, size_t mappedSize, int64_t offset, cmsHPROFILE& altProfile )
{
    altProfile = nullptr;

    jpeg_decompress_struct cinfo;
    JpgErrorMgr jerr;
    cinfo.err = jpeg_std_error( &jerr.pub );
    jerr.pub.error_exit = []( j_common_ptr cinfo ) { longjmp( ((JpgErrorMgr*)cinfo->err)->setjmp_buffer, 1 ); };
    if( setjmp( jerr.setjmp_buffer ) )
    {
        jpeg_destroy_decompress( &cinfo );
        return false;
    }

    jpeg_create_decompress( &cinfo );
    jpeg_mem_src( &cinfo, mapped + (size_t)offset, (unsigned long)( mappedSize - (size_t)offset ) );
    jpeg_save_markers( &cinfo, JPEG_APP0 + 2, 0xFFFF );
    jpeg_read_header( &cinfo, TRUE );

    bool alternate = false;
    auto marker = cinfo.marker_list;
    while( marker )
    {
        if( marker->marker == JPEG_APP0 + 2 && marker->data_length > 28 &&
            memcmp( marker->data, "urn:iso:std:iso:ts:21496:-1\0", 28 ) == 0 )
        {
            BeReader rd{ marker->data + 28, (size_t)marker->data_length - 28 };
            uint32_t version = 0;
            uint8_t flags = 0;
            if( rd.ReadU32( version ) && !( version >> 16 ) && rd.ReadU8( flags ) && !( flags & 0x37 ) )
            {
                alternate = ( flags & 0x40 ) == 0;
            }
            break;
        }
        marker = marker->next;
    }

    if( alternate )
    {
        uint8_t* icc = nullptr;
        unsigned int size = 0;
        if( jpeg_read_icc_profile( &cinfo, &icc, &size ) )
        {
            altProfile = CreateLinearProfileFromICC( icc, size );
            free( icc );
        }
        if( !altProfile ) mclog( LogLevel::Warning, "JPEG: Gain map selects the alternate colour space without a readable ICC, applying in the baseline colour space" );
    }

    jpeg_destroy_decompress( &cinfo );
    return altProfile != nullptr;
}

std::unique_ptr<Bitmap> JpgLoader::Load()
{
    if( !m_cinfo && !Open() ) return nullptr;
    if( m_cinfo->progressive_mode ) return DecodeSdrFull();

    if( !m_cmyk && m_td && m_td->NumWorkers() >= 2 && m_cinfo->restart_interval != 0 &&
        HasJpegColorspaceExtensions() )
    {
#ifdef JCS_EXTENSIONS
        m_cinfo->out_color_space = JCS_EXT_RGBX;
#endif
        auto bands = JpgBandDecoder::Create( m_cinfo, MappedData(), m_buf->size(), m_td, 0, false, true );
        if( bands )
        {
            auto bmp = std::make_unique<Bitmap>( m_cinfo->image_width, m_cinfo->image_height, m_orientation );
            if( !bands->DecodeAll( bmp->Data() ) )
            {
                mclog( LogLevel::Error, "JPEG: parallel decode failed" );
                return nullptr;
            }
            bands.reset();
            ApplySdrTransform( bmp.get() );
            return bmp;
        }
    }

    // Without ICC/cmyk conversion or restart markers there is no transform
    // pipeline and no parallel band decoder, so decoding into the output
    // bitmap directly avoids a full-frame staging copy.
    if( !m_iccData && !m_cmyk && m_cinfo->restart_interval == 0 ) return DecodeSdrFull();

    BitmapAccumSink sink;
    if( !LoadChunks( sink ) ) return nullptr;
    return sink.TakeBitmap();
}

bool JpgLoader::LoadChunksHdr( RowSink& sink, Colorspace colorspace )
{
    if( !m_cinfo && !Open() ) return false;
    if( !IsHdr() ) return false;

    const uint32_t width = m_cinfo->image_width;
    const uint32_t height = m_cinfo->image_height;

    if( !sink.Begin( width, height, colorspace, m_orientation, true ) )
    {
        sink.Abort();
        return false;
    }
    try
    {
        if( !LoadHdrCore( colorspace, nullptr, &sink ) )
        {
            sink.Abort();
            return false;
        }
        sink.Finish();
    }
    catch( const std::bad_alloc& )
    {
        mclog( LogLevel::Error, "JPEG: out of memory during HDR chunk streaming" );
        sink.Abort();
        return false;
    }
    return true;
}

bool JpgLoader::LoadChunks( RowSink& sink )
{
    if( !m_cinfo && !Open() ) return false;

    if( m_cinfo->progressive_mode )
    {
        if( !sink.Begin( m_cinfo->image_width, m_cinfo->image_height, Colorspace::BT709, m_orientation, false ) )
        {
            sink.Abort();
            return false;
        }
        std::unique_ptr<Bitmap> bmp;
        try
        {
            bmp = DecodeSdrFull();
        }
        catch( const std::bad_alloc& )
        {
            mclog( LogLevel::Error, "JPEG: out of memory staging progressive decode" );
            sink.Abort();
            return false;
        }
        try
        {
            if( !bmp )
            {
                sink.Abort();
                return false;
            }
            sink.Push( bmp->Data(), bmp->Height() );
            sink.Finish();
        }
        catch( const std::bad_alloc& )
        {
            mclog( LogLevel::Error, "JPEG: out of memory uploading progressive decode" );
            sink.Abort();
            return false;
        }
        return true;
    }

    static const bool extensions = HasJpegColorspaceExtensions();

    cmsHTRANSFORM volatile transform = nullptr;
    FastIccTransform* volatile fast = nullptr;
    cmsHPROFILE volatile profileIn = nullptr;
    cmsHPROFILE volatile profileOut = nullptr;
    const uint32_t iw = m_cinfo->image_width, ih = m_cinfo->image_height;
    const uint32_t chunkRows = std::max<uint32_t>( 1, std::min<uint32_t>( ih, (uint32_t)( 1024 * 1024 / std::max( (size_t)iw * 4, (size_t)1 ) ) ) );
    std::unique_ptr<uint8_t[]> chunkBufs[2];
    std::vector<JSAMPROW> rowPtrs;
    std::unique_ptr<uint8_t[]> rowBuf;
    std::unique_ptr<JpgBandDecoder> bands;
    try
    {
        chunkBufs[0].reset( new uint8_t[(size_t)iw * 4 * chunkRows] );
        chunkBufs[1].reset( new uint8_t[(size_t)iw * 4 * chunkRows] );
        rowPtrs.resize( chunkRows );
        if( !( m_cmyk || extensions ) ) rowBuf.reset( new uint8_t[(size_t)iw * 4 + 1] );
    }
    catch( const std::bad_alloc& )
    {
        mclog( LogLevel::Error, "JPEG: out of memory staging chunk decode" );
        return false;
    }

    try
    {
        JpgErrorMgr jerr;
        m_cinfo->err = jpeg_std_error( &jerr.pub );
        jerr.pub.error_exit = []( j_common_ptr cinfo ) { longjmp( ((JpgErrorMgr*)cinfo->err)->setjmp_buffer, 1 ); };
        if( setjmp( jerr.setjmp_buffer ) )
        {
            m_cinfo->err->output_message( (j_common_ptr)m_cinfo );
            jpeg_abort( (j_common_ptr)m_cinfo );
            bands.reset();
            if( fast )
            {
                if( m_td ) m_td->Sync();
                FastIccTransform* f = fast;
                delete f;
            }
            if( transform ) cmsDeleteTransform( transform );
            if( profileIn ) cmsCloseProfile( profileIn );
            if( profileOut ) cmsCloseProfile( profileOut );
            sink.Abort();
            return false;
        }

#ifdef JCS_EXTENSIONS
        if( extensions && !m_cmyk ) m_cinfo->out_color_space = JCS_EXT_RGBX;
#endif
        jpeg_start_decompress( m_cinfo );

        CheckPanic( m_cinfo->output_width == iw && m_cinfo->output_height == ih, "JPEG output dimensions changed" );
        const uint32_t width = iw, height = ih;
        bands = JpgBandDecoder::Create( m_cinfo, MappedData(), m_buf->size(), m_td, 0 );
        {
            if( !sink.Begin( width, height, Colorspace::BT709, m_orientation, false ) )
            {
                jpeg_abort( (j_common_ptr)m_cinfo );
                sink.Abort();
                return false;
            }

            profileOut = cmsCreate_sRGBProfile();
            if( m_iccData )
            {
                mclog( LogLevel::Info, "ICC profile size: %u", m_iccSz );
                profileIn = cmsOpenProfileFromMem( m_iccData, m_iccSz );
            }
            else if( m_cmyk )
            {
                Unembed( CmykIcm );
                profileIn = cmsOpenProfileFromMem( CmykIcm->data(), CmykIcm->size() );
            }
            if( profileIn && profileOut && !m_cmyk )
            {
                auto f = std::make_unique<FastIccTransform>( profileIn, profileOut );
                if( f->PrepareU8() ) fast = f.release();
            }
            if( !fast && profileIn ) transform = cmsCreateTransform( profileIn, m_cmyk ? TYPE_CMYK_8_REV : TYPE_RGBA_8, profileOut, TYPE_RGBA_8, INTENT_PERCEPTUAL, m_cmyk ? 0 : cmsFLAGS_COPY_ALPHA );
            const bool identity = fast && fast->IsIdentityU8();

            const auto comps = m_cinfo->output_components;

            const bool pipeline = m_td && fast && !identity;
            int slot = 0;
            int pendingSlot = -1;
            uint32_t pendingRows = 0;

            auto flushPending = [&] {
                if( pendingSlot < 0 ) return;
                m_td->Sync();
                uint8_t* buf = chunkBufs[pendingSlot].get();
                if( m_cmyk )
                {
                    for( uint32_t i = 3; i < (size_t)width * pendingRows * 4; i += 4 ) buf[i] = 0xFF;
                }
                sink.Push( buf, pendingRows );
                pendingSlot = -1;
            };

            auto processChunk = [&]( uint32_t n, int curSlot ) {
                uint8_t* buf = chunkBufs[curSlot].get();
                if( pipeline )
                {
                    fast->QueueU8( m_td, buf, PixelCount( width, n ) );
                    pendingSlot = curSlot;
                    pendingRows = n;
                }
                else
                {
                    if( fast && !identity ) fast->RunU8( nullptr, buf, PixelCount( width, n ) );
                    else if( transform ) CmsTransform( m_td, transform, buf, buf, PixelCount( width, n ) );
                    if( m_cmyk )
                    {
                        for( uint32_t i = 3; i < (size_t)width * n * 4; i += 4 ) buf[i] = 0xFF;
                    }
                    sink.Push( buf, n );
                }
            };

            uint32_t row = 0;
            if( bands )
            {
                struct PendingSlice
                {
                    uint8_t* data;
                    uint32_t rows;
                };
                std::vector<PendingSlice> pending;
                if( pipeline ) pending.reserve( std::max<uint32_t>( bands->Slots(), 1 ) );
                auto flushSlices = [&] {
                    if( pending.empty() ) return;
                    if( pipeline ) m_td->Sync();
                    for( const auto& s : pending ) sink.Push( s.data, s.rows );
                    pending.clear();
                };
                while( row < height )
                {
                    if( bands->NeedsWave() ) flushSlices();
                    uint8_t* buf = nullptr;
                    uint32_t n = 0;
                    if( !bands->ReadRowsView( buf, n, std::min( chunkRows, height - row ) ) ) break;
                    if( pipeline )
                    {
                        fast->QueueU8( m_td, buf, PixelCount( width, n ) );
                        pending.push_back( { buf, n } );
                    }
                    else
                    {
                        if( fast && !identity ) fast->RunU8( nullptr, buf, PixelCount( width, n ) );
                        else if( transform ) CmsTransform( m_td, transform, buf, buf, PixelCount( width, n ) );
                        sink.Push( buf, n );
                    }
                    row += n;
                }
                flushSlices();
            }
            else
            {
                while( row < height )
                {
                    const uint32_t want = std::min( chunkRows, height - row );
                    uint8_t* buf = chunkBufs[slot].get();
                    uint32_t n = 0;
                    if( m_cmyk || extensions )
                    {
                        for( uint32_t i = 0; i < want; i++ ) rowPtrs[i] = buf + (size_t)i * width * 4;
                        while( n < want )
                        {
                            const JDIMENSION got = jpeg_read_scanlines( m_cinfo, rowPtrs.data() + n, want - n );
                            if( got == 0 ) break;
                            n += (uint32_t)got;
                        }
                    }
                    else
                    {
                        uint8_t* ptr = buf;
                        while( n < want )
                        {
                            auto single = rowBuf.get();
                            JSAMPROW rp = single;
                            if( jpeg_read_scanlines( m_cinfo, &rp, 1 ) != 1 ) break;
                            if( comps == 1 )
                            {
                                for( uint32_t x = 0; x < width; x++ )
                                {
                                    const uint32_t col = uint32_t( single[x] ) * 0x010101u | 0xFF000000u;
                                    memcpy( ptr, &col, 4 );
                                    ptr += 4;
                                }
                            }
                            else
                            {
                                for( uint32_t x = 0; x < width; x++ )
                                {
                                    uint32_t col;
                                    memcpy( &col, single + x * 3, 4 );
                                    col |= 0xFF000000;
                                    memcpy( ptr, &col, 4 );
                                    ptr += 4;
                                }
                            }
                            n++;
                        }
                    }
                    if( n == 0 ) break;
                    row += n;
                    flushPending();
                    processChunk( n, slot );
                    slot ^= 1;
                }
                flushPending();
            }

            bool decoded = true;
            if( bands )
            {
                decoded = bands->Finish();
                jpeg_abort( (j_common_ptr)m_cinfo );
            }
            else
            {
                jpeg_finish_decompress( m_cinfo );
                decoded = m_cinfo->output_scanline >= m_cinfo->output_height;
            }

            if( fast )
            {
                FastIccTransform* f = fast;
                fast = nullptr;
                delete f;
            }
            if( transform )
            {
                cmsDeleteTransform( transform );
                transform = nullptr;
            }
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

            if( !decoded )
            {
                sink.Abort();
                return false;
            }
            sink.Finish();
            return true;
        }
    }
    catch( const std::bad_alloc& )
    {
        mclog( LogLevel::Error, "JPEG: out of memory during chunk streaming" );
        if( m_td ) m_td->Sync();
        jpeg_abort( (j_common_ptr)m_cinfo );
        if( fast )
        {
            FastIccTransform* f = fast;
            delete f;
        }
        if( transform ) cmsDeleteTransform( transform );
        if( profileIn ) cmsCloseProfile( profileIn );
        if( profileOut ) cmsCloseProfile( profileOut );
        sink.Abort();
        return false;
    }
}

bool JpgLoader::ReadGainMapMeta( jpeg_decompress_struct* gcinfo, Channel* ch )
{
    bool loaded = false;
    if( m_isIso )
    {
        auto marker = gcinfo->marker_list;
        while( marker )
        {
            if( marker->marker == JPEG_APP0 + 2 && marker->data_length > 28 &&
                memcmp( marker->data, "urn:iso:std:iso:ts:21496:-1\0", 28 ) == 0 )
            {
                // C.2.2 block: 4 B version (minimum, writer), flags, headroom ratios, then 40 B
                // per channel. Trailing padding is allowed. Flag bit 3 marks an older serialization
                // where every fraction shares one leading denominator and only numerators are
                // stored, so both variants decode. Any other reserved bit set (0x37) or a nonzero
                // minimum_version means the block cannot be interpreted and the gain map is
                // ignored (C.2.3).
                BeReader rd{ marker->data + 28, (size_t)marker->data_length - 28 };
                uint32_t version = 0;
                uint8_t flags = 0;
                bool parsed = rd.ReadU32( version ) && !( version >> 16 ) && rd.ReadU8( flags ) && !( flags & 0x37 );
                const size_t channels = ( flags & 0x80 ) ? 3 : 1;
                uint32_t tmp = 0;
                if( parsed )
                {
                    if( flags & 0x08 )
                    {
                        uint32_t den = 0;
                        parsed = rd.ReadU32( den ) && den != 0 && rd.ReadU32( tmp ) && rd.ReadU32( tmp );  // shared denominator, base/alternate headroom numerators
                        for( size_t c = 0; c < channels && parsed; c++ )
                        {
                            int32_t minN, maxN, sdrN, hdrN;
                            uint32_t gamN;
                            parsed = rd.ReadI32( minN ) && rd.ReadI32( maxN ) && rd.ReadU32( gamN ) &&
                                rd.ReadI32( sdrN ) && rd.ReadI32( hdrN );
                            ch[c] = {
                                .gamma = float( gamN ) / float( den ),
                                .gainMapMin = float( minN ) / float( den ),
                                .gainMapMax = float( maxN ) / float( den ),
                                .offsetSdr = float( sdrN ) / float( den ),
                                .offsetHdr = float( hdrN ) / float( den )
                            };
                            if( !ValidChannel( ch[c] ) ) parsed = false;
                        }
                    }
                    else
                    {
                        parsed = rd.ReadU32( tmp ) && rd.ReadU32( tmp ) && rd.ReadU32( tmp ) && rd.ReadU32( tmp );  // base/alternate headroom ratios
                        for( size_t c = 0; c < channels && parsed; c++ )
                        {
                            parsed = ReadIsoChannel( rd, ch[c] );
                        }
                    }
                }
                if( parsed )
                {
                    if( channels == 1 ) ch[1] = ch[2] = ch[0];
                    loaded = true;
                }
                break;
            }
            marker = marker->next;
        }
    }
    else
    {
        auto doc = LoadXmp( gcinfo );
        if( !doc )
        {
            mclog( LogLevel::Warning, "JPEG: No XMP metadata found for gain map" );
            return false;
        }

        auto root = doc->child( "x:xmpmeta" ).child( "rdf:RDF" ).child( "rdf:Description" );
        if( !root )
        {
            mclog( LogLevel::Warning, "JPEG: No gain map metadata found in XMP" );
            return false;
        }

        const auto attrGamma = root.attribute( "hdrgm:Gamma" );
        const auto attrGainMapMin = root.attribute( "hdrgm:GainMapMin" );
        const auto attrGainMapMax = root.attribute( "hdrgm:GainMapMax" );
        const auto attrOffsetSdr = root.attribute( "hdrgm:OffsetSDR" );
        const auto attrOffsetHdr = root.attribute( "hdrgm:OffsetHDR" );

        ch[0] = {
            .gamma = attrGamma ? attrGamma.as_float() : 1.0f,
            .gainMapMin = attrGainMapMin ? attrGainMapMin.as_float() : 0.0f,
            .gainMapMax = attrGainMapMax ? attrGainMapMax.as_float() : 1.0f,  // required value
            .offsetSdr = attrOffsetSdr ? attrOffsetSdr.as_float() : (1.f/64),
            .offsetHdr = attrOffsetHdr ? attrOffsetHdr.as_float() : (1.f/64)
        };
        ch[2] = ch[1] = ch[0];
        loaded = ValidChannel( ch[0] );
    }

    if( !loaded ) mclog( LogLevel::Warning, "JPEG: No gain map metadata found" );
    return loaded;
}

bool JpgLoader::ProbeGainMap( uint32_t& gmW, uint32_t& gmH )
{
    const uint8_t* mapped = MappedData();

    jpeg_decompress_struct gcinfo;
    JpgErrorMgr jerr;
    gcinfo.err = jpeg_std_error( &jerr.pub );
    jerr.pub.error_exit = []( j_common_ptr cinfo ) { longjmp( ((JpgErrorMgr*)cinfo->err)->setjmp_buffer, 1 ); };
    if( setjmp( jerr.setjmp_buffer ) )
    {
        jpeg_destroy_decompress( &gcinfo );
        return false;
    }

    jpeg_create_decompress( &gcinfo );
    jpeg_mem_src( &gcinfo, mapped + (size_t)m_gainMapOffset, (unsigned long)( m_buf->size() - (size_t)m_gainMapOffset ) );
    jpeg_save_markers( &gcinfo, JPEG_APP0 + 1, 0xFFFF );
    jpeg_save_markers( &gcinfo, JPEG_APP0 + 2, 0xFFFF );
    jpeg_read_header( &gcinfo, TRUE );

    Channel ch[3] = {};
    if( !ReadGainMapMeta( &gcinfo, ch ) )
    {
        jpeg_destroy_decompress( &gcinfo );
        return false;
    }
    jpeg_start_decompress( &gcinfo );
    if( gcinfo.output_components != 1 && gcinfo.output_components != 3 )
    {
        jpeg_destroy_decompress( &gcinfo );
        return false;
    }
    gmW = gcinfo.output_width;
    gmH = gcinfo.output_height;
    jpeg_destroy_decompress( &gcinfo );
    return true;
}

bool JpgLoader::PrepareGainMap( uint32_t bw, uint32_t bh, Channel* ch, bool& gray, bool allowAsync,
                                bool deferResize, HalfPlane& planeOut, std::unique_ptr<GainMapStream>& stream,
                                uint32_t& srcW, uint32_t& srcH )
{
    gray = false;
    srcW = 0;
    srcH = 0;
    const uint8_t* mapped = MappedData();

    auto gcinfo = std::make_unique<jpeg_decompress_struct>();
    JpgErrorMgr jerr;
    gcinfo->err = jpeg_std_error( &jerr.pub );
    jerr.pub.error_exit = []( j_common_ptr cinfo ) { longjmp( ((JpgErrorMgr*)cinfo->err)->setjmp_buffer, 1 ); };

    half_float::half* volatile rawPlane = nullptr;
    uint8_t* volatile rawRow = nullptr;
    if( setjmp( jerr.setjmp_buffer ) )
    {
        jpeg_destroy_decompress( gcinfo.get() );
        half_float::half* plane = rawPlane;
        free( plane );
        uint8_t* row = rawRow;
        delete[] row;
        return false;
    }

    jpeg_create_decompress( gcinfo.get() );
    jpeg_mem_src( gcinfo.get(), mapped + (size_t)m_gainMapOffset, (unsigned long)( m_buf->size() - (size_t)m_gainMapOffset ) );
    jpeg_save_markers( gcinfo.get(), JPEG_APP0 + 1, 0xFFFF );
    jpeg_save_markers( gcinfo.get(), JPEG_APP0 + 2, 0xFFFF );
    jpeg_read_header( gcinfo.get(), TRUE );

    if( !ReadGainMapMeta( gcinfo.get(), ch ) )
    {
        jpeg_destroy_decompress( gcinfo.get() );
        return false;
    }

    jpeg_start_decompress( gcinfo.get() );
    const auto gmChannels = gcinfo->output_components;
    const auto gmW = gcinfo->output_width;
    const auto gmH = gcinfo->output_height;
    if( gmChannels != 1 && gmChannels != 3 )
    {
        mclog( LogLevel::Warning, "JPEG: Unsupported gain map format, %d components", gmChannels );
        jpeg_destroy_decompress( gcinfo.get() );
        return false;
    }
    gray = gmChannels == 1;
    srcW = gmW;
    srcH = gmH;

    try
    {
        if( allowAsync && gmW == bw && gmH == bh )
        {
            const uint32_t chunkRows = std::max<uint32_t>( 1, std::min<uint32_t>( gmH, 256 * 1024u / std::max<uint32_t>( gmW, 1 ) ) );
            const size_t chunkCount = ( gmH + chunkRows - 1 ) / chunkRows;
            const size_t slots = std::min<size_t>( 3, chunkCount );
            auto state = std::make_unique<GainMapStream>( gmW, gmH, chunkRows, gray, slots );
            auto* statePtr = state.get();
            const uint32_t srcRowBytes = gmW * ( gray ? 1u : 3u );
            const uint32_t dstStride = gmW * ( gray ? 1u : 4u );

            std::unique_ptr<JpgBandDecoder> gmBands;
            if( m_td )
            {
                gmBands = JpgBandDecoder::Create( gcinfo.get(), mapped + (size_t)m_gainMapOffset,
                                                  m_buf->size() - (size_t)m_gainMapOffset, m_td, 1, true );
            }
            if( gmBands )
            {
                jpeg_destroy_decompress( gcinfo.get() );
                gcinfo.reset();
                try
                {
                    state->thread = std::thread( [bands = std::move( gmBands ), width = gmW, height = gmH,
                                                   chunkRows, gray, srcRowBytes, dstStride, ch, statePtr]() mutable {
                        try
                        {
                            half_float::half luts[3][256];
                            BuildGainMapLut( ch[0], luts[0] );
                            if( !gray )
                            {
                                BuildGainMapLut( ch[1], luts[1] );
                                BuildGainMapLut( ch[2], luts[2] );
                            }
                            uint32_t y = 0;
                            uint32_t chunkIndex = 0;
                            bool ok = true;
                            while( y < height )
                            {
                                auto* slot = statePtr->ProduceSlot( chunkIndex );
                                if( !slot )
                                {
                                    ok = false;
                                    break;
                                }
                                uint32_t filled = 0;
                                while( filled < chunkRows && y < height )
                                {
                                    uint8_t* src = nullptr;
                                    uint32_t n = 0;
                                    if( !bands->ReadRowsView( src, n, std::min( chunkRows - filled, height - y ) ) )
                                    {
                                        ok = false;
                                        break;
                                    }
                                    for( uint32_t r = 0; r < n; r++ )
                                    {
                                        const uint8_t* rowSrc = src + (size_t)r * srcRowBytes;
                                        half_float::half* dst = slot->data.get() + (size_t)( filled + r ) * dstStride;
                                        if( gray ) ConvertGainMapGrayRow( rowSrc, dst, width, luts[0] );
                                        else ConvertGainMapRgbRow( rowSrc, dst, width, luts );
                                    }
                                    filled += n;
                                    y += n;
                                }
                                if( !ok || filled == 0 )
                                {
                                    ok = false;
                                    break;
                                }
                                statePtr->PublishSlot( *slot, y - filled, filled );
                                chunkIndex++;
                            }
                            if( ok && !bands->Finish() ) ok = false;
                            if( !ok ) statePtr->Fail();
                        }
                        catch( const std::bad_alloc& )
                        {
                            statePtr->Fail();
                        }
                    } );
                }
                catch( ... )
                {
                    gmBands.reset();
                    throw;
                }
                stream = std::move( state );
                return true;
            }

            auto rowHolder = std::make_unique<uint8_t[]>( gray ? (size_t)gmW : (size_t)gmW * 3 );
            auto* cinfoRaw = gcinfo.release();
            auto* rowRawPtr = rowHolder.release();
            try
            {
                state->thread = std::thread( [cinfoRaw, rowRawPtr, width = gmW, height = gmH, chunkRows, gray,
                                               srcRowBytes, dstStride, ch, statePtr] {
                    JpgErrorMgr tjerr;
                    cinfoRaw->err = jpeg_std_error( &tjerr.pub );
                    tjerr.pub.error_exit = []( j_common_ptr c ) { longjmp( ((JpgErrorMgr*)c->err)->setjmp_buffer, 1 ); };
                    if( setjmp( tjerr.setjmp_buffer ) )
                    {
                        jpeg_destroy_decompress( cinfoRaw );
                        delete cinfoRaw;
                        delete[] rowRawPtr;
                        statePtr->Fail();
                        return;
                    }
                    try
                    {
                        half_float::half luts[3][256];
                        BuildGainMapLut( ch[0], luts[0] );
                        if( !gray )
                        {
                            BuildGainMapLut( ch[1], luts[1] );
                            BuildGainMapLut( ch[2], luts[2] );
                        }
                        uint32_t y = 0;
                        uint32_t chunkIndex = 0;
                        bool ok = true;
                        while( y < height )
                        {
                            auto* slot = statePtr->ProduceSlot( chunkIndex );
                            if( !slot )
                            {
                                ok = false;
                                break;
                            }
                            uint32_t filled = 0;
                            while( filled < chunkRows && y < height )
                            {
                                JSAMPROW rp = rowRawPtr;
                                if( jpeg_read_scanlines( cinfoRaw, &rp, 1 ) != 1 )
                                {
                                    ok = false;
                                    break;
                                }
                                half_float::half* dst = slot->data.get() + (size_t)filled * dstStride;
                                if( gray ) ConvertGainMapGrayRow( rowRawPtr, dst, width, luts[0] );
                                else ConvertGainMapRgbRow( rowRawPtr, dst, width, luts );
                                filled++;
                                y++;
                            }
                            if( !ok || filled == 0 )
                            {
                                ok = false;
                                break;
                            }
                            statePtr->PublishSlot( *slot, y - filled, filled );
                            chunkIndex++;
                        }
                        if( ok ) jpeg_finish_decompress( cinfoRaw );
                        if( !ok ) statePtr->Fail();
                    }
                    catch( const std::bad_alloc& )
                    {
                        statePtr->Fail();
                    }
                    jpeg_destroy_decompress( cinfoRaw );
                    delete cinfoRaw;
                    delete[] rowRawPtr;
                } );
            }
            catch( ... )
            {
                jpeg_destroy_decompress( cinfoRaw );
                delete cinfoRaw;
                delete[] rowRawPtr;
                throw;
            }
            stream = std::move( state );
            return true;
        }

        rawPlane = PixelAllocUninitialized<half_float::half>( gmW, gmH, gray ? 1 : 4 );
        rawRow = new uint8_t[gray ? (size_t)gmW : (size_t)gmW * 3];
        half_float::half luts[3][256];
        BuildGainMapLut( ch[0], luts[0] );
        if( !gray )
        {
            BuildGainMapLut( ch[1], luts[1] );
            BuildGainMapLut( ch[2], luts[2] );
        }
        for( uint32_t y = 0; y < gmH; y++ )
        {
            JSAMPROW rp = rawRow;
            jpeg_read_scanlines( gcinfo.get(), &rp, 1 );
            if( gray ) ConvertGainMapGrayRow( rawRow, rawPlane + (size_t)y * gmW, gmW, luts[0] );
            else ConvertGainMapRgbRow( rawRow, rawPlane + (size_t)y * gmW * 4, gmW, luts );
        }
    }
    catch( const std::bad_alloc& )
    {
        if( gcinfo ) jpeg_destroy_decompress( gcinfo.get() );
        half_float::half* plane = rawPlane;
        free( plane );
        rawPlane = nullptr;
        uint8_t* row = rawRow;
        delete[] row;
        rawRow = nullptr;
        throw;
    }

    jpeg_finish_decompress( gcinfo.get() );
    jpeg_destroy_decompress( gcinfo.get() );
    {
        uint8_t* row = rawRow;
        delete[] row;
        rawRow = nullptr;
    }
    planeOut.reset( rawPlane );
    rawPlane = nullptr;

    if( !deferResize && ( gmW != bw || gmH != bh ) )
    {
        if( gray ) planeOut = ResizePlane( m_td, planeOut.get(), gmW, gmH, bw, bh );
        else planeOut = ResizeGainMapRgba( m_td, planeOut.get(), gmW, gmH, bw, bh );
    }
    return true;
}

std::unique_ptr<BitmapHdr> JpgLoader::LoadHdr( Colorspace colorspace )
{
    if( !IsHdr() ) return nullptr;

    const uint32_t width = m_cinfo->image_width;
    const uint32_t height = m_cinfo->image_height;

    auto bmp = std::make_unique<BitmapHdr>( width, height, colorspace, m_orientation );
    if( !LoadHdrCore( colorspace, bmp.get(), nullptr ) ) return nullptr;
    return bmp;
}

bool JpgLoader::LoadHdrCore( Colorspace colorspace, BitmapHdr* outBitmap, RowSink* sink )
{
    const uint32_t width = m_cinfo->image_width;
    const uint32_t height = m_cinfo->image_height;
    if( !width || !height ) return false;

    const uint8_t* mapped = MappedData();

    cmsHPROFILE rawAlt = nullptr;
    if( m_isIso && m_gainMapOffset >= 0 && ProbeAlternateSpace( mapped, m_buf->size(), m_gainMapOffset, rawAlt ) )
    {
        mclog( LogLevel::Info, "JPEG: Applying gain map in the alternate colour space" );
    }
    CmsProfileHandle altProfile( rawAlt );

    CmsToneCurveHandle linear( cmsBuildGamma( nullptr, 1 ) );
    cmsToneCurve* linear3[3] = { linear.get(), linear.get(), linear.get() };
    CmsProfileHandle profileOut( cmsCreateRGBProfile( &white709, colorspace == Colorspace::BT2020 ? &primaries2020 : &primaries709, linear3 ) );
    CmsProfileHandle profileIn;
    if( m_iccData )
    {
        mclog( LogLevel::Info, "ICC profile size: %u", m_iccSz );
        profileIn.reset( cmsOpenProfileFromMem( m_iccData, m_iccSz ) );
    }
    else if( m_cmyk )
    {
        Unembed( CmykIcm );
        profileIn.reset( cmsOpenProfileFromMem( CmykIcm->data(), CmykIcm->size() ) );
    }
    else
    {
        profileIn.reset( cmsCreate_sRGBProfile() );
    }

    cmsHPROFILE spaceProfile = altProfile ? altProfile.get() : profileOut.get();

    std::unique_ptr<IccTransform> icc;
    std::unique_ptr<IccTransform> altIcc;
    CmsProfileHandle profileSrgb;
    CmsTransformHandle cmykTransform;
    CmsTransformHandle cmykToSrgb;
    CmsTransformHandle srgbToHdr;
    if( !m_cmyk )
    {
        icc = std::make_unique<IccTransform>( profileIn.get(), spaceProfile );
    }
    else
    {
        cmykTransform.reset( cmsCreateTransform( profileIn.get(), TYPE_CMYK_8_REV, spaceProfile, TYPE_RGBA_FLT, INTENT_PERCEPTUAL, 0 ) );
        if( !cmykTransform )
        {
            profileSrgb.reset( cmsCreate_sRGBProfile() );
            cmykToSrgb.reset( cmsCreateTransform( profileIn.get(), TYPE_CMYK_8_REV, profileSrgb.get(), TYPE_RGBA_8, INTENT_PERCEPTUAL, 0 ) );
            if( !cmykToSrgb )
            {
                mclog( LogLevel::Error, "JPEG: Failed to create transform to sRGB" );
                return false;
            }
            srgbToHdr.reset( cmsCreateTransform( profileSrgb.get(), TYPE_RGBA_8, spaceProfile, TYPE_RGBA_FLT, INTENT_PERCEPTUAL, 0 ) );
            CheckPanic( srgbToHdr.get(), "Failed to create sRGB to HDR transform" );
        }
    }
    if( altProfile ) altIcc = std::make_unique<IccTransform>( altProfile.get(), profileOut.get() );

    static const bool extensions = HasJpegColorspaceExtensions();
    constexpr size_t targetPixels = size_t( 2 ) * 1024 * 1024;
    const uint32_t chunkRows = std::max<uint32_t>( 1, std::min<uint32_t>( height, (uint32_t)( targetPixels / std::max<size_t>( width, 1 ) ) ) );
    const bool direct = m_cmyk || extensions;

    Channel ch[3] = {};
    bool gainGray = false;
    HalfPlane gainPlane( nullptr, free );
    std::unique_ptr<GainMapStream> gainStream;

    uint32_t probeW = 0, probeH = 0;
    const bool mismatchOverlap = m_gainMapOffset >= 0 && !m_cmyk && !altProfile &&
        ProbeGainMap( probeW, probeH ) && ( probeW != width || probeH != height );

    if( mismatchOverlap )
    {
        std::unique_ptr<BaseDecodeRing> ring;
        std::unique_ptr<uint16_t[]> halfChunk;
        HalfPlane gainChunk( nullptr, free );
        try
        {
            ring = std::make_unique<BaseDecodeRing>( m_cinfo, width, height, chunkRows, direct, extensions && !m_cmyk );
            if( sink ) halfChunk.reset( new uint16_t[(size_t)width * chunkRows * 4] );
            ring->Start();
        }
        catch( const std::bad_alloc& )
        {
            mclog( LogLevel::Error, "JPEG: out of memory staging HDR chunk decode" );
            return false;
        }
        uint32_t gainSrcW = 0, gainSrcH = 0;
        if( !PrepareGainMap( width, height, ch, gainGray, false, true, gainPlane, gainStream, gainSrcW, gainSrcH ) || !gainPlane )
        {
            mclog( LogLevel::Error, "JPEG: Failed to decode gain map" );
            return false;
        }
        // Large resized gain planes are resampled per decoded chunk so the
        // full-resolution intermediate never has to be materialized.
        const bool streamResize = size_t( width ) * height * ( gainGray ? 1 : 4 ) * sizeof( half_float::half ) > 32 * 1024 * 1024;
        try
        {
            if( streamResize )
            {
                gainChunk.reset( PixelAllocUninitialized<half_float::half>( width, chunkRows, gainGray ? 1 : 4 ) );
            }
            else if( gainGray )
            {
                gainPlane = ResizePlane( m_td, gainPlane.get(), gainSrcW, gainSrcH, width, height );
            }
            else
            {
                gainPlane = ResizeGainMapRgba( m_td, gainPlane.get(), gainSrcW, gainSrcH, width, height );
            }
        }
        catch( const std::bad_alloc& )
        {
            mclog( LogLevel::Error, "JPEG: out of memory staging resized gain map" );
            return false;
        }

        constexpr size_t slicePixels = 8 * 1024;
        std::atomic<bool> chunkFailed{ false };
        auto queueFusedGain = [&]( uint8_t* src, half_float::half* dst, const half_float::half* gm, size_t px,
                                   bool resetFailure = true ) {
            if( resetFailure ) chunkFailed.store( false, std::memory_order_relaxed );
            for( size_t off = 0; off < px; )
            {
                const size_t s = std::min( px - off, slicePixels );
                uint8_t* sp = src + off * 4;
                half_float::half* dp = dst + off * 4;
                const half_float::half* gp = gm + ( gainGray ? off : off * 4 );
                auto task = [iccPtr = icc.get(), sp, dp, gp, s, &ch, gray = gainGray, &chunkFailed] {
                    alignas( 64 ) float scratch[slicePixels * 4 + 1];
                    float* fp = scratch + 1;
                    if( !iccPtr->Run( nullptr, sp, fp, s ) )
                    {
                        chunkFailed.store( true, std::memory_order_relaxed );
                        return;
                    }
                    if( gray ) ApplyGainMapGrayChunk( dp, fp, gp, s, ch );
                    else ApplyGainMapChunk( dp, fp, gp, s, ch );
                };
                if( m_td ) m_td->Queue( std::move( task ) );
                else
                {
                    task();
                    if( chunkFailed.load( std::memory_order_relaxed ) ) return;
                }
                off += s;
            }
        };

        for( ;; )
        {
            uint8_t* buf = nullptr;
            uint32_t row = 0, n = 0;
            if( !ring->WaitChunk( buf, row, n ) ) break;
            const half_float::half* gm;
            if( streamResize )
            {
                if( !ResizeGainMapChunk( m_td, gainPlane.get(), gainSrcW, gainSrcH, width, height, row, n, gainGray, gainChunk.get() ) )
                {
                    mclog( LogLevel::Error, "JPEG: Failed to resize gain map" );
                    return false;
                }
                gm = gainChunk.get();
            }
            else
            {
                gm = gainPlane.get() + ( gainGray ? (size_t)row * width : (size_t)row * width * 4 );
            }
            const size_t px = size_t( width ) * n;
            half_float::half* halfDst = sink ? reinterpret_cast<half_float::half*>( halfChunk.get() ) : outBitmap->Data() + (size_t)row * width * 4;
            queueFusedGain( buf, halfDst, gm, px );
            bool failed = chunkFailed.load( std::memory_order_relaxed );
            if( m_td )
            {
                m_td->Sync();
                failed = chunkFailed.load( std::memory_order_relaxed );
            }
            if( failed )
            {
                mclog( LogLevel::Error, "JPEG: Failed to create color transform" );
                return false;
            }
            if( sink ) sink->Push( halfChunk.get(), n );
            ring->ReleaseChunk();
        }
        ring->Join();
        if( ring->Failed() )
        {
            mclog( LogLevel::Error, "JPEG: Failed to decode JPEG" );
            return false;
        }
        return true;
    }

    if( m_gainMapOffset >= 0 )
    {
        const bool allowAsync = !m_cmyk && !altProfile;
        uint32_t gainSrcW = 0, gainSrcH = 0;
        (void)PrepareGainMap( width, height, ch, gainGray, allowAsync, false, gainPlane, gainStream, gainSrcW, gainSrcH );
    }

    const bool directHalf = !m_cmyk && !gainPlane && !gainStream && !altIcc && icc->SupportsDirectHalf();
    const bool fusedGain = !m_cmyk && ( gainPlane || gainStream ) && !altIcc;
    const bool pipeline = m_td && ( directHalf || fusedGain );

    std::unique_ptr<uint8_t[]> chunkBufs[2];
    std::vector<JSAMPROW> rowPtrs;
    std::unique_ptr<uint8_t[]> rowBuf;
    std::unique_ptr<float[]> floatChunk;
    std::unique_ptr<uint16_t[]> halfChunk;
    std::unique_ptr<JpgBandDecoder> bands;
    try
    {
        chunkBufs[0].reset( new uint8_t[(size_t)width * 4 * chunkRows] );
        if( pipeline ) chunkBufs[1].reset( new uint8_t[(size_t)width * 4 * chunkRows] );
        rowPtrs.resize( chunkRows );
        if( !directHalf && !fusedGain ) floatChunk.reset( PixelAlloc<float>( width, chunkRows, 4 ) );
        if( !direct ) rowBuf.reset( new uint8_t[(size_t)width * 4 + 1] );
        if( sink ) halfChunk.reset( new uint16_t[(size_t)width * chunkRows * 4] );
    }
    catch( const std::bad_alloc& )
    {
        mclog( LogLevel::Error, "JPEG: out of memory staging HDR chunk decode" );
        return false;
    }

    try
    {
        JpgErrorMgr jerr;
        m_cinfo->err = jpeg_std_error( &jerr.pub );
        jerr.pub.error_exit = []( j_common_ptr cinfo ) { longjmp( ((JpgErrorMgr*)cinfo->err)->setjmp_buffer, 1 ); };
        if( setjmp( jerr.setjmp_buffer ) )
        {
            bands.reset();
            if( m_td ) m_td->Sync();
            m_cinfo->err->output_message( (j_common_ptr)m_cinfo );
            jpeg_abort( (j_common_ptr)m_cinfo );
            return false;
        }

#ifdef JCS_EXTENSIONS
        if( extensions && !m_cmyk ) m_cinfo->out_color_space = JCS_EXT_RGBX;
#endif
        jpeg_start_decompress( m_cinfo );
        CheckPanic( m_cinfo->output_width == width && m_cinfo->output_height == height, "JPEG output dimensions changed" );
        bands = JpgBandDecoder::Create( m_cinfo, MappedData(), m_buf->size(), m_td, 0 );

        const auto comps = m_cinfo->output_components;
        bool altFailed = false;
        bool altWarned = false;
        uint32_t row = 0;

        constexpr size_t slicePixels = 8 * 1024;
        std::atomic<bool> chunkFailed{ false };
        int slot = 0;
        bool pending = false;
        uint32_t pendingRows = 0;

        bool gainChunkActive = false;
        uint32_t gainChunkRow = 0;
        uint32_t gainChunkRowsCur = 0;
        uint32_t gainChunkOffset = 0;
        uint32_t gainSinkRows = 0;
        half_float::half* gainChunkPtr = nullptr;

        auto failTransform = [&]() {
            mclog( LogLevel::Error, "JPEG: Failed to create color transform" );
            jpeg_abort( (j_common_ptr)m_cinfo );
            return false;
        };

        auto syncPending = [&]() {
            if( !pending ) return true;
            m_td->Sync();
            pending = false;
            if( chunkFailed.load( std::memory_order_relaxed ) ) return false;
            if( sink ) sink->Push( halfChunk.get(), pendingRows );
            return true;
        };

        auto queueDirectHalf = [&]( const uint8_t* src, half_float::half* dst, size_t px ) {
            for( size_t off = 0; off < px; )
            {
                const size_t s = std::min( px - off, slicePixels );
                const uint8_t* sp = src + off * 4;
                auto* dp = reinterpret_cast<uint16_t*>( dst + off * 4 );
                if( m_td ) m_td->Queue( [iccPtr = icc.get(), sp, dp, s] {
                    iccPtr->RunToHalf( nullptr, sp, dp, s );
                } );
                else icc->RunToHalf( nullptr, sp, dp, s );
                off += s;
            }
        };

        auto queueFusedGain = [&]( uint8_t* src, half_float::half* dst, const half_float::half* gm, size_t px,
                                   bool resetFailure = true ) {
            if( resetFailure ) chunkFailed.store( false, std::memory_order_relaxed );
            for( size_t off = 0; off < px; )
            {
                const size_t s = std::min( px - off, slicePixels );
                uint8_t* sp = src + off * 4;
                half_float::half* dp = dst + off * 4;
                const half_float::half* gp = gm + ( gainGray ? off : off * 4 );
                auto task = [iccPtr = icc.get(), sp, dp, gp, s, &ch, gray = gainGray, &chunkFailed] {
                    // Offset by one float so the transform uses cached stores instead of streaming stores.
                    alignas( 64 ) float scratch[slicePixels * 4 + 1];
                    float* fp = scratch + 1;
                    if( !iccPtr->Run( nullptr, sp, fp, s ) )
                    {
                        chunkFailed.store( true, std::memory_order_relaxed );
                        return;
                    }
                    if( gray ) ApplyGainMapGrayChunk( dp, fp, gp, s, ch );
                    else ApplyGainMapChunk( dp, fp, gp, s, ch );
                };
                if( m_td && pipeline ) m_td->Queue( std::move( task ) );
                else
                {
                    task();
                    if( chunkFailed.load( std::memory_order_relaxed ) ) return;
                }
                off += s;
            }
        };

        while( row < height )
        {
            uint32_t want = std::min( chunkRows, height - row );
            if( gainStream && !bands ) want = std::min<uint32_t>( want, 64 );
            uint8_t* buf = nullptr;
            uint32_t n = 0;
            if( bands )
            {
                if( !bands->ReadRowsView( buf, n, want ) ) break;
            }
            else
            {
                buf = chunkBufs[slot].get();
                n = ReadJpegRows( m_cinfo, buf, rowPtrs.data(), rowBuf.get(), width, want, direct, comps );
                if( n == 0 ) break;
            }
            if( pipeline && !syncPending() ) return failTransform();

            const size_t px = size_t( width ) * n;
            float* f = floatChunk.get();
            half_float::half* halfDst = sink ? reinterpret_cast<half_float::half*>( halfChunk.get() ) : outBitmap->Data() + (size_t)row * width * 4;
            if( directHalf )
            {
                queueDirectHalf( buf, halfDst, px );
                if( pipeline )
                {
                    pending = true;
                    pendingRows = n;
                    slot ^= 1;
                }
                else if( sink )
                {
                    sink->Push( halfChunk.get(), n );
                }
            }
            else if( fusedGain )
            {
                if( gainStream )
                {
                    uint32_t done = 0;
                    while( done < n )
                    {
                        const uint32_t absRow = row + done;
                        if( !gainChunkActive )
                        {
                            chunkFailed.store( false, std::memory_order_relaxed );
                            if( !gainStream->Acquire( absRow, gainChunkPtr, gainChunkRowsCur ) )
                            {
                                mclog( LogLevel::Error, "JPEG: Failed to decode gain map" );
                                if( m_td ) m_td->Sync();
                                jpeg_abort( (j_common_ptr)m_cinfo );
                                return false;
                            }
                            gainChunkRow = absRow;
                            gainChunkOffset = 0;
                            gainChunkActive = true;
                        }
                        const uint32_t seg = std::min<uint32_t>( n - done, gainChunkRowsCur - gainChunkOffset );
                        const half_float::half* gm = gainChunkPtr + (size_t)gainChunkOffset * width * ( gainGray ? 1 : 4 );
                        half_float::half* segDst = sink ?
                            reinterpret_cast<half_float::half*>( halfChunk.get() ) + (size_t)gainSinkRows * width * 4 :
                            outBitmap->Data() + (size_t)absRow * width * 4;
                        queueFusedGain( buf + (size_t)done * width * 4, segDst, gm, (size_t)width * seg, false );
                        if( !pipeline && chunkFailed.load( std::memory_order_relaxed ) ) return failTransform();
                        done += seg;
                        gainChunkOffset += seg;
                        if( sink ) gainSinkRows += seg;
                        if( gainChunkOffset == gainChunkRowsCur )
                        {
                            if( pipeline )
                            {
                                m_td->Sync();
                                if( chunkFailed.load( std::memory_order_relaxed ) ) return failTransform();
                            }
                            if( sink )
                            {
                                sink->Push( halfChunk.get(), gainSinkRows );
                                gainSinkRows = 0;
                            }
                            gainStream->Release( gainChunkRow );
                            gainChunkActive = false;
                            gainChunkPtr = nullptr;
                            gainChunkRowsCur = 0;
                            gainChunkOffset = 0;
                        }
                    }
                    if( !bands && pipeline )
                    {
                        m_td->Sync();
                        if( chunkFailed.load( std::memory_order_relaxed ) ) return failTransform();
                    }
                }
                else
                {
                    const half_float::half* gm = gainPlane.get() + ( gainGray ? (size_t)row * width : (size_t)row * width * 4 );
                    queueFusedGain( buf, halfDst, gm, px );
                    if( !pipeline && chunkFailed.load( std::memory_order_relaxed ) ) return failTransform();
                    if( pipeline )
                    {
                        pending = true;
                        pendingRows = n;
                        slot ^= 1;
                    }
                    else if( sink )
                    {
                        sink->Push( halfChunk.get(), n );
                    }
                }
            }
            else
            {
                bool halfDone = false;
                if( !m_cmyk )
                {
                    if( !gainPlane && !altIcc && icc->RunToHalf( m_td, buf, reinterpret_cast<uint16_t*>( halfDst ), px ) )
                    {
                        halfDone = true;
                    }
                    else if( !icc->Run( m_td, buf, f, px ) )
                    {
                        return failTransform();
                    }
                }
                else if( cmykTransform )
                {
                    CmsTransform( m_td, cmykTransform.get(), buf, f, px );
                }
                else
                {
                    CmsTransform( m_td, cmykToSrgb.get(), buf, buf, px );
                    CmsTransform( m_td, srgbToHdr.get(), buf, f, px );
                }

                if( !halfDone )
                {
                    if( gainPlane && !altIcc )
                    {
                        if( gainGray ) ApplyGainMapGray( halfDst, f, gainPlane.get() + (size_t)row * width, px, ch, m_td );
                        else ApplyGainMap( halfDst, f, gainPlane.get() + (size_t)row * width * 4, px, ch, m_td );
                    }
                    else
                    {
                        if( gainPlane )
                        {
                            if( gainGray ) ApplyGainMapGray( f, f, gainPlane.get() + (size_t)row * width, px, ch, m_td );
                            else ApplyGainMap( f, f, gainPlane.get() + (size_t)row * width * 4, px, ch, m_td );
                        }
                        if( m_cmyk && !gainPlane ) SetOpaqueAlpha( f, px );
                        if( altIcc && !altFailed )
                        {
                            if( !altIcc->RunFloat( m_td, f, f, px ) )
                            {
                                if( !altWarned )
                                {
                                    mclog( LogLevel::Warning, "JPEG: Failed to convert alternate space output" );
                                    altWarned = true;
                                }
                                altFailed = true;
                            }
                        }

                        ConvertToHalf( m_td, f, halfDst, px * 4 );
                    }
                }
                if( sink ) sink->Push( halfChunk.get(), n );
            }
            row += n;
        }

        if( pipeline && !syncPending() ) return failTransform();
        if( row != height || gainChunkActive )
        {
            if( m_td ) m_td->Sync();
            jpeg_abort( (j_common_ptr)m_cinfo );
            return false;
        }
        if( gainStream )
        {
            gainStream->Join();
            if( gainStream->Failed() )
            {
                mclog( LogLevel::Error, "JPEG: Failed to decode gain map" );
                jpeg_abort( (j_common_ptr)m_cinfo );
                return false;
            }
        }
        if( bands )
        {
            const bool decoded = bands->Finish();
            jpeg_abort( (j_common_ptr)m_cinfo );
            if( !decoded ) return false;
        }
        else
        {
            jpeg_finish_decompress( m_cinfo );
        }
        return true;
    }
    catch( ... )
    {
        if( m_td ) m_td->Sync();
        throw;
    }
}

// Returns the offset of the MPF TIFF header (first byte after the 'MPF\0' fourcc), or -1.
static int FindMpfTiffHeader( const uint8_t* data, size_t size )
{
    size_t pos = 2;  // skip Start-Of-Image
    for( int steps = 4096; steps > 0; steps-- )  // positions advance monotonically. The cap is only defense in depth
    {
        while( pos < size && data[pos] == 0xFF ) pos++;
        if( pos >= size || data[pos] == 0x00 ) return -1;
        const int marker = data[pos++];
        if( marker == 0xDA || marker == 0xD9 ) return -1;  // SOS, EOI
        if( ( marker >= 0xD0 && marker <= 0xD9 ) || marker == 0x01 ) continue;
        if( pos + 2 > size ) return -1;
        const size_t len = ( data[pos] << 8 ) | data[pos + 1];
        pos += 2;
        if( len < 2 ) return -1;
        const size_t payload = pos;
        if( marker == 0xE2 && len >= 6 )
        {
            if( payload + 4 <= size && memcmp( data + payload, "MPF\0", 4 ) == 0 ) return (int)( payload + 4 );
        }
        pos = payload + len - 2;
        if( pos > size ) return -1;
    }
    return -1;
}

static int FindOrientation( jpeg_decompress_struct* cinfo )
{
    for( auto marker = cinfo->marker_list; marker; marker = marker->next )
    {
        if( marker->marker != JPEG_APP0 + 1 || marker->data_length < 14 || memcmp( marker->data, "Exif\0\0", 6 ) != 0 ) continue;
        const int orientation = FindExifOrientation( marker->data + 6, (size_t)marker->data_length - 6 );
        if( orientation < 0 ) continue;
        if( orientation > 0 ) mclog( LogLevel::Info, "JPEG orientation: %d", orientation );
        return orientation;
    }
    return 0;
}

bool JpgLoader::Open()
{
    CheckPanic( m_valid, "Invalid JPEG file" );
    CheckPanic( !m_cinfo, "Already opened" );

    const uint8_t* mapped = MappedData();

    m_cinfo = new jpeg_decompress_struct();

    JpgErrorMgr jerr;
    m_cinfo->err = jpeg_std_error( &jerr.pub );
    jerr.pub.error_exit = []( j_common_ptr cinfo ) { longjmp( ((JpgErrorMgr*)cinfo->err)->setjmp_buffer, 1 ); };
    if( setjmp( jerr.setjmp_buffer ) ) return false;

    jpeg_create_decompress( m_cinfo );
    jpeg_mem_src( m_cinfo, mapped, (unsigned long)m_buf->size() );
    jpeg_save_markers( m_cinfo, JPEG_APP0 + 1, 0xFFFF );
    jpeg_save_markers( m_cinfo, JPEG_APP0 + 2, 0xFFFF );
    jpeg_read_header( m_cinfo, TRUE );
    m_orientation = FindOrientation( m_cinfo );

    jpeg_read_icc_profile( m_cinfo, &m_iccData, &m_iccSz );
    m_cmyk = m_cinfo->jpeg_color_space == JCS_CMYK || m_cinfo->jpeg_color_space == JCS_YCCK;
    m_grayScale = m_cinfo->jpeg_color_space == JCS_GRAYSCALE;

    m_gainMapOffset = -1;
    m_isIso = false;

    bool validGainMap = false;
    auto marker = m_cinfo->marker_list;
    while( marker )
    {
        if( marker->marker == JPEG_APP0 + 2 && marker->data_length > 28 &&
            memcmp( marker->data, "urn:iso:std:iso:ts:21496:-1\0", 28 ) == 0 )
        {
            BeReader rd{ marker->data + 28, (size_t)marker->data_length - 28 };
            uint16_t version;
            if( rd.ReadU16( version ) && version == 0 )  // minimum_version
            {
                validGainMap = true;
                m_isIso = true;
            }
            break;
        }
        marker = marker->next;
    }
    if( !m_isIso )
    {
        auto doc = LoadXmp( m_cinfo );
        if( doc )
        {
            if( auto root = doc->child( "x:xmpmeta" ).child( "rdf:RDF" ).child( "rdf:Description" ); root )
            {
                const auto hdrgmns = root.attribute( "xmlns:hdrgm" );
                const auto hdrgm = root.attribute( "hdrgm:Version" );
                const auto containerns = root.attribute( "xmlns:Container" );
                if( hdrgmns && strcmp( hdrgmns.as_string(), "http://ns.adobe.com/hdr-gain-map/1.0/" ) == 0 &&
                    containerns && strcmp( containerns.as_string(), "http://ns.google.com/photos/1.0/container/" ) == 0 &&
                    hdrgm && strcmp( hdrgm.as_string(), "1.0" ) == 0 )
                {
                    const auto container = root.child( "Container:Directory" ).child( "rdf:Seq" ).children( "rdf:li" );
                    for( auto li : container )
                    {
                        if( auto item = li.child( "Container:Item" ); item )
                        {
                            if( auto semantic = item.attribute( "Item:Semantic" ); semantic )
                            {
                                if( strcmp( semantic.as_string(), "GainMap" ) == 0 )
                                {
                                    validGainMap = true;
                                    break;
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    if( validGainMap )
    {
        auto marker = m_cinfo->marker_list;
        while( marker )
        {
            if( marker->marker == JPEG_APP0 + 2 && marker->data_length > 8 && memcmp( marker->data, "MPF\0", 4 ) == 0 )
            {
                TiffReader rd{ .base = marker->data + 4, .size = (size_t)marker->data_length - 4, .bigEndian = marker->data[4] == 0x4D };
                rd.pos = 2;  // skip endian indication
                uint16_t magic = 0, count = 0;
                uint32_t ifd0 = 0;
                if( rd.ReadU16( magic ) && magic == 42 && rd.ReadU32( ifd0 ) &&
                    rd.Seek( ifd0 ) && rd.ReadU16( count ) )
                {
                    int numImages = 0;
                    for( int i = 0; i < count; i++ )
                    {
                        uint16_t tag = 0, type = 0;
                        uint32_t cnt = 0, value = 0;
                        if( !rd.ReadU16( tag ) || !rd.ReadU16( type ) || !rd.ReadU32( cnt ) || !rd.ReadU32( value ) ) break;

                        if( tag == 0xB001 )
                        {
                            numImages = value;
                        }
                        else if( tag == 0xB002 )
                        {
                            if( !rd.Seek( value ) || rd.size - rd.pos < (size_t)std::max( numImages, 0 ) * 16 ) break;
                            for( int j = 0; j < numImages; j++ )
                            {
                                uint32_t attr = 0, size = 0, offset = 0;
                                if( !rd.ReadU32( attr ) || !rd.ReadU32( size ) || !rd.ReadU32( offset ) ) break;
                                rd.Skip( 4 );  // dependent entries

                                // Undefined or GainMap
                                if( j > 0 && ( attr == 0 || ( attr & 0xFFFFFF ) == 0x050000 ) )
                                {
                                    m_gainMapOffset = (int64_t)offset;
                                    break;
                                }
                            }
                            break;
                        }
                    }
                }
                break;
            }
            marker = marker->next;
        }
    }

    // Gain map offset is relative to the MPF TIFF header, whose location is not reported by libjpeg.
    if( m_gainMapOffset >= 0 )
    {
        const int tiffPos = FindMpfTiffHeader( mapped, m_buf->size() );
        if( tiffPos < 0 )
        {
            m_gainMapOffset = -1;
        }
        else
        {
            m_gainMapOffset += tiffPos;
            // the resolved entry must point at the secondary image's SOI marker
            const size_t off = (size_t)m_gainMapOffset;
            if( off > m_buf->size() || m_buf->size() - off < 2 || mapped[off] != 0xFF || mapped[off + 1] != 0xD8 )
            {
                m_gainMapOffset = -1;
            }
        }
        if( m_gainMapOffset < 0 ) mclog( LogLevel::Warning, "JPEG: invalid gain map entry" );
        else mclog( LogLevel::Info, "Gain map offset: %lld", (long long)m_gainMapOffset );
    }

    return true;
}

std::unique_ptr<pugi::xml_document> JpgLoader::LoadXmp( jpeg_decompress_struct* cinfo )
{
    constexpr const char XmpSig[] = "http://ns.adobe.com/xap/1.0/";
    constexpr size_t XmpSigLen = sizeof( XmpSig );

    auto marker = cinfo->marker_list;
    while( marker )
    {
        if( marker->marker == JPEG_APP0 + 1 )
        {
            if( marker->data_length > XmpSigLen && memcmp( marker->data, XmpSig, XmpSigLen ) == 0 )
            {
                auto doc = std::make_unique<pugi::xml_document>();
                if( doc->load_buffer( marker->data + XmpSigLen, marker->data_length - XmpSigLen ) ) return doc;
                break;
            }
        }
        marker = marker->next;
    }

    return nullptr;
}
