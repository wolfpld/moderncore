#include <catch2/catch_all.hpp>
#include <ImfChromaticities.h>
#include <ImfChromaticitiesAttribute.h>
#include <ImfRgbaFile.h>
#include <jpeglib.h>
#include <lcms2.h>
#include <png.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <tiffio.h>
#include <vector>

#include "contrib/half.hpp"
#include "src/image/BitmapAccumSink.hpp"
#include "src/image/ImageLoader.hpp"
#include "src/image/JpgLoader.hpp"
#include "src/image/RowSink.hpp"
#include "src/image/TonemappingSink.hpp"
#include "src/util/Bitmap.hpp"
#include "src/util/BitmapHdr.hpp"
#include "src/util/Logs.hpp"
#include "src/util/TaskDispatch.hpp"
#include "tests/util/TestUtils.hpp"

namespace
{
[[nodiscard]] std::vector<uint8_t> MakeRgba( uint32_t w, uint32_t h )
{
    std::vector<uint8_t> px( (size_t)w * h * 4 );
    for( uint32_t y = 0; y < h; y++ )
    {
            for( uint32_t x = 0; x < w; x++ )
            {
                auto p = px.data() + ( ( (size_t)y * w + x ) * 4 );
                p[0] = (uint8_t)( ( x * 7 + y * 13 ) & 0xFF );
                p[1] = (uint8_t)( ( x * 31 + y * 3 ) & 0xFF );
                p[2] = (uint8_t)( ( x + y * 101 ) & 0xFF );
                p[3] = (uint8_t)( 0x80 + ( ( x ^ y ) & 0x70 ) );
            }
    }
    return px;
}

struct LogLevelScope
{
    explicit LogLevelScope( LogLevel level ) : m_original( GetLogLevel() ) { SetLogLevel( level ); }
    ~LogLevelScope() { SetLogLevel( m_original ); }

    LogLevel m_original;
};

class RecordingSink final : public RowSink
{
public:
    RecordingSink( bool hdr, bool decline = false ) : m_hdr( hdr ), m_decline( decline ) {}
    bool Begin( uint32_t width, uint32_t height, Colorspace colorspace, int orientation, bool hdr ) override
    {
        m_begins++;
        if( m_decline ) return false;
        REQUIRE( hdr == m_hdr );
        m_width = width;
        m_height = height;
        m_colorspace = colorspace;
        m_orientation = orientation;
        m_pixels.resize( (size_t)width * height * ( hdr ? 8 : 4 ) );
        return true;
    }
    void Push( const void* rows, uint32_t count ) override
    {
        REQUIRE( m_begins == 1 );
        REQUIRE( m_finishes == 0 );
        REQUIRE( count > 0 );
        REQUIRE( m_row + count <= m_height );
        m_counts.push_back( count );
        memcpy( m_pixels.data() + (size_t)m_row * m_width * ( m_hdr ? 8 : 4 ), rows, (size_t)count * m_width * ( m_hdr ? 8 : 4 ) );
        m_row += count;
    }
    void Finish() override
    {
        m_finishes++;
        REQUIRE( m_row == m_height );
    }
    void Abort() override { m_aborts++; }
    int m_begins = 0, m_finishes = 0, m_aborts = 0;
    bool m_hdr = false;
    bool m_decline = false;
    uint32_t m_width = 0, m_height = 0, m_row = 0;
    int m_orientation = -1;
    Colorspace m_colorspace = Colorspace::BT709;
    std::vector<uint32_t> m_counts;
    std::vector<uint8_t> m_pixels;
};

[[nodiscard]] uint64_t Sum( const std::vector<uint32_t>& v )
{
    uint64_t s = 0;
    for( auto x : v ) s += x;
    return s;
}


[[nodiscard]] uint32_t Crc32( const std::vector<uint8_t>& v )
{
    uint32_t tab[256];
    for( uint32_t i = 0; i < 256; i++ )
    {
        uint32_t c = i;
        for( int k = 0; k < 8; k++ ) c = ( c & 1 ) ? 0xEDB88320u ^ ( c >> 1 ) : c >> 1;
        tab[i] = c;
    }
    uint32_t c = 0xFFFFFFFFu;
    for( uint8_t b : v ) c = tab[( c ^ b ) & 0xFF] ^ ( c >> 8 );
    return ~c;
}


void WritePng( const char* path, const std::vector<uint8_t>& px, uint32_t w, uint32_t h, int bitDepth, bool interlace,
               int cicpTransfer = 0, const std::vector<uint8_t>* icc = nullptr )
{
    auto* f = fopen( path, "wb" );
    REQUIRE( f );
    auto* png = png_create_write_struct( PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr );
    auto* info = png_create_info_struct( png );
    REQUIRE( setjmp( png_jmpbuf( png ) ) == 0 );
    png_init_io( png, f );
    png_set_IHDR( png, info, w, h, bitDepth, PNG_COLOR_TYPE_RGBA,
        interlace ? PNG_INTERLACE_ADAM7 : PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT );
    if( cicpTransfer )
    {
        png_unknown_chunk uc {};
        memcpy( uc.name, "cICP", 5 );
        const png_byte cicp[4] = { 9, (png_byte) cicpTransfer, 0, 1 };
        uc.data = (png_bytep) png_malloc( png, 4 );
        memcpy( uc.data, cicp, 4 );
        uc.size = 4;
        uc.location = PNG_HAVE_IHDR;
        png_set_unknown_chunks( png, info, &uc, 1 );
        png_free( png, uc.data );
        png_set_keep_unknown_chunks( png, PNG_HANDLE_CHUNK_ALWAYS, nullptr, 0 );
    }
    if( icc ) png_set_iCCP( png, info, "icc", PNG_COMPRESSION_TYPE_BASE, (png_const_bytep) icc->data(), (png_uint_32) icc->size() );
    png_write_info( png, info );
    int passes = 1;
    if( interlace ) passes = png_set_interlace_handling( png );
    const size_t rowBytes = (size_t)w * 4 * ( bitDepth / 8 );
    for( int pass = 0; pass < passes; pass++ )
    {
            for( uint32_t y = 0; y < h; y++ )
            {
                std::vector<uint8_t> row( rowBytes );
                for( uint32_t x = 0; x < w * 4; x++ )
                {
                    const uint8_t v = px[(size_t)y * w * 4 + x];
                    if( bitDepth == 8 ) row[x] = v;
                    else { row[x * 2] = v; row[x * 2 + 1] = v; }
                }
                png_write_row( png, row.data() );
            }
    }
    png_write_end( png, nullptr );
    png_destroy_write_struct( &png, &info );
    fclose( f );
}

void WriteJpeg( const char* path, const std::vector<uint8_t>& rgb, uint32_t w, uint32_t h, bool subsample, bool progressive = false,
                const std::vector<uint8_t>* icc = nullptr, uint32_t restartRows = 0, bool rgbComponentIds = false,
                uint32_t lumaSamp = 0, bool adobeMarker = false )
{
    auto* f = fopen( path, "wb" );
    REQUIRE( f );
    jpeg_compress_struct cmi {};
    jpeg_error_mgr jerr;
    cmi.err = jpeg_std_error( &jerr );
    jpeg_create_compress( &cmi );
    jpeg_stdio_dest( &cmi, f );
    cmi.image_width = w;
    cmi.image_height = h;
    cmi.input_components = 3;
    cmi.in_color_space = JCS_RGB;
    jpeg_set_defaults( &cmi );
    jpeg_set_quality( &cmi, 95, TRUE );
    if( restartRows ) cmi.restart_in_rows = restartRows;
    if( rgbComponentIds )
    {
        cmi.write_JFIF_header = FALSE;
        cmi.comp_info[0].component_id = 'R';
        cmi.comp_info[1].component_id = 'G';
        cmi.comp_info[2].component_id = 'B';
    }
    if( adobeMarker )
    {
        cmi.write_JFIF_header = FALSE;
        cmi.write_Adobe_marker = TRUE;
    }
    if( progressive ) jpeg_simple_progression( &cmi );
    if( lumaSamp )
    {
        cmi.comp_info[0].h_samp_factor = lumaSamp >> 4;
        cmi.comp_info[0].v_samp_factor = lumaSamp & 15;
        cmi.comp_info[1].h_samp_factor = 1;
        cmi.comp_info[1].v_samp_factor = 1;
        cmi.comp_info[2].h_samp_factor = 1;
        cmi.comp_info[2].v_samp_factor = 1;
    }
    else if( !subsample )
    {
        cmi.comp_info[0].h_samp_factor = 1;
        cmi.comp_info[0].v_samp_factor = 1;
    }
    jpeg_start_compress( &cmi, TRUE );
    if( icc ) jpeg_write_icc_profile( &cmi, icc->data(), (unsigned int)icc->size() );
    while( cmi.next_scanline < h )
    {
        JSAMPLE* row = (JSAMPLE*)&rgb[(size_t)cmi.next_scanline * w * 3];
        jpeg_write_scanlines( &cmi, &row, 1 );
    }
    jpeg_finish_compress( &cmi );
    jpeg_destroy_compress( &cmi );
    fclose( f );
}

void WriteFileBytes( const char* path, const std::vector<uint8_t>& bytes )
{
    auto* f = fopen( path, "wb" );
    REQUIRE( f );
    REQUIRE( fwrite( bytes.data(), 1, bytes.size(), f ) == bytes.size() );
    fclose( f );
}

size_t FindScanStart( const std::vector<uint8_t>& bytes, size_t start )
{
    REQUIRE( start + 2 <= bytes.size() );
    REQUIRE( ( bytes[start] == 0xFF && bytes[start + 1] == 0xD8 ) );
    size_t pos = start + 2;
    while( pos + 1 < bytes.size() )
    {
        if( bytes[pos] != 0xFF )
        {
            pos++;
            continue;
        }
        size_t q = pos;
        while( q < bytes.size() && bytes[q] == 0xFF ) q++;
        if( q >= bytes.size() ) break;
        const unsigned marker = bytes[q];
        if( marker == 0xD8 || marker == 0x01 || ( marker >= 0xD0 && marker <= 0xD7 ) )
        {
            pos = q + 1;
            continue;
        }
        if( marker == 0xD9 ) break;
        if( q + 2 >= bytes.size() ) break;
        const size_t len = ( size_t( bytes[q + 1] ) << 8 ) | bytes[q + 2];
        if( len < 2 ) break;
        const size_t next = q + 1 + len;
        if( next > bytes.size() ) break;
        if( marker == 0xDA ) return next;
        pos = next;
    }
    REQUIRE( false );
    return 0;
}

void CorruptEntropyBetweenRestartMarkers( std::vector<uint8_t>& bytes, size_t scanStart )
{
    size_t first = 0;
    size_t second = 0;
    for( size_t i = scanStart; i + 1 < bytes.size(); i++ )
    {
        if( bytes[i] == 0xFF && bytes[i + 1] >= 0xD0 && bytes[i + 1] <= 0xD7 )
        {
            if( first == 0 ) first = i;
            else
            {
                second = i;
                break;
            }
            i++;
        }
    }
    REQUIRE( first != 0 );
    REQUIRE( second != 0 );
    REQUIRE( second > first + 3 );
    bytes.erase( bytes.begin() + (ptrdiff_t)( first + 3 ), bytes.begin() + (ptrdiff_t)second );
}

[[nodiscard]] std::vector<uint8_t> SaveSrgbProfile()
{
    auto* prof = cmsCreate_sRGBProfile();
    REQUIRE( prof );
    cmsUInt32Number sz = 0;
    REQUIRE( cmsSaveProfileToMem( prof, nullptr, &sz ) );
    std::vector<uint8_t> icc( sz );
    REQUIRE( cmsSaveProfileToMem( prof, icc.data(), &sz ) );
    cmsCloseProfile( prof );
    return icc;
}

void WriteJpegGray( const char* path, const std::vector<uint8_t>& gray, uint32_t w, uint32_t h, uint32_t restartRows = 0,
                    uint32_t lumaSamp = 0 )
{
    auto* f = fopen( path, "wb" );
    REQUIRE( f );
    jpeg_compress_struct cmi {};
    jpeg_error_mgr jerr;
    cmi.err = jpeg_std_error( &jerr );
    jpeg_create_compress( &cmi );
    jpeg_stdio_dest( &cmi, f );
    cmi.image_width = w;
    cmi.image_height = h;
    cmi.input_components = 1;
    cmi.in_color_space = JCS_GRAYSCALE;
    jpeg_set_defaults( &cmi );
    jpeg_set_quality( &cmi, 95, TRUE );
    if( restartRows ) cmi.restart_in_rows = restartRows;
    if( lumaSamp )
    {
        cmi.comp_info[0].h_samp_factor = lumaSamp >> 4;
        cmi.comp_info[0].v_samp_factor = lumaSamp & 15;
    }
    jpeg_start_compress( &cmi, TRUE );
    while( cmi.next_scanline < h )
    {
        JSAMPLE* row = (JSAMPLE*)&gray[(size_t)cmi.next_scanline * w];
        jpeg_write_scanlines( &cmi, &row, 1 );
    }
    jpeg_finish_compress( &cmi );
    jpeg_destroy_compress( &cmi );
    fclose( f );
}

void PatchSofSampling( std::vector<uint8_t>& bytes, uint32_t lumaSamp )
{
    size_t pos = 2;
    while( pos + 1 < bytes.size() )
    {
        if( bytes[pos] != 0xFF )
        {
            pos++;
            continue;
        }
        size_t q = pos;
        while( q < bytes.size() && bytes[q] == 0xFF ) q++;
        if( q >= bytes.size() ) break;
        const unsigned marker = bytes[q];
        if( marker == 0xD8 || marker == 0x01 || ( marker >= 0xD0 && marker <= 0xD7 ) )
        {
            pos = q + 1;
            continue;
        }
        if( marker == 0xD9 ) break;
        if( q + 2 >= bytes.size() ) break;
        const size_t len = ( size_t( bytes[q + 1] ) << 8 ) | bytes[q + 2];
        if( len < 2 ) break;
        if( marker == 0xC0 || marker == 0xC1 )
        {
            REQUIRE( q + 11 < bytes.size() );
            bytes[q + 10] = (uint8_t)lumaSamp;
            return;
        }
        const size_t next = q + 1 + len;
        if( next > bytes.size() ) break;
        pos = next;
    }
    REQUIRE( false );
}

[[nodiscard]] std::vector<uint8_t> ReadFileBytes( const char* path )
{
    FILE* f = fopen( path, "rb" );
    REQUIRE( f );
    fseek( f, 0, SEEK_END );
    const long size = ftell( f );
    REQUIRE( size >= 0 );
    fseek( f, 0, SEEK_SET );
    std::vector<uint8_t> bytes( (size_t)size );
    REQUIRE( fread( bytes.data(), 1, bytes.size(), f ) == bytes.size() );
    fclose( f );
    return bytes;
}

void PutBe16( std::vector<uint8_t>& v, size_t off, uint16_t x )
{
    v[off] = (uint8_t)( x >> 8 );
    v[off + 1] = (uint8_t)x;
}

void PutBe32( std::vector<uint8_t>& v, size_t off, uint32_t x )
{
    v[off] = (uint8_t)( x >> 24 );
    v[off + 1] = (uint8_t)( x >> 16 );
    v[off + 2] = (uint8_t)( x >> 8 );
    v[off + 3] = (uint8_t)x;
}

void AppendBe32( std::vector<uint8_t>& v, uint32_t x )
{
    v.push_back( (uint8_t)( x >> 24 ) );
    v.push_back( (uint8_t)( x >> 16 ) );
    v.push_back( (uint8_t)( x >> 8 ) );
    v.push_back( (uint8_t)x );
}

[[nodiscard]] std::vector<uint8_t> IsoGainMapPayload( int channels, bool alternate )
{
    static const char urn[] = "urn:iso:std:iso:ts:21496:-1";
    std::vector<uint8_t> payload;
    for( size_t i = 0; i < 28; i++ ) payload.push_back( i < sizeof( urn ) - 1 ? (uint8_t)urn[i] : 0 );
    AppendBe32( payload, 0 );  // version
    uint8_t flags = 0x40;
    if( channels == 3 ) flags |= 0x80;
    if( alternate ) flags &= ~0x40;
    payload.push_back( flags );
    AppendBe32( payload, 1 );
    AppendBe32( payload, 1 );
    AppendBe32( payload, 1 );
    AppendBe32( payload, 1 );
    for( int c = 0; c < channels; c++ )
    {
        const int32_t minN = c == 0 ? -1 : c == 1 ? 0 : 1;
        const int32_t maxN = c == 0 ? 2 : c == 1 ? 3 : 4;
        AppendBe32( payload, (uint32_t)minN );
        AppendBe32( payload, 4 );
        AppendBe32( payload, (uint32_t)maxN );
        AppendBe32( payload, 1 );
        AppendBe32( payload, 1 );
        AppendBe32( payload, 1 );
        AppendBe32( payload, 1 );
        AppendBe32( payload, 64 );
        AppendBe32( payload, 1 );
        AppendBe32( payload, 64 );
    }
    return payload;
}

void AppendJpegMarker( std::vector<uint8_t>& out, uint8_t marker, const std::vector<uint8_t>& payload )
{
    const uint16_t len = (uint16_t)( payload.size() + 2 );
    out.push_back( 0xFF );
    out.push_back( marker );
    out.push_back( (uint8_t)( len >> 8 ) );
    out.push_back( (uint8_t)len );
    out.insert( out.end(), payload.begin(), payload.end() );
}

[[nodiscard]] std::vector<uint8_t> MpfGainMapMarker( uint32_t relOffset, uint32_t gainMapSize )
{
    std::vector<uint8_t> tiff( 70, 0 );
    tiff[0] = 'M';
    tiff[1] = 'M';
    PutBe16( tiff, 2, 42 );
    PutBe32( tiff, 4, 8 );
    PutBe16( tiff, 8, 2 );
    PutBe16( tiff, 10, 0xB001 );
    PutBe16( tiff, 12, 4 );
    PutBe32( tiff, 14, 1 );
    PutBe32( tiff, 18, 2 );
    PutBe16( tiff, 22, 0xB002 );
    PutBe16( tiff, 24, 7 );
    PutBe32( tiff, 26, 2 );
    PutBe32( tiff, 30, 38 );
    PutBe32( tiff, 34, 0 );
    PutBe32( tiff, 38, 0 );
    PutBe32( tiff, 42, 0 );
    PutBe32( tiff, 46, 0 );
    PutBe32( tiff, 50, 0 );
    PutBe32( tiff, 54, 0 );
    PutBe32( tiff, 58, gainMapSize );
    PutBe32( tiff, 62, relOffset );
    PutBe32( tiff, 66, 0 );
    std::vector<uint8_t> payload = { 'M', 'P', 'F', 0 };
    payload.insert( payload.end(), tiff.begin(), tiff.end() );
    return payload;
}

void WriteIsoGainMapJpeg( const char* path, const std::vector<uint8_t>& baseRgb, uint32_t bw, uint32_t bh, bool subsample,
                          const std::vector<uint8_t>& gain, uint32_t gmW, uint32_t gmH, int gmChannels,
                          bool alternate, const std::vector<uint8_t>* gainIcc, uint32_t restartRows = 0,
                          uint32_t gainLumaSamp = 0 )
{
    const std::string baseFile = std::string( path ) + ".base";
    const std::string gainFile = std::string( path ) + ".gm";
    WriteJpeg( baseFile.c_str(), baseRgb, bw, bh, subsample, false, nullptr, restartRows );
    if( gmChannels == 1 ) WriteJpegGray( gainFile.c_str(), gain, gmW, gmH, restartRows, gainLumaSamp );
    else WriteJpeg( gainFile.c_str(), gain, gmW, gmH, false, false, gainIcc, restartRows );
    const auto baseBytes = ReadFileBytes( baseFile.c_str() );
    auto gainBytes = ReadFileBytes( gainFile.c_str() );
    if( gmChannels == 1 && gainLumaSamp ) PatchSofSampling( gainBytes, gainLumaSamp );
    const auto isoPayload = IsoGainMapPayload( gmChannels, alternate );
    std::vector<uint8_t> isoMarker;
    AppendJpegMarker( isoMarker, 0xE2, isoPayload );
    std::vector<uint8_t> gainOut( gainBytes.begin(), gainBytes.begin() + 2 );
    AppendJpegMarker( gainOut, 0xE2, isoPayload );
    gainOut.insert( gainOut.end(), gainBytes.begin() + 2, gainBytes.end() );
    const uint32_t relOffset = (uint32_t)( baseBytes.size() + 78 - 10 );
    const auto mpfPayload = MpfGainMapMarker( relOffset, (uint32_t)gainOut.size() );
    std::vector<uint8_t> mpfMarker;
    AppendJpegMarker( mpfMarker, 0xE2, mpfPayload );
    std::vector<uint8_t> out( baseBytes.begin(), baseBytes.begin() + 2 );
    AppendJpegMarker( out, 0xE2, isoPayload );
    out.insert( out.end(), mpfMarker.begin(), mpfMarker.end() );
    out.insert( out.end(), baseBytes.begin() + 2, baseBytes.end() );
    out.insert( out.end(), gainOut.begin(), gainOut.end() );
    auto* f = fopen( path, "wb" );
    REQUIRE( f );
    REQUIRE( fwrite( out.data(), 1, out.size(), f ) == out.size() );
    fclose( f );
    remove( baseFile.c_str() );
    remove( gainFile.c_str() );
}

void WriteTiff( const char* path, const std::vector<uint8_t>& px, uint32_t w, uint32_t h, bool tiled, int spp = 3, bool miniswhite = false )
{
    auto* t = TIFFOpen( path, "w" );
    REQUIRE( t );
    TIFFSetField( t, TIFFTAG_IMAGEWIDTH, w );
    TIFFSetField( t, TIFFTAG_IMAGELENGTH, h );
    TIFFSetField( t, TIFFTAG_BITSPERSAMPLE, 8 );
    TIFFSetField( t, TIFFTAG_SAMPLESPERPIXEL, spp );
    TIFFSetField( t, TIFFTAG_PHOTOMETRIC, spp == 1 ? ( miniswhite ? PHOTOMETRIC_MINISWHITE : PHOTOMETRIC_MINISBLACK ) : PHOTOMETRIC_RGB );
    TIFFSetField( t, TIFFTAG_COMPRESSION, COMPRESSION_LZW );
    TIFFSetField( t, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG );
    if( tiled )
    {
        TIFFSetField( t, TIFFTAG_TILEWIDTH, 64 );
        TIFFSetField( t, TIFFTAG_TILELENGTH, 64 );
        std::vector<uint8_t> tile( 64 * 64 * 3 );
        for( uint32_t ty = 0; ty < h; ty += 64 )
        {
                for( uint32_t tx = 0; tx < w; tx += 64 )
                {
                    for( uint32_t yy = 0; yy < 64; yy++ )
                    {
                            for( uint32_t xx = 0; xx < 64 * 3; xx++ )
                            {
                                const uint32_t gx = std::min( tx + xx / 3, w - 1 ), gy = std::min( ty + yy, h - 1 );
                                tile[(size_t)yy * 64 * 3 + xx] = px[((size_t)gy * w + gx ) * 4 + xx % 3];
                            }
                    }
                    TIFFWriteTile( t, tile.data(), tx, ty, 0, 0 );
                }
        }
    }
    else
    {
        std::vector<uint8_t> row( (size_t)w * spp );
        for( uint32_t y = 0; y < h; y++ )
        {
            for( uint32_t xx = 0; xx < w; xx++ )
            {
                if( spp == 1 ) row[xx] = px[((size_t)y * w + xx ) * 4];
                else for( int c = 0; c < spp; c++ ) row[xx * spp + c] = px[((size_t)y * w + xx ) * 4 + c];
            }
            TIFFWriteScanline( t, row.data(), y, 0 );
        }
    }
    TIFFClose( t );
}

void WriteExr( const char* path, const std::vector<half_float::half>& rgba, uint32_t w, uint32_t h, bool withChromaticities )
{
    Imf::Header header( w, h );
    if( withChromaticities )
    {
        const Imf::Chromaticities dci(
            IMATH_NAMESPACE::V2f( 0.680f, 0.320f ), IMATH_NAMESPACE::V2f( 0.265f, 0.690f ),
            IMATH_NAMESPACE::V2f( 0.150f, 0.060f ), IMATH_NAMESPACE::V2f( 0.314f, 0.351f ) );
        header.insert( "chromaticities", Imf::ChromaticitiesAttribute( dci ) );
    }
    Imf::RgbaOutputFile out( path, header, Imf::WRITE_RGBA );
    out.setFrameBuffer( (const Imf::Rgba*)rgba.data(), 1, w );
    out.writePixels( h );
}

std::vector<half_float::half> MakeHalf( uint32_t w, uint32_t h )
{
    std::vector<half_float::half> px( (size_t)w * h * 4 );
    for( uint32_t y = 0; y < h; y++ )
    {
            for( uint32_t x = 0; x < w; x++ )
            {
                auto v = 0.1f + ( ( x * 131 + y * 17 ) % 1000 ) / 400.f;
                px[((size_t)y * w + x ) * 4 + 0] = half_float::half( v );
                px[((size_t)y * w + x ) * 4 + 1] = half_float::half( v * 0.5f );
                px[((size_t)y * w + x ) * 4 + 2] = half_float::half( v * 0.25f );
                px[((size_t)y * w + x ) * 4 + 3] = half_float::half( 0.f );
            }
    }
    return px;
}
}

TEST_CASE( "RowSink chunkBuf contract across streaming loaders", "[rowsink][contract]" )
{
    TempDir tmp = TempDir::create();
    SECTION( "PNG non-interlaced streams multiple chunks" )
    {
        const uint32_t w = 1024, h = 600;
        const auto px = MakeRgba( w, h );
        const auto path = tmp.filePath( "a.png" );
        WritePng( path.c_str(), px, w, h, 8, false );
        auto loader = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral );
        REQUIRE( loader );
        REQUIRE( loader->SupportsChunks() );
        RecordingSink sink( false );
        REQUIRE( loader->LoadChunks( sink ) );
        CHECK( sink.m_begins == 1 );
        CHECK( sink.m_finishes == 1 );
        CHECK( sink.m_aborts == 0 );
        CHECK( Sum( sink.m_counts ) == h );
        CHECK( sink.m_counts.size() > 1 );
        CHECK( sink.m_orientation == 0 );
    }
    SECTION( "JPEG baseline streams chunks at chunkBuf capacity" )
    {
        const uint32_t w = 64, h = 5000;
        const auto px = MakeRgba( w, h );
        std::vector<uint8_t> rgb( (size_t)w * h * 3 );
        for( size_t i = 0; i < (size_t)w * h; i++ ) for( int c = 0; c < 3; c++ ) rgb[i * 3 + c] = px[i * 4 + c];
        const auto path = tmp.filePath( "a.jpg" );
        WriteJpeg( path.c_str(), rgb, w, h, false );
        auto loader = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral );
        REQUIRE( loader );
        REQUIRE( loader->SupportsChunks() );
        RecordingSink sink( false );
        REQUIRE( loader->LoadChunks( sink ) );
        CHECK( sink.m_counts.size() == 2 );
        CHECK( sink.m_counts[0] == 4096 );
        CHECK( sink.m_counts[1] == 904 );
        CHECK( Sum( sink.m_counts ) == h );
    }
    SECTION( "JPEG 4:2:0 accumulates two-row scanline reads into one chunkBuf" )
    {
        const uint32_t w = 512, h = 600;
        const auto px = MakeRgba( w, h );
        std::vector<uint8_t> rgb( (size_t)w * h * 3 );
        for( size_t i = 0; i < (size_t)w * h; i++ ) for( int c = 0; c < 3; c++ ) rgb[i * 3 + c] = px[i * 4 + c];
        const auto path = tmp.filePath( "a420.jpg" );
        WriteJpeg( path.c_str(), rgb, w, h, true );
        auto loader = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral );
        REQUIRE( loader );
        RecordingSink sink( false );
        REQUIRE( loader->LoadChunks( sink ) );
        CHECK( sink.m_counts.size() == 2 );
        CHECK( sink.m_counts[0] == 512 );
        CHECK( sink.m_counts[1] == 88 );
        CHECK( Sum( sink.m_counts ) == h );
    }
    SECTION( "JPEG ICC HDR streams chunks at chunkBuf capacity" )
    {
        const uint32_t w = 512, h = 5000;
        const auto px = MakeRgba( w, h );
        std::vector<uint8_t> rgb( (size_t)w * h * 3 );
        for( size_t i = 0; i < (size_t)w * h; i++ ) for( int c = 0; c < 3; c++ ) rgb[i * 3 + c] = px[i * 4 + c];
        const auto icc = SaveSrgbProfile();
        const auto path = tmp.filePath( "hdr.jpg" );
        WriteJpeg( path.c_str(), rgb, w, h, true, false, &icc );
        TaskDispatch td( 3, "tjhdr" );
        auto loader = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral, &td );
        REQUIRE( loader );
        REQUIRE( loader->IsHdr() );
        RecordingSink sink( true );
        REQUIRE( loader->LoadChunksHdr( sink, Colorspace::BT2020 ) );
        CHECK( sink.m_counts.size() == 2 );
        CHECK( sink.m_counts[0] == 4096 );
        CHECK( sink.m_counts[1] == 904 );
        CHECK( Sum( sink.m_counts ) == h );
        CHECK( sink.m_colorspace == Colorspace::BT2020 );
        CHECK( sink.m_orientation == 0 );
    }
    SECTION( "EXR streams chunks" )
    {
        const uint32_t w = 64, h = 3000;
        const auto px = MakeHalf( w, h );
        const auto path = tmp.filePath( "a.exr" );
        WriteExr( path.c_str(), px, w, h, false );
        auto loader = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral );
        REQUIRE( loader );
        REQUIRE( loader->SupportsChunks() );
        RecordingSink sink( true );
        REQUIRE( loader->LoadChunksHdr( sink, Colorspace::BT709 ) );
        CHECK( sink.m_counts.size() > 1 );
        CHECK( Sum( sink.m_counts ) == h );
        CHECK( sink.m_colorspace == Colorspace::BT709 );
    }
    SECTION( "TIFF strips stream; tiled TIFF falls back to one chunkBuf" )
    {
        const uint32_t w = 64, h = 5000;
        const auto px = MakeRgba( w, h );
        const auto stripPath = tmp.filePath( "s.tif" );
        WriteTiff( stripPath.c_str(), px, w, h, false );
        auto loader = GetImageLoader( stripPath.c_str(), ToneMap::Operator::PbrNeutral );
        REQUIRE( loader );
        RecordingSink sink( false );
        REQUIRE( loader->LoadChunks( sink ) );
        CHECK( sink.m_counts.size() > 1 );
        const auto tilePath = tmp.filePath( "t.tif" );
        WriteTiff( tilePath.c_str(), px, 128, 128, true );
        auto tiledLoader = GetImageLoader( tilePath.c_str(), ToneMap::Operator::PbrNeutral );
        REQUIRE( tiledLoader );
        RecordingSink tiledSink( false );
        REQUIRE( tiledLoader->LoadChunks( tiledSink ) );
        CHECK( tiledSink.m_counts.size() == 1 );
    }

    SECTION( "TIFF YCbCr falls back to whole-frame decode" )
    {
        const uint32_t w = 64, h = 5000;
        const auto px = MakeRgba( w, h );
        const auto path = tmp.filePath( "ycc.tif" );
        auto* tif = TIFFOpen( path.c_str(), "w" );
        REQUIRE( tif );
        TIFFSetField( tif, TIFFTAG_IMAGEWIDTH, w );
        TIFFSetField( tif, TIFFTAG_IMAGELENGTH, h );
        TIFFSetField( tif, TIFFTAG_BITSPERSAMPLE, 8 );
        TIFFSetField( tif, TIFFTAG_SAMPLESPERPIXEL, 3 );
        TIFFSetField( tif, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_YCBCR );
        TIFFSetField( tif, TIFFTAG_COMPRESSION, COMPRESSION_LZW );
        TIFFSetField( tif, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG );
        TIFFSetField( tif, TIFFTAG_ROWSPERSTRIP, 16 );
        {
            const uint16_t subSamp[2] = { 2, 1 };
            TIFFSetField( tif, TIFFTAG_YCBCRSUBSAMPLING, subSamp[0], subSamp[1] );
        }
        std::vector<uint8_t> row( (size_t)w * 3 );
        for( uint32_t y = 0; y < h; y++ )
        {
            for( uint32_t x = 0; x < w; x++ )
            {
                    for( int c = 0; c < 3; c++ ) row[x * 3 + c] = px[((size_t)y * w + x ) * 4 + c];
            }
            REQUIRE( TIFFWriteScanline( tif, row.data(), y, 0 ) >= 0 );
        }
        TIFFClose( tif );

        auto loader = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral );
        REQUIRE( loader );
        RecordingSink sink( false );
        REQUIRE( loader->LoadChunks( sink ) );
        CHECK( sink.m_counts.size() == 1 );
    }

    SECTION( "EXR with degenerate chromaticities decodes uncorrected instead of crashing" )
    {
        const uint32_t w = 1024, h = 300;
        const auto px = MakeHalf( w, h );
        const auto path = tmp.filePath( "degen.exr" );
        {
            Imf::Header header( w, h );
            Imf::Chromaticities chroma( IMATH_NAMESPACE::V2f( 0.64f, 0.33f ), IMATH_NAMESPACE::V2f( 0.64f, 0.33f ),
                                        IMATH_NAMESPACE::V2f( 0.30f, 0.60f ), IMATH_NAMESPACE::V2f( 0.15f, 0.06f ) );
            header.insert( "chromaticities", Imf::ChromaticitiesAttribute( chroma ) );
            Imf::RgbaOutputFile out( path.c_str(), header, Imf::WRITE_RGBA );
            out.setFrameBuffer( (const Imf::Rgba*)px.data(), 1, w );
            out.writePixels( h );
        }
        auto loader = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral );
        REQUIRE( loader );
        RecordingSink sink( true );
        REQUIRE( loader->LoadChunksHdr( sink, Colorspace::BT709 ) );
        CHECK( Sum( sink.m_counts ) == h );
        auto fixed = px;
        for( size_t i = 0; i < (size_t)w * h; i++ ) fixed[i * 4 + 3] = half_float::half( 1.f );
        const std::vector<uint8_t> want( (const uint8_t*)fixed.data(), (const uint8_t*)fixed.data() + (size_t)w * h * 8 );
        CHECK( sink.m_pixels == want );
    }

    SECTION( "TIFF without PhotometricInterpretation declines streaming and keeps MINISBLACK semantics" )
    {
        const uint32_t w = 64, h = 5000;
        std::vector<uint8_t> gray( (size_t)w * h );
        for( size_t y = 0; y < h; y++ )
        {
                for( uint32_t x = 0; x < w; x++ ) gray[y * w + x] = (uint8_t)( ( x * 3 + y ) & 0xFF );
        }
        const auto path = tmp.filePath( "nophoto.tif" );
        auto* tif = TIFFOpen( path.c_str(), "w" );
        REQUIRE( tif );
        TIFFSetField( tif, TIFFTAG_IMAGEWIDTH, w );
        TIFFSetField( tif, TIFFTAG_IMAGELENGTH, h );
        TIFFSetField( tif, TIFFTAG_BITSPERSAMPLE, 8 );
        TIFFSetField( tif, TIFFTAG_SAMPLESPERPIXEL, 1 );
        TIFFSetField( tif, TIFFTAG_COMPRESSION, COMPRESSION_LZW );
        TIFFSetField( tif, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG );
        TIFFSetField( tif, TIFFTAG_ROWSPERSTRIP, 64 );
        for( uint32_t y = 0; y < h; y++ )
        {
                REQUIRE( TIFFWriteScanline( tif, (void*)( gray.data() + (size_t)y * w ), y, 0 ) >= 0 );
        }
        TIFFClose( tif );

        auto loader = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral );
        REQUIRE( loader );
        RecordingSink sink( false );
        REQUIRE( loader->LoadChunks( sink ) );
        CHECK( sink.m_counts.size() == 1 );
        std::vector<uint8_t> want;
        want.reserve( gray.size() );
        for( uint8_t v : gray )
        {
            want.push_back( v );
            want.push_back( v );
            want.push_back( v );
            want.push_back( 0xFF );
        }
        CHECK( sink.m_pixels == want );
    }

    SECTION( "progressive JPEG delivers one complete fallback chunkBuf" )
    {
        const uint32_t w = 512, h = 256;
        const auto px = MakeRgba( w, h );
        std::vector<uint8_t> rgb( (size_t)w * h * 3 );
        for( uint32_t y = 0; y < h; y++ )
        {
                for( uint32_t xx = 0; xx < w; xx++ )
                {
                        for( int c = 0; c < 3; c++ ) rgb[xx * 3 + c + (size_t)y * w * 3] = px[((size_t)y * w + xx ) * 4 + c];
                }
        }
        const auto path = tmp.filePath( "prog.jpg" );
        WriteJpeg( path.c_str(), rgb, w, h, false, true );
        auto loader = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral );
        REQUIRE( loader );
        RecordingSink sink( false );
        REQUIRE( loader->LoadChunks( sink ) );
        CHECK( sink.m_counts.size() == 1 );
        CHECK( Sum( sink.m_counts ) == h );
    }

    SECTION( "truncated EXR aborts instead of streaming partial chunks" )
    {
        const uint32_t w = 1024, h = 512;
        const auto px = MakeHalf( w, h );
        const auto path = tmp.filePath( "trunc.exr" );
        {
            Imf::Header header( w, h );
            header.compression() = Imf::PIZ_COMPRESSION;
            Imf::RgbaOutputFile out( path.c_str(), header, Imf::WRITE_RGBA );
            out.setFrameBuffer( (const Imf::Rgba*)px.data(), 1, w );
            out.writePixels( h );
        }
        std::vector<uint8_t> full;
        {
            auto* f = fopen( path.c_str(), "rb" );
            REQUIRE( f );
            uint8_t buf[65536];
            size_t n;
            while( ( n = fread( buf, 1, sizeof buf, f ) ) > 0 ) full.insert( full.end(), buf, buf + n );
            fclose( f );
        }
        REQUIRE( full.size() > 16384 );
        {
            auto* f = fopen( path.c_str(), "wb" );
            REQUIRE( f );
            fwrite( full.data(), 1, full.size() * 2 / 5, f );
            fclose( f );
        }
        auto loader = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral );
        REQUIRE( loader );
        REQUIRE( loader->SupportsChunks() );
        RecordingSink sink( true );
        CHECK( loader->LoadChunksHdr( sink, Colorspace::BT709 ) == false );
        CHECK( sink.m_finishes == 0 );
        CHECK( sink.m_aborts == 1 );
    }

    SECTION( "PNG HDR chunk decode survives mid-stream truncation with a task dispatch" )
    {
        const uint32_t w = 2048, h = 256;
        const auto px = MakeRgba( w, h );
        const auto path = tmp.filePath( "hdr16.png" );
        WritePng( path.c_str(), px, w, h, 16, false );

        TaskDispatch td( 3, "testpng" );

        auto okLoader = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral, &td );
        REQUIRE( okLoader );
        RecordingSink okSink( true );
        REQUIRE( okLoader->LoadChunksHdr( okSink, Colorspace::BT709 ) );
        CHECK( Sum( okSink.m_counts ) == h );

        RecordingSink okRef( true );
        auto refLoader = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral, nullptr );
        REQUIRE( refLoader );
        REQUIRE( refLoader->LoadChunksHdr( okRef, Colorspace::BT709 ) );
        CHECK( okSink.m_pixels == okRef.m_pixels );

        std::vector<uint8_t> full;
        {
            auto* f = fopen( path.c_str(), "rb" );
            REQUIRE( f );
            uint8_t buf[65536];
            size_t n;
            while( ( n = fread( buf, 1, sizeof buf, f ) ) > 0 ) full.insert( full.end(), buf, buf + n );
            fclose( f );
        }
        REQUIRE( full.size() > 4096 );

        for( int i = 0; i < 64; i++ )
        {
            const size_t cut = full.size() / 3 + ( full.size() * (size_t)i ) / 300;
            const auto tpath = tmp.filePath( "trunc.png" );
            auto* f = fopen( tpath.c_str(), "wb" );
            REQUIRE( f );
            fwrite( full.data(), 1, cut, f );
            fclose( f );
            auto loader = GetImageLoader( tpath.c_str(), ToneMap::Operator::PbrNeutral, &td );
            REQUIRE( loader );
            RecordingSink sink( true );
            CHECK( loader->LoadChunksHdr( sink, Colorspace::BT709 ) == false );
            CHECK( sink.m_finishes == 0 );
            CHECK( sink.m_aborts == 1 );
        }
    }

    SECTION( "accumulate sink declines zero and wrapping dimensions" )
    {
        BitmapAccumSink accum;
        CHECK( accum.Begin( 0, 16, Colorspace::BT709, 0, false ) == false );
        CHECK( accum.Begin( 16, 0, Colorspace::BT709, 0, false ) == false );
        CHECK( accum.Begin( 0x80000000u, 0x80000000u, Colorspace::BT709, 0, false ) == false );
        CHECK( accum.Begin( 0x80000000u, 0x80000000u, Colorspace::BT709, 0, true ) == false );
        accum.Abort();
    }

    SECTION( "declining sink surfaces as chunkBuf-mode failure" )
    {
        const uint32_t w = 32, h = 16;
        const auto px = MakeRgba( w, h );
        const auto path = tmp.filePath( "d.png" );
        WritePng( path.c_str(), px, w, h, 8, false );
        auto loader = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral );
        REQUIRE( loader );
        RecordingSink sink( false, true );
        CHECK( loader->LoadChunks( sink ) == false );
        CHECK( sink.m_finishes == 0 );
    }
}

TEST_CASE( "RowSink output matches whole-frame decode", "[rowsink][parity]" )
{
    TempDir tmp = TempDir::create();
    SECTION( "PNG SDR bytes equal independent libpng decode; interlaced matches" )
    {
        const uint32_t w = 71, h = 53;
        const auto px = MakeRgba( w, h );
        const auto path = tmp.filePath( "p.png" );
        WritePng( path.c_str(), px, w, h, 8, false );
        auto loader = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral );
        REQUIRE( loader );
        RecordingSink sink( false );
        REQUIRE( loader->LoadChunks( sink ) );
        CHECK( sink.m_pixels == px );
        auto loader2 = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral );
        REQUIRE( loader2 );
        auto full = loader2->Load();
        REQUIRE( full );
        CHECK( memcmp( full->Data(), px.data(), px.size() ) == 0 );
        const auto ipath = tmp.filePath( "pi.png" );
        WritePng( ipath.c_str(), px, w, h, 8, true );
        auto iloader = GetImageLoader( ipath.c_str(), ToneMap::Operator::PbrNeutral );
        REQUIRE( iloader );
        RecordingSink isink( false );
        REQUIRE( iloader->LoadChunks( isink ) );
        CHECK( isink.m_pixels == px );
    }
    SECTION( "PNG 16-bit strips exactly to the 8-bit fixture" )
    {
        const uint32_t w = 40, h = 90;
        const auto px = MakeRgba( w, h );
        const auto path = tmp.filePath( "16.png" );
        WritePng( path.c_str(), px, w, h, 16, false );
        auto loader = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral );
        REQUIRE( loader );
        auto bmp = loader->Load();
        REQUIRE( bmp );
        CHECK( memcmp( bmp->Data(), px.data(), px.size() ) == 0 );
    }
    SECTION( "PNG interlaced 16-bit HDR equals non-interlaced decode under task dispatch" )
    {
        const uint32_t w = 320, h = 96;
        const auto px = MakeRgba( w, h );
        const auto ipath = tmp.filePath( "i16.png" );
        const auto npath = tmp.filePath( "n16.png" );
        WritePng( ipath.c_str(), px, w, h, 16, true );
        WritePng( npath.c_str(), px, w, h, 16, false );
        TaskDispatch td( 3, "ti16" );
        auto iloader = GetImageLoader( ipath.c_str(), ToneMap::Operator::PbrNeutral, &td );
        REQUIRE( iloader );
        REQUIRE( iloader->IsHdr() );
        RecordingSink isink( true );
        REQUIRE( iloader->LoadChunksHdr( isink, Colorspace::BT709 ) );
        CHECK( Sum( isink.m_counts ) == h );
        auto nloader = GetImageLoader( npath.c_str(), ToneMap::Operator::PbrNeutral, &td );
        REQUIRE( nloader );
        RecordingSink nsink( true );
        REQUIRE( nloader->LoadChunksHdr( nsink, Colorspace::BT709 ) );
        CHECK( isink.m_pixels == nsink.m_pixels );
    }

    SECTION( "TIFF gray, inverted gray and RGBA8 streams expand to exact RGB bytes" )
    {
        const uint32_t w = 64, h = 5000;
        const auto px = MakeRgba( w, h );
        const auto gpath = tmp.filePath( "g.tif" );
        const auto wpath = tmp.filePath( "w.tif" );
        const auto apath = tmp.filePath( "a.tif" );
        WriteTiff( gpath.c_str(), px, w, h, false, 1 );
        WriteTiff( wpath.c_str(), px, w, h, false, 1, true );
        WriteTiff( apath.c_str(), px, w, h, false, 4 );
        for( int kind = 0; kind < 3; kind++ )
        {
            const char* p = kind == 0 ? gpath.c_str() : kind == 1 ? wpath.c_str() : apath.c_str();
            auto loader = GetImageLoader( p, ToneMap::Operator::PbrNeutral );
            REQUIRE( loader );
            RecordingSink sink( false );
            REQUIRE( loader->LoadChunks( sink ) );
            CHECK( sink.m_counts.size() > 1 );
            std::vector<uint8_t> want;
            want.reserve( (size_t)w * h * 4 );
            for( size_t i = 0; i < (size_t)w * h; i++ )
            {
                const uint8_t v = px[i * 4];
                if( kind == 1 ) { const uint8_t n = (uint8_t)( 255 - v ); want.insert( want.end(), { n, n, n, 0xFF } ); }
                else if( kind == 2 ) want.insert( want.end(), { px[i * 4], px[i * 4 + 1], px[i * 4 + 2], px[i * 4 + 3] } );
                else want.insert( want.end(), { v, v, v, 0xFF } );
            }
            CHECK( sink.m_pixels == want );
        }
    }

    SECTION( "PNG with embedded ICC profile transforms identically under task dispatch" )
    {
        const uint32_t w = 1024, h = 600;
        const auto px = MakeRgba( w, h );
        const auto icc = SaveSrgbProfile();
        const auto path = tmp.filePath( "icc.png" );
        WritePng( path.c_str(), px, w, h, 8, false, 0, &icc );
        TaskDispatch td( 3, "ticcp" );
        auto loader = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral, &td );
        REQUIRE( loader );
        RecordingSink sink( false );
        REQUIRE( loader->LoadChunks( sink ) );
        CHECK( sink.m_counts.size() > 1 );
        auto refLoader = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral, nullptr );
        REQUIRE( refLoader );
        RecordingSink ref( false );
        REQUIRE( refLoader->LoadChunks( ref ) );
        CHECK( sink.m_pixels == ref.m_pixels );
    }

    SECTION( "PNG trailer garbage after IEND does not corrupt the decoded image" )
    {
        const uint32_t w = 256, h = 200;
        const auto px = MakeRgba( w, h );
        const auto jpath = tmp.filePath( "junk.png" );
        const auto cpath = tmp.filePath( "clean.png" );
        WritePng( jpath.c_str(), px, w, h, 16, false );
        WritePng( cpath.c_str(), px, w, h, 16, false );
        auto* f = fopen( jpath.c_str(), "ab" );
        REQUIRE( f );
        fwrite( "JUNKJUNK\0\1junk", 1, 14, f );
        fclose( f );
        auto jloader = GetImageLoader( jpath.c_str(), ToneMap::Operator::PbrNeutral );
        REQUIRE( jloader );
        RecordingSink jsink( true );
        REQUIRE( jloader->LoadChunksHdr( jsink, Colorspace::BT709 ) );
        auto cloader = GetImageLoader( cpath.c_str(), ToneMap::Operator::PbrNeutral );
        REQUIRE( cloader );
        RecordingSink csink( true );
        REQUIRE( cloader->LoadChunksHdr( csink, Colorspace::BT709 ) );
        CHECK( jsink.m_pixels == csink.m_pixels );
    }

    SECTION( "progressive JPEG Load returns the same pixels as the chunks fallback" )
    {
        const uint32_t w = 257, h = 391;
        const auto pxg = MakeRgba( w, h );
        std::vector<uint8_t> rgb( (size_t)w * h * 3 );
        for( size_t i = 0; i < (size_t)w * h; i++ ) for( int c = 0; c < 3; c++ ) rgb[i * 3 + c] = pxg[i * 4 + c];
        const auto path = tmp.filePath( "pp.jpg" );
        WriteJpeg( path.c_str(), rgb, w, h, false, true );
        auto loaderA = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral );
        REQUIRE( loaderA );
        auto direct = loaderA->Load();
        REQUIRE( direct );
        auto loaderB = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral );
        REQUIRE( loaderB );
        BitmapAccumSink acc;
        REQUIRE( loaderB->LoadChunks( acc ) );
        auto accum = acc.TakeBitmap();
        REQUIRE( accum );
        CHECK( direct->Width() == accum->Width() );
        CHECK( direct->Height() == accum->Height() );
        CHECK( std::vector<uint8_t>( direct->Data(), direct->Data() + (size_t)w * h * 4 )
               == std::vector<uint8_t>( accum->Data(), accum->Data() + (size_t)w * h * 4 ) );
    }

    SECTION( "non-streamable TIFF Load returns the same pixels as the chunks fallback" )
    {
        const uint32_t w = 200, h = 130;
        const auto px = MakeRgba( w, h );
        const auto path = tmp.filePath( "y.tif" );
        {
            auto* t = TIFFOpen( path.c_str(), "w" );
            REQUIRE( t );
            TIFFSetField( t, TIFFTAG_IMAGEWIDTH, w );
            TIFFSetField( t, TIFFTAG_IMAGELENGTH, h );
            TIFFSetField( t, TIFFTAG_BITSPERSAMPLE, 8 );
            TIFFSetField( t, TIFFTAG_SAMPLESPERPIXEL, 3 );
            TIFFSetField( t, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_YCBCR );
            TIFFSetField( t, TIFFTAG_COMPRESSION, COMPRESSION_LZW );
            TIFFSetField( t, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG );
            TIFFSetField( t, TIFFTAG_ROWSPERSTRIP, 16 );
            TIFFSetField( t, TIFFTAG_YCBCRSUBSAMPLING, 2, 1 );
            for( uint32_t y = 0; y < h; y++ )
            {
                std::vector<uint8_t> row( (size_t)w * 3 );
                for( uint32_t x = 0; x < w; x++ )
                {
                        for( int c = 0; c < 3; c++ ) row[x * 3 + c] = px[((size_t)y * w + x) * 4 + c];
                }
                REQUIRE( TIFFWriteScanline( t, row.data(), y, 0 ) >= 0 );
            }
            TIFFClose( t );
        }
        auto loaderA = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral );
        REQUIRE( loaderA );
        auto direct = loaderA->Load();
        REQUIRE( direct );
        auto loaderB = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral );
        REQUIRE( loaderB );
        BitmapAccumSink acc;
        REQUIRE( loaderB->LoadChunks( acc ) );
        auto accum = acc.TakeBitmap();
        REQUIRE( accum );
        CHECK( std::vector<uint8_t>( direct->Data(), direct->Data() + (size_t)w * h * 4 )
               == std::vector<uint8_t>( accum->Data(), accum->Data() + (size_t)w * h * 4 ) );
    }

    SECTION( "JPEG chunks equal whole-frame Load" )
    {
        const uint32_t w = 150, h = 300;
        const auto px = MakeRgba( w, h );
        std::vector<uint8_t> rgb( (size_t)w * h * 3 );
        for( size_t i = 0; i < (size_t)w * h; i++ ) for( int c = 0; c < 3; c++ ) rgb[i * 3 + c] = px[i * 4 + c];
        const auto path = tmp.filePath( "j.jpg" );
        WriteJpeg( path.c_str(), rgb, w, h, true );
        auto loader = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral );
        REQUIRE( loader );
        RecordingSink sink( false );
        REQUIRE( loader->LoadChunks( sink ) );
        auto loader2 = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral );
        REQUIRE( loader2 );
        auto full = loader2->Load();
        REQUIRE( full );
        CHECK( sink.m_pixels == std::vector<uint8_t>( full->Data(), full->Data() + (size_t)w * h * 4 ) );
        bool opaque = true;
        for( size_t i = 3; i < sink.m_pixels.size(); i += 4 ) opaque &= sink.m_pixels[i] == 0xFF;
        CHECK( opaque );
    }
    SECTION( "JPEG restart-marker chunks equal sequential decode" )
    {
        struct Case
        {
            uint32_t w, h;
            bool subsample;
            uint32_t restartRows;
            bool rgbComponentIds;
            bool adobeMarker;
            uint32_t lumaSamp;
            const char* name;
        };
        const Case cases[] = {
            { 512, 600, false, 1, false, false, 0, "rm444.jpg" },
            { 512, 600, false, 2, false, false, 0, "rm444_r2.jpg" },
            { 514, 603, true, 1, false, false, 0, "rm420.jpg" },
            { 514, 603, true, 2, false, false, 0, "rm420_r2.jpg" },
            { 512, 7000, true, 1, false, false, 0, "rm420_multiwave.jpg" },
            { 512, 600, false, 1, true, false, 0, "rm444_rgbids.jpg" },
            { 512, 600, false, 1, true, true, 0, "rm444_adobe.jpg" },
            { 512, 600, false, 1, false, false, 0x21, "rm422.jpg" },
            { 512, 600, false, 1, false, false, 0x12, "rm440.jpg" }
        };
        TaskDispatch td( 3, "tjband" );
        td.WaitInit();
        for( const auto& c : cases )
        {
            const auto px = MakeRgba( c.w, c.h );
            std::vector<uint8_t> rgb( (size_t)c.w * c.h * 3 );
            for( size_t j = 0; j < (size_t)c.w * c.h; j++ ) for( int ch = 0; ch < 3; ch++ ) rgb[j * 3 + ch] = px[j * 4 + ch];
            const auto path = tmp.filePath( c.name );
            WriteJpeg( path.c_str(), rgb, c.w, c.h, c.subsample, false, nullptr, c.restartRows, c.rgbComponentIds,
                       c.lumaSamp, c.adobeMarker );
            auto loader = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral, &td );
            REQUIRE( loader );
            RecordingSink sink( false );
            std::string output;
            {
                LogLevelScope logScope( LogLevel::Debug );
                OutputCapture capture;
                REQUIRE( loader->LoadChunks( sink ) );
                output = stripAnsi( capture.getOutput() );
            }
            const bool expectBand = HasJpegColorspaceExtensions() && !( c.rgbComponentIds && !c.adobeMarker );
            if( expectBand )
            {
                CHECK( output.find( "JPEG: parallel band decode enabled" ) != std::string::npos );
            }
            else
            {
                CHECK( output.find( "JPEG: parallel band decode enabled" ) == std::string::npos );
            }
            CHECK( Sum( sink.m_counts ) == c.h );
            auto refLoader = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral, nullptr );
            REQUIRE( refLoader );
            auto full = refLoader->Load();
            REQUIRE( full );
            CHECK( sink.m_pixels == std::vector<uint8_t>( full->Data(), full->Data() + (size_t)c.w * c.h * 4 ) );
        }
    }
    SECTION( "JPEG restart-marker HDR chunks equal sequential decode" )
    {
        const uint32_t w = 512, h = 5000;
        const auto px = MakeRgba( w, h );
        std::vector<uint8_t> rgb( (size_t)w * h * 3 );
        for( size_t i = 0; i < (size_t)w * h; i++ ) for( int c = 0; c < 3; c++ ) rgb[i * 3 + c] = px[i * 4 + c];
        const auto icc = SaveSrgbProfile();
        const auto path = tmp.filePath( "rm_hdr.jpg" );
        WriteJpeg( path.c_str(), rgb, w, h, true, false, &icc, 1 );
        TaskDispatch td( 3, "tjbandhdr" );
        td.WaitInit();
        auto loader = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral, &td );
        REQUIRE( loader );
        REQUIRE( loader->IsHdr() );
        RecordingSink sink( true );
        std::string output;
        {
            LogLevelScope logScope( LogLevel::Debug );
            OutputCapture capture;
            REQUIRE( loader->LoadChunksHdr( sink, Colorspace::BT2020 ) );
            output = stripAnsi( capture.getOutput() );
        }
        if( HasJpegColorspaceExtensions() )
        {
            CHECK( output.find( "JPEG: parallel band decode enabled" ) != std::string::npos );
        }
        CHECK( Sum( sink.m_counts ) == h );
        auto refLoader = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral, nullptr );
        REQUIRE( refLoader );
        auto full = refLoader->LoadHdr( Colorspace::BT2020 );
        REQUIRE( full );
        CHECK( sink.m_pixels == std::vector<uint8_t>( (const uint8_t*)full->Data(), (const uint8_t*)full->Data() + sink.m_pixels.size() ) );
    }
    SECTION( "ISO gain-map restart-marker chunks equal sequential decode" )
    {
        const uint32_t w = 512, h = 600;
        const auto px = MakeRgba( w, h );
        std::vector<uint8_t> rgb( (size_t)w * h * 3 );
        for( size_t i = 0; i < (size_t)w * h; i++ ) for( int c = 0; c < 3; c++ ) rgb[i * 3 + c] = px[i * 4 + c];
        std::vector<uint8_t> gray( (size_t)w * h );
        for( uint32_t y = 0; y < h; y++ )
        {
            for( uint32_t x = 0; x < w; x++ ) gray[(size_t)y * w + x] = (uint8_t)( ( x * 7 + y * 13 + ( x ^ y ) ) & 0xFF );
        }
        std::vector<uint8_t> rgbGm( (size_t)w * h * 3 );
        for( uint32_t y = 0; y < h; y++ )
        {
            for( uint32_t x = 0; x < w; x++ )
            {
                for( int c = 0; c < 3; c++ ) rgbGm[((size_t)y * w + x) * 3 + c] = (uint8_t)( ( x * 9 + y * 17 + c * 61 ) & 0xFF );
            }
        }
        const auto icc = SaveSrgbProfile();
        const auto grayPath = tmp.filePath( "rm_gm_gray.jpg" );
        const auto rgbPath = tmp.filePath( "rm_gm_rgb.jpg" );
        const auto rgbAsyncPath = tmp.filePath( "rm_gm_rgb_async.jpg" );
        WriteIsoGainMapJpeg( grayPath.c_str(), rgb, w, h, true, gray, w, h, 1, false, nullptr, 1 );
        WriteIsoGainMapJpeg( rgbPath.c_str(), rgb, w, h, true, rgbGm, w, h, 3, true, &icc, 1 );
        WriteIsoGainMapJpeg( rgbAsyncPath.c_str(), rgb, w, h, true, rgbGm, w, h, 3, false, &icc, 1 );
        TaskDispatch td( 3, "tjbandgm", 2 );
        td.WaitInit();
        for( int kind = 0; kind < 3; kind++ )
        {
            const char* path = kind == 0 ? grayPath.c_str() : kind == 1 ? rgbPath.c_str() : rgbAsyncPath.c_str();
            auto loader = GetImageLoader( path, ToneMap::Operator::PbrNeutral, &td );
            REQUIRE( loader );
            REQUIRE( loader->IsHdr() );
            RecordingSink sink( true );
            std::string output;
            {
                LogLevelScope logScope( LogLevel::Debug );
                OutputCapture capture;
                REQUIRE( loader->LoadChunksHdr( sink, Colorspace::BT2020 ) );
                output = stripAnsi( capture.getOutput() );
            }
            if( HasJpegColorspaceExtensions() )
            {
                CHECK( output.find( "JPEG: parallel band decode enabled" ) != std::string::npos );
                if( kind != 1 )
                {
                    CHECK( output.find( "rows per band, gain map" ) != std::string::npos );
                }
            }
            CHECK( Sum( sink.m_counts ) == h );
            auto refLoader = GetImageLoader( path, ToneMap::Operator::PbrNeutral, nullptr );
            REQUIRE( refLoader );
            auto full = refLoader->LoadHdr( Colorspace::BT2020 );
            REQUIRE( full );
            CHECK( sink.m_pixels == std::vector<uint8_t>( (const uint8_t*)full->Data(), (const uint8_t*)full->Data() + sink.m_pixels.size() ) );
        }
    }
    SECTION( "ISO gain-map trailing restart marker enables parallel decode" )
    {
        const uint32_t w = 512, h = 600;
        const auto px = MakeRgba( w, h );
        std::vector<uint8_t> rgb( (size_t)w * h * 3 );
        for( size_t i = 0; i < (size_t)w * h; i++ ) for( int c = 0; c < 3; c++ ) rgb[i * 3 + c] = px[i * 4 + c];
        std::vector<uint8_t> gray( (size_t)w * h );
        for( uint32_t y = 0; y < h; y++ )
        {
            for( uint32_t x = 0; x < w; x++ ) gray[(size_t)y * w + x] = (uint8_t)( ( x * 7 + y * 13 + ( x ^ y ) ) & 0xFF );
        }
        const auto path = tmp.filePath( "rm_gm_trailing.jpg" );
        WriteIsoGainMapJpeg( path.c_str(), rgb, w, h, true, gray, w, h, 1, false, nullptr, 1 );
        auto bytes = ReadFileBytes( path.c_str() );
        size_t gainStart = 0;
        for( size_t i = bytes.size(); i >= 2; i-- )
        {
            if( bytes[i - 2] == 0xFF && bytes[i - 1] == 0xD8 )
            {
                gainStart = i - 2;
                break;
            }
        }
        REQUIRE( gainStart != 0 );
        const size_t gainScanStart = FindScanStart( bytes, gainStart );
        REQUIRE( bytes.size() >= 2 );
        REQUIRE( bytes[bytes.size() - 2] == 0xFF );
        REQUIRE( bytes[bytes.size() - 1] == 0xD9 );
        size_t rstCount = 0;
        for( size_t i = gainScanStart; i + 1 < bytes.size() - 2; i++ )
        {
            if( bytes[i] == 0xFF && bytes[i + 1] >= 0xD0 && bytes[i + 1] <= 0xD7 ) rstCount++;
        }
        const uint8_t trailing[2] = { 0xFF, (uint8_t)( 0xD0 + ( rstCount & 7 ) ) };
        bytes.insert( bytes.end() - 2, trailing, trailing + 2 );
        const auto trailingPath = tmp.filePath( "rm_gm_trailing.jpg" );
        WriteFileBytes( trailingPath.c_str(), bytes );

        TaskDispatch td( 3, "tjbandgmtrailing", 2 );
        td.WaitInit();
        auto loader = GetImageLoader( trailingPath.c_str(), ToneMap::Operator::PbrNeutral, &td );
        REQUIRE( loader );
        REQUIRE( loader->IsHdr() );
        RecordingSink sink( true );
        std::string output;
        {
            LogLevelScope logScope( LogLevel::Debug );
            OutputCapture capture;
            REQUIRE( loader->LoadChunksHdr( sink, Colorspace::BT2020 ) );
            output = stripAnsi( capture.getOutput() );
        }
        CHECK( output.find( "JPEG: parallel band decode enabled" ) != std::string::npos );
        CHECK( output.find( "rows per band, gain map" ) != std::string::npos );
        CHECK( Sum( sink.m_counts ) == h );
        auto refLoader = GetImageLoader( trailingPath.c_str(), ToneMap::Operator::PbrNeutral, nullptr );
        REQUIRE( refLoader );
        auto full = refLoader->LoadHdr( Colorspace::BT2020 );
        REQUIRE( full );
        CHECK( sink.m_pixels == std::vector<uint8_t>( (const uint8_t*)full->Data(), (const uint8_t*)full->Data() + sink.m_pixels.size() ) );
    }
    SECTION( "ISO gain-map grayscale non-unit sampling uses sequential fallback" )
    {
        const uint32_t w = 512, h = 600;
        const auto px = MakeRgba( w, h );
        std::vector<uint8_t> rgb( (size_t)w * h * 3 );
        for( size_t i = 0; i < (size_t)w * h; i++ ) for( int c = 0; c < 3; c++ ) rgb[i * 3 + c] = px[i * 4 + c];
        std::vector<uint8_t> gray( (size_t)w * h );
        for( uint32_t y = 0; y < h; y++ )
        {
            for( uint32_t x = 0; x < w; x++ ) gray[(size_t)y * w + x] = (uint8_t)( ( x * 7 + y * 13 + ( x ^ y ) ) & 0xFF );
        }
        const auto path = tmp.filePath( "rm_gm_gray_nonunit.jpg" );
        WriteIsoGainMapJpeg( path.c_str(), rgb, w, h, true, gray, w, h, 1, false, nullptr, 1, 0x21 );

        TaskDispatch td( 3, "tjgray", 2 );
        td.WaitInit();
        auto loader = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral, &td );
        REQUIRE( loader );
        REQUIRE( loader->IsHdr() );
        RecordingSink sink( true );
        std::string output;
        {
            LogLevelScope logScope( LogLevel::Debug );
            OutputCapture capture;
            REQUIRE( loader->LoadChunksHdr( sink, Colorspace::BT2020 ) );
            output = stripAnsi( capture.getOutput() );
        }
        CHECK( output.find( "rows per band, gain map" ) == std::string::npos );

        auto refLoader = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral, nullptr );
        REQUIRE( refLoader );
        auto full = refLoader->LoadHdr( Colorspace::BT2020 );
        REQUIRE( full );
        CHECK( sink.m_pixels == std::vector<uint8_t>( (const uint8_t*)full->Data(),
                                                     (const uint8_t*)full->Data() + sink.m_pixels.size() ) );
    }

    SECTION( "Empty final restart interval uses safe sequential fallback" )
    {
        const uint32_t w = 512, h = 600;
        const auto px = MakeRgba( w, h );
        std::vector<uint8_t> rgb( (size_t)w * h * 3 );
        for( size_t i = 0; i < (size_t)w * h; i++ ) for( int c = 0; c < 3; c++ ) rgb[i * 3 + c] = px[i * 4 + c];
        const auto path = tmp.filePath( "rm_empty_final.jpg" );
        WriteJpeg( path.c_str(), rgb, w, h, true, false, nullptr, 1 );
        auto bytes = ReadFileBytes( path.c_str() );
        REQUIRE( bytes.size() >= 4 );
        const size_t eoi = bytes.size() - 2;
        REQUIRE( ( bytes[eoi] == 0xFF && bytes[eoi + 1] == 0xD9 ) );
        size_t lastRst = 0;
        for( size_t i = 0; i + 1 < eoi; i++ )
        {
            if( bytes[i] == 0xFF && bytes[i + 1] >= 0xD0 && bytes[i + 1] <= 0xD7 ) lastRst = i;
        }
        REQUIRE( lastRst != 0 );
        bytes.erase( bytes.begin() + (ptrdiff_t)( lastRst + 2 ), bytes.begin() + (ptrdiff_t)eoi );

        TaskDispatch td( 3, "tjemptyfinal", 2 );
        td.WaitInit();
        for( int padded = 0; padded < 2; padded++ )
        {
            auto input = bytes;
            if( padded ) input.insert( input.begin() + (ptrdiff_t)( input.size() - 2 ), 0xFF );
            const auto badPath = tmp.filePath( padded ? "rm_empty_final_padded_bad.jpg" : "rm_empty_final_bad.jpg" );
            WriteFileBytes( badPath.c_str(), input );

            auto loader = GetImageLoader( badPath.c_str(), ToneMap::Operator::PbrNeutral, &td );
            REQUIRE( loader );
            RecordingSink sink( false );
            std::string output;
            {
                LogLevelScope logScope( LogLevel::Debug );
                OutputCapture capture;
                REQUIRE( loader->LoadChunks( sink ) );
                output = stripAnsi( capture.getOutput() );
            }
            CHECK( output.find( "JPEG: parallel band decode enabled" ) == std::string::npos );

            auto refLoader = GetImageLoader( badPath.c_str(), ToneMap::Operator::PbrNeutral, nullptr );
            REQUIRE( refLoader );
            auto full = refLoader->Load();
            REQUIRE( full );
            CHECK( sink.m_pixels == std::vector<uint8_t>( (const uint8_t*)full->Data(),
                                                         (const uint8_t*)full->Data() + sink.m_pixels.size() ) );
        }
    }

    SECTION( "Malformed restart-marker JPEG falls back safely" )
    {
        const uint32_t w = 512, h = 600;
        const auto px = MakeRgba( w, h );
        std::vector<uint8_t> rgb( (size_t)w * h * 3 );
        for( size_t i = 0; i < (size_t)w * h; i++ ) for( int c = 0; c < 3; c++ ) rgb[i * 3 + c] = px[i * 4 + c];
        const auto path = tmp.filePath( "rm_corrupt.jpg" );
        const auto badPath = tmp.filePath( "rm_corrupt_bad.jpg" );
        WriteJpeg( path.c_str(), rgb, w, h, true, false, nullptr, 1 );
        auto bytes = ReadFileBytes( path.c_str() );
        size_t rst = 0;
        for( size_t i = 0; i + 1 < bytes.size(); i++ )
        {
            if( bytes[i] == 0xFF && bytes[i + 1] == 0xD0 )
            {
                rst = i;
                break;
            }
        }
        REQUIRE( rst != 0 );
        bytes[rst + 1] = 0xC4;
        WriteFileBytes( badPath.c_str(), bytes );

        TaskDispatch td( 3, "tjbandfail" );
        td.WaitInit();
        auto loader = GetImageLoader( badPath.c_str(), ToneMap::Operator::PbrNeutral, &td );
        REQUIRE( loader );
        RecordingSink sink( false );
        bool loaded = false;
        std::string output;
        {
            LogLevelScope logScope( LogLevel::Debug );
            OutputCapture capture;
            loaded = loader->LoadChunks( sink );
            output = stripAnsi( capture.getOutput() );
        }
        CHECK( output.find( "JPEG: parallel band decode enabled" ) == std::string::npos );
        if( loaded )
        {
            CHECK( Sum( sink.m_counts ) == h );
            auto refLoader = GetImageLoader( badPath.c_str(), ToneMap::Operator::PbrNeutral, nullptr );
            REQUIRE( refLoader );
            auto full = refLoader->Load();
            REQUIRE( full );
            CHECK( sink.m_pixels == std::vector<uint8_t>( full->Data(), full->Data() + sink.m_pixels.size() ) );
        }
        else
        {
            CHECK( sink.m_aborts == 1 );
        }
    }
    if( HasJpegColorspaceExtensions() )
    {
    SECTION( "Truncated-entropy restart-marker JPEG aborts parallel decode" )
    {
        const uint32_t w = 512, h = 600;
        const auto px = MakeRgba( w, h );
        std::vector<uint8_t> rgb( (size_t)w * h * 3 );
        for( size_t i = 0; i < (size_t)w * h; i++ ) for( int c = 0; c < 3; c++ ) rgb[i * 3 + c] = px[i * 4 + c];
        const auto path = tmp.filePath( "rm_extra.jpg" );
        const auto badPath = tmp.filePath( "rm_extra_bad.jpg" );
        WriteJpeg( path.c_str(), rgb, w, h, true, false, nullptr, 1 );
        auto bytes = ReadFileBytes( path.c_str() );
        const size_t scanStart = FindScanStart( bytes, 0 );
        CorruptEntropyBetweenRestartMarkers( bytes, scanStart );
        WriteFileBytes( badPath.c_str(), bytes );

        TaskDispatch td( 3, "tjbandfail" );
        td.WaitInit();
        auto loader = GetImageLoader( badPath.c_str(), ToneMap::Operator::PbrNeutral, &td );
        REQUIRE( loader );
        RecordingSink sink( false );
        std::string output;
        {
            LogLevelScope logScope( LogLevel::Debug );
            OutputCapture capture;
            CHECK_FALSE( loader->LoadChunks( sink ) );
            output = stripAnsi( capture.getOutput() );
        }
        CHECK( output.find( "JPEG: parallel band decode enabled" ) != std::string::npos );
        CHECK( sink.m_aborts == 1 );
    }
    }
    SECTION( "Truncated-entropy gain-map JPEG aborts parallel decode" )
    {
        const uint32_t w = 512, h = 600;
        const auto px = MakeRgba( w, h );
        std::vector<uint8_t> rgb( (size_t)w * h * 3 );
        for( size_t i = 0; i < (size_t)w * h; i++ ) for( int c = 0; c < 3; c++ ) rgb[i * 3 + c] = px[i * 4 + c];
        std::vector<uint8_t> gray( (size_t)w * h );
        for( uint32_t y = 0; y < h; y++ )
        {
            for( uint32_t x = 0; x < w; x++ ) gray[(size_t)y * w + x] = (uint8_t)( ( x * 7 + y * 13 + ( x ^ y ) ) & 0xFF );
        }
        const auto path = tmp.filePath( "rm_gm_extra.jpg" );
        const auto badPath = tmp.filePath( "rm_gm_extra_bad.jpg" );
        WriteIsoGainMapJpeg( path.c_str(), rgb, w, h, true, gray, w, h, 1, false, nullptr, 1 );
        auto bytes = ReadFileBytes( path.c_str() );

        size_t gainStart = 0;
        for( size_t i = bytes.size(); i >= 2; i-- )
        {
            if( bytes[i - 2] == 0xFF && bytes[i - 1] == 0xD8 )
            {
                gainStart = i - 2;
                break;
            }
        }
        REQUIRE( gainStart != 0 );
        const size_t gainScanStart = FindScanStart( bytes, gainStart );
        CorruptEntropyBetweenRestartMarkers( bytes, gainScanStart );
        WriteFileBytes( badPath.c_str(), bytes );

        TaskDispatch td( 3, "tjbandgmfail", 2 );
        td.WaitInit();
        auto loader = GetImageLoader( badPath.c_str(), ToneMap::Operator::PbrNeutral, &td );
        REQUIRE( loader );
        REQUIRE( loader->IsHdr() );
        RecordingSink sink( true );
        std::string output;
        {
            LogLevelScope logScope( LogLevel::Debug );
            OutputCapture capture;
            CHECK_FALSE( loader->LoadChunksHdr( sink, Colorspace::BT2020 ) );
            output = stripAnsi( capture.getOutput() );
        }
        CHECK( output.find( "JPEG: parallel band decode enabled" ) != std::string::npos );
        CHECK( output.find( "rows per band, gain map" ) != std::string::npos );
        CHECK( sink.m_aborts == 1 );
    }
    SECTION( "JPEG ICC chunks and progressive decode keep opaque alpha" )
    {
        const uint32_t w = 512, h = 600;
        const auto px = MakeRgba( w, h );
        std::vector<uint8_t> rgb( (size_t)w * h * 3 );
        for( size_t i = 0; i < (size_t)w * h; i++ ) for( int c = 0; c < 3; c++ ) rgb[i * 3 + c] = px[i * 4 + c];
        const auto icc = SaveSrgbProfile();
        const auto path = tmp.filePath( "icc.jpg" );
        WriteJpeg( path.c_str(), rgb, w, h, true, false, &icc );
        TaskDispatch td( 3, "tjicc" );
        auto loader = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral, &td );
        REQUIRE( loader );
        REQUIRE( loader->IsHdr() );
        RecordingSink sink( false );
        REQUIRE( loader->LoadChunks( sink ) );
        CHECK( sink.m_counts.size() == 2 );
        CHECK( sink.m_counts[0] == 512 );
        CHECK( sink.m_counts[1] == 88 );
        CHECK( Sum( sink.m_counts ) == h );
        auto refLoader = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral, nullptr );
        REQUIRE( refLoader );
        RecordingSink ref( false );
        REQUIRE( refLoader->LoadChunks( ref ) );
        CHECK( sink.m_pixels == ref.m_pixels );
        bool opaque = true;
        for( size_t i = 3; i < sink.m_pixels.size(); i += 4 ) opaque &= sink.m_pixels[i] == 0xFF;
        CHECK( opaque );

        const auto progPath = tmp.filePath( "iccprog.jpg" );
        WriteJpeg( progPath.c_str(), rgb, w, h, true, true, &icc );
        auto progLoader = GetImageLoader( progPath.c_str(), ToneMap::Operator::PbrNeutral );
        REQUIRE( progLoader );
        REQUIRE( progLoader->IsHdr() );
        RecordingSink progSink( false );
        REQUIRE( progLoader->LoadChunks( progSink ) );
        CHECK( progSink.m_counts.size() == 1 );
        CHECK( Sum( progSink.m_counts ) == h );
        bool progOpaque = true;
        for( size_t i = 3; i < progSink.m_pixels.size(); i += 4 ) progOpaque &= progSink.m_pixels[i] == 0xFF;
        CHECK( progOpaque );
    }
    SECTION( "JPEG ICC HDR chunks equal whole-frame LoadHdr" )
    {
        const uint32_t w = 512, h = 5000;
        const auto px = MakeRgba( w, h );
        std::vector<uint8_t> rgb( (size_t)w * h * 3 );
        for( size_t i = 0; i < (size_t)w * h; i++ ) for( int c = 0; c < 3; c++ ) rgb[i * 3 + c] = px[i * 4 + c];
        const auto icc = SaveSrgbProfile();
        const auto path = tmp.filePath( "icc_hdr.jpg" );
        WriteJpeg( path.c_str(), rgb, w, h, true, false, &icc );
        TaskDispatch td( 3, "tjhdrp" );
        auto loader = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral, &td );
        REQUIRE( loader );
        REQUIRE( loader->IsHdr() );
        RecordingSink sink( true );
        REQUIRE( loader->LoadChunksHdr( sink, Colorspace::BT2020 ) );
        CHECK( sink.m_counts.size() == 2 );
        CHECK( sink.m_counts[0] == 4096 );
        CHECK( sink.m_counts[1] == 904 );
        auto fullLoader = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral, nullptr );
        REQUIRE( fullLoader );
        auto full = fullLoader->LoadHdr( Colorspace::BT2020 );
        REQUIRE( full );
        CHECK( full->Width() == w );
        CHECK( full->Height() == h );
        CHECK( full->GetColorspace() == Colorspace::BT2020 );
        CHECK( sink.m_pixels == std::vector<uint8_t>( (const uint8_t*)full->Data(), (const uint8_t*)full->Data() + sink.m_pixels.size() ) );
        bool opaque = true;
        for( size_t p = 0; p < (size_t)w * h; p++ )
        {
            uint16_t alpha = 0;
            memcpy( &alpha, sink.m_pixels.data() + p * 8 + 6, 2 );
            opaque &= alpha == 0x3C00;
        }
        CHECK( opaque );

        const uint32_t pw = 512, ph = 384;
        const auto ppx = MakeRgba( pw, ph );
        std::vector<uint8_t> prgb( (size_t)pw * ph * 3 );
        for( size_t i = 0; i < (size_t)pw * ph; i++ ) for( int c = 0; c < 3; c++ ) prgb[i * 3 + c] = ppx[i * 4 + c];
        const auto progPath = tmp.filePath( "icc_hdr_prog.jpg" );
        WriteJpeg( progPath.c_str(), prgb, pw, ph, true, true, &icc );
        auto progLoader = GetImageLoader( progPath.c_str(), ToneMap::Operator::PbrNeutral, nullptr );
        REQUIRE( progLoader );
        REQUIRE( progLoader->IsHdr() );
        RecordingSink progSink( true );
        REQUIRE( progLoader->LoadChunksHdr( progSink, Colorspace::BT2020 ) );
        CHECK( progSink.m_counts.size() == 1 );
        auto progFullLoader = GetImageLoader( progPath.c_str(), ToneMap::Operator::PbrNeutral, nullptr );
        REQUIRE( progFullLoader );
        auto progFull = progFullLoader->LoadHdr( Colorspace::BT2020 );
        REQUIRE( progFull );
        CHECK( progSink.m_pixels == std::vector<uint8_t>( (const uint8_t*)progFull->Data(), (const uint8_t*)progFull->Data() + progSink.m_pixels.size() ) );
    }
    SECTION( "ISO gain-map JPEG chunks equal whole-frame LoadHdr" )
    {
        const uint32_t bw = 512, bh = 5000, gmW = 256, gmH = 2500;
        const auto px = MakeRgba( bw, bh );
        std::vector<uint8_t> rgb( (size_t)bw * bh * 3 );
        for( size_t i = 0; i < (size_t)bw * bh; i++ ) for( int c = 0; c < 3; c++ ) rgb[i * 3 + c] = px[i * 4 + c];
        std::vector<uint8_t> gray( (size_t)gmW * gmH );
        for( uint32_t y = 0; y < gmH; y++ )
        {
            for( uint32_t x = 0; x < gmW; x++ ) gray[(size_t)y * gmW + x] = (uint8_t)( ( x * 7 + y * 13 + ( x ^ y ) ) & 0xFF );
        }
        std::vector<uint8_t> rgbGm( (size_t)gmW * gmH * 3 );
        for( uint32_t y = 0; y < gmH; y++ )
        {
            for( uint32_t x = 0; x < gmW; x++ )
            {
                for( int c = 0; c < 3; c++ ) rgbGm[((size_t)y * gmW + x) * 3 + c] = (uint8_t)( ( x * 9 + y * 17 + c * 61 ) & 0xFF );
            }
        }
        const auto icc = SaveSrgbProfile();
        const auto grayPath = tmp.filePath( "gm_gray.jpg" );
        const auto rgbPath = tmp.filePath( "gm_rgbal.jpg" );
        WriteIsoGainMapJpeg( grayPath.c_str(), rgb, bw, bh, true, gray, gmW, gmH, 1, false, nullptr );
        WriteIsoGainMapJpeg( rgbPath.c_str(), rgb, bw, bh, true, rgbGm, gmW, gmH, 3, true, &icc );
        TaskDispatch td( 3, "tjgm", 2 );
        for( int kind = 0; kind < 2; kind++ )
        {
            const char* path = kind == 0 ? grayPath.c_str() : rgbPath.c_str();
            const uint32_t crc = kind == 0 ? 0xdf300df2u : 0x09d48b8du;
            auto loader = GetImageLoader( path, ToneMap::Operator::PbrNeutral, &td );
            REQUIRE( loader );
            REQUIRE( loader->IsHdr() );
            RecordingSink sink( true );
            REQUIRE( loader->LoadChunksHdr( sink, Colorspace::BT2020 ) );
            CHECK( sink.m_counts.size() == 2 );
            CHECK( sink.m_counts[0] == 4096 );
            CHECK( sink.m_counts[1] == 904 );
            CHECK( Sum( sink.m_counts ) == bh );
            CHECK( Crc32( sink.m_pixels ) == crc );
            auto fullLoader = GetImageLoader( path, ToneMap::Operator::PbrNeutral, nullptr );
            REQUIRE( fullLoader );
            auto full = fullLoader->LoadHdr( Colorspace::BT2020 );
            REQUIRE( full );
            CHECK( full->Width() == bw );
            CHECK( full->Height() == bh );
            CHECK( sink.m_pixels == std::vector<uint8_t>( (const uint8_t*)full->Data(), (const uint8_t*)full->Data() + sink.m_pixels.size() ) );
        }
    }
    SECTION( "EXR fast-path chunks equal raw scanline read" )
    {
        const uint32_t w = 64, h = 100;
        const auto px = MakeHalf( w, h );
        const auto path = tmp.filePath( "e.exr" );
        WriteExr( path.c_str(), px, w, h, false );
        auto loader = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral );
        REQUIRE( loader );
        RecordingSink sink( true );
        REQUIRE( loader->LoadChunksHdr( sink, Colorspace::BT709 ) );
        auto expected = reinterpret_cast<const uint8_t*>( px.data() );
        std::vector<uint8_t> want( expected, expected + px.size() * 2 );
        for( size_t p = 0; p < (size_t)w * h; p++ )
        {
            const half_float::half one( 1.0f );
            memcpy( &want[p * 8 + 6], &one, 2 );
        }
        CHECK( sink.m_pixels == want );
    }
    SECTION( "EXR chromaticities path chunks equal whole-frame LoadHdr" )
    {
        const uint32_t w = 40, h = 70;
        const auto px = MakeHalf( w, h );
        const auto path = tmp.filePath( "c.exr" );
        WriteExr( path.c_str(), px, w, h, true );
        auto loader = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral );
        REQUIRE( loader );
        RecordingSink sink( true );
        REQUIRE( loader->LoadChunksHdr( sink, Colorspace::BT2020 ) );
        auto other = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral );
        auto full = other->LoadHdr( Colorspace::BT2020 );
        REQUIRE( full );
        CHECK( sink.m_pixels == std::vector<uint8_t>( (const uint8_t*)full->Data(), (const uint8_t*)full->Data() + sink.m_pixels.size() ) );
        CHECK( sink.m_colorspace == Colorspace::BT2020 );
    }
    SECTION( "TIFF strip chunks equal independent scanline packing" )
    {
        const uint32_t w = 33, h = 200;
        const auto px = MakeRgba( w, h );
        const auto path = tmp.filePath( "p.tif" );
        WriteTiff( path.c_str(), px, w, h, false );
        auto loader = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral );
        REQUIRE( loader );
        RecordingSink sink( false );
        REQUIRE( loader->LoadChunks( sink ) );
        std::vector<uint8_t> want( (size_t)w * h * 4 );
        for( size_t i = 0; i < (size_t)w * h; i++ )
        {
            for( int c = 0; c < 3; c++ ) want[i * 4 + c] = px[i * 4 + c];
            want[i * 4 + 3] = 0xFF;
        }
        CHECK( sink.m_pixels == want );
    }
}


TEST_CASE( "Streaming decode matches pre-streaming golden digests", "[rowsink][golden]" )
{
    TempDir tmp = TempDir::create();
    const auto packRgb = []( const std::vector<uint8_t>& px, uint32_t w, uint32_t h )
    {
        std::vector<uint8_t> rgb( (size_t)w * h * 3 );
        for( size_t i = 0; i < (size_t)w * h; i++ )
        {
                for( int c = 0; c < 3; c++ ) rgb[i * 3 + c] = px[i * 4 + c];
        }
        return rgb;
    };

    SECTION( "png sdr 1024x600" )
    {
        const auto px = MakeRgba( 1024, 600 );
        const auto path = tmp.filePath( "g1.png" );
        WritePng( path.c_str(), px, 1024, 600, 8, false );
        auto loader = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral );
        REQUIRE( loader );
        RecordingSink sink( false );
        REQUIRE( loader->LoadChunks( sink ) );
        CHECK( sink.m_counts.size() == 3 );
        CHECK( Crc32( sink.m_pixels ) == 0xd85ef358u );
    }
    SECTION( "png interlaced 1024x600" )
    {
        const auto px = MakeRgba( 1024, 600 );
        const auto path = tmp.filePath( "g2.png" );
        WritePng( path.c_str(), px, 1024, 600, 8, true );
        auto loader = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral );
        REQUIRE( loader );
        RecordingSink sink( false );
        REQUIRE( loader->LoadChunks( sink ) );
        CHECK( sink.m_counts.size() == 3 );
        CHECK( Crc32( sink.m_pixels ) == 0xd85ef358u );
    }
    SECTION( "png 16-bit hdr 1024x600" )
    {
        const auto px = MakeRgba( 1024, 600 );
        const auto path = tmp.filePath( "g3.png" );
        WritePng( path.c_str(), px, 1024, 600, 16, false );
        auto loader = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral );
        REQUIRE( loader );
        RecordingSink sink( true );
        REQUIRE( loader->LoadChunksHdr( sink, Colorspace::BT709 ) );
        CHECK( sink.m_counts.size() == 10 );
        CHECK( Crc32( sink.m_pixels ) == 0x0d9d6605u );
    }
    SECTION( "tiff strip 1024x300" )
    {
        const auto px = MakeRgba( 1024, 300 );
        const auto path = tmp.filePath( "g4.tif" );
        WriteTiff( path.c_str(), px, 1024, 300, false );
        auto loader = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral );
        REQUIRE( loader );
        RecordingSink sink( false );
        REQUIRE( loader->LoadChunks( sink ) );
        CHECK( sink.m_counts.size() == 2 );
        CHECK( Crc32( sink.m_pixels ) == 0x00b53a77u );
    }
    SECTION( "jpeg 4:4:4 512x600" )
    {
        const auto rgb = packRgb( MakeRgba( 512, 600 ), 512, 600 );
        const auto path = tmp.filePath( "g5.jpg" );
        WriteJpeg( path.c_str(), rgb, 512, 600, false );
        auto loader = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral );
        REQUIRE( loader );
        RecordingSink sink( false );
        REQUIRE( loader->LoadChunks( sink ) );
        CHECK( Sum( sink.m_counts ) == 600 );
        CHECK( Crc32( sink.m_pixels ) == 0x09a25600u );
    }
    SECTION( "jpeg 4:2:0 512x600" )
    {
        const auto rgb = packRgb( MakeRgba( 512, 600 ), 512, 600 );
        const auto path = tmp.filePath( "g6.jpg" );
        WriteJpeg( path.c_str(), rgb, 512, 600, true );
        auto loader = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral );
        REQUIRE( loader );
        RecordingSink sink( false );
        REQUIRE( loader->LoadChunks( sink ) );
        CHECK( Sum( sink.m_counts ) == 600 );
        CHECK( Crc32( sink.m_pixels ) == 0x65cc33feu );
    }
    SECTION( "exr 1024x300" )
    {
        const auto px = MakeHalf( 1024, 300 );
        const auto path = tmp.filePath( "g7.exr" );
        WriteExr( path.c_str(), px, 1024, 300, false );
        auto loader = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral );
        REQUIRE( loader );
        RecordingSink sink( true );
        REQUIRE( loader->LoadChunksHdr( sink, Colorspace::BT709 ) );
        CHECK( sink.m_counts.size() == 3 );
        CHECK( Crc32( sink.m_pixels ) == 0x6ef2b880u );
    }
    SECTION( "exr chromaticities 1024x300" )
    {
        const auto px = MakeHalf( 1024, 300 );
        const auto path = tmp.filePath( "g8.exr" );
        WriteExr( path.c_str(), px, 1024, 300, true );
        auto loader = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral );
        REQUIRE( loader );
        RecordingSink sink( true );
        REQUIRE( loader->LoadChunksHdr( sink, Colorspace::BT709 ) );
        CHECK( sink.m_counts.size() == 3 );
        CHECK( Crc32( sink.m_pixels ) == 0xfa3f1432u );
    }
}

TEST_CASE( "Tonemapping sink equals BitmapHdr::Tonemap", "[rowsink][tonemap]" )
{
    TempDir tmp = TempDir::create();
    const uint32_t w = 48, h = 80;
    const auto px = MakeHalf( w, h );
    const auto path = tmp.filePath( "t.exr" );
    WriteExr( path.c_str(), px, w, h, false );
    auto loaderA = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral );
    REQUIRE( loaderA );
    auto full = loaderA->LoadHdr( Colorspace::BT709 );
    REQUIRE( full );
    auto want = full->Tonemap( ToneMap::Operator::PbrNeutral );
    REQUIRE( want );
    auto loaderB = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral );
    REQUIRE( loaderB );
    RecordingSink accum( false );
    TonemappingSink tone( accum, ToneMap::Operator::PbrNeutral, nullptr );
    REQUIRE( loaderB->LoadChunksHdr( tone, Colorspace::BT709 ) );
    CHECK( accum.m_pixels == std::vector<uint8_t>( want->Data(), want->Data() + (size_t)w * h * 4 ) );

    SECTION( "per-chunkBuf tonemap matches whole-image tonemap on unaligned dimensions" )
    {
        const uint32_t w2 = 1401, h2 = 200;
        const auto px2 = MakeHalf( w2, h2 );
        const auto path2 = tmp.filePath( "odd.exr" );
        WriteExr( path2.c_str(), px2, w2, h2, false );
        auto loaderC = GetImageLoader( path2.c_str(), ToneMap::Operator::PbrNeutral );
        REQUIRE( loaderC );
        auto full2 = loaderC->LoadHdr( Colorspace::BT709 );
        REQUIRE( full2 );
        CHECK( full2->Width() == w2 );
        auto want2 = full2->Tonemap( ToneMap::Operator::PbrNeutral );
        REQUIRE( want2 );
        auto loaderD = GetImageLoader( path2.c_str(), ToneMap::Operator::PbrNeutral );
        REQUIRE( loaderD );
        RecordingSink accum2( false );
        TonemappingSink tone2( accum2, ToneMap::Operator::PbrNeutral, nullptr );
        REQUIRE( loaderD->LoadChunksHdr( tone2, Colorspace::BT709 ) );
        CHECK( accum2.m_counts.size() > 1 );
        CHECK( accum2.m_pixels == std::vector<uint8_t>( want2->Data(), want2->Data() + (size_t)w2 * h2 * 4 ) );
    }

    SECTION( "EXR SDR entry point tonemaps identically to the explicit chain" )
    {
        TaskDispatch td( 4, "tsdr" );
        auto loader = GetImageLoader( path.c_str(), ToneMap::Operator::PbrNeutral, &td );
        REQUIRE( loader );
        auto sdr = loader->Load();
        REQUIRE( sdr );
        CHECK( std::vector<uint8_t>( sdr->Data(), sdr->Data() + (size_t)w * h * 4 )
               == std::vector<uint8_t>( want->Data(), want->Data() + (size_t)w * h * 4 ) );
    }

    SECTION( "queued task-dispatch EXR chain with color correction equals serial tonemap" )
    {
        const uint32_t w3 = 200, h3 = 130;
        const auto px3 = MakeHalf( w3, h3 );
        const auto path3 = tmp.filePath( "chroma_td.exr" );
        WriteExr( path3.c_str(), px3, w3, h3, true );
        auto refLoader = GetImageLoader( path3.c_str(), ToneMap::Operator::PbrNeutral, nullptr );
        REQUIRE( refLoader );
        auto full3 = refLoader->LoadHdr( Colorspace::BT709 );
        REQUIRE( full3 );
        auto want3 = full3->Tonemap( ToneMap::Operator::PbrNeutral );
        REQUIRE( want3 );
        TaskDispatch td( 4, "testtone" );
        auto loader3 = GetImageLoader( path3.c_str(), ToneMap::Operator::PbrNeutral, &td );
        REQUIRE( loader3 );
        RecordingSink accum3( false );
        TonemappingSink tone3( accum3, ToneMap::Operator::PbrNeutral, &td );
        REQUIRE( loader3->LoadChunksHdr( tone3, Colorspace::BT709 ) );
        CHECK( accum3.m_pixels == std::vector<uint8_t>( want3->Data(), want3->Data() + (size_t)w3 * h3 * 4 ) );
    }

    SECTION( "PQ cICP PNG streams tonemapped identical to whole-frame decode" )
    {
        const uint32_t w4 = 256, h4 = 100;
        const auto px4 = MakeRgba( w4, h4 );
        const auto path4 = tmp.filePath( "pq.png" );
        WritePng( path4.c_str(), px4, w4, h4, 16, false, 16 );
        auto refLoader = GetImageLoader( path4.c_str(), ToneMap::Operator::PbrNeutral, nullptr );
        REQUIRE( refLoader );
        REQUIRE( refLoader->IsHdr() );
        auto full4 = refLoader->LoadHdr( Colorspace::BT709 );
        REQUIRE( full4 );
        auto want4 = full4->Tonemap( ToneMap::Operator::PbrNeutral );
        REQUIRE( want4 );
        TaskDispatch td( 3, "tpq" );
        auto loader4 = GetImageLoader( path4.c_str(), ToneMap::Operator::PbrNeutral, &td );
        REQUIRE( loader4 );
        RecordingSink accum4( false );
        TonemappingSink tone4( accum4, ToneMap::Operator::PbrNeutral, &td );
        REQUIRE( loader4->LoadChunksHdr( tone4, Colorspace::BT709 ) );
        CHECK( accum4.m_pixels == std::vector<uint8_t>( want4->Data(), want4->Data() + (size_t)w4 * h4 * 4 ) );
        RecordingSink accum5( false );
        auto loader5 = GetImageLoader( path4.c_str(), ToneMap::Operator::PbrNeutral, &td );
        REQUIRE( loader5 );
        REQUIRE( loader5->LoadChunks( accum5 ) );
        CHECK( accum5.m_pixels == accum4.m_pixels );
    }
}