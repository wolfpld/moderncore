#include <catch2/catch_all.hpp>
#include <string.h>
#include <string_view>
#include <vector>
#include <zlib.h>

#include "src/image/ImageLoader.hpp"
#include "src/image/vector/PdfImage.hpp"
#include "src/image/vector/SvgImage.hpp"
#include "src/util/Bitmap.hpp"
#include "src/util/FileWrapper.hpp"
#include "src/util/VectorImage.hpp"
#include "tests/util/TestUtils.hpp"

namespace
{

std::vector<uint8_t> Gzip( std::string_view data )
{
    z_stream strm{};
    REQUIRE( deflateInit2( &strm, Z_BEST_COMPRESSION, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY ) == Z_OK );

    strm.next_in = reinterpret_cast<Bytef*>( const_cast<char*>( data.data() ) );
    strm.avail_in = uInt( data.size() );

    std::vector<uint8_t> out;
    uint8_t buf[512];
    int ret;
    do
    {
        strm.next_out = reinterpret_cast<Bytef*>( buf );
        strm.avail_out = sizeof( buf );
        ret = deflate( &strm, Z_FINISH );
        REQUIRE( ret != Z_STREAM_ERROR );
        out.insert( out.end(), buf, buf + sizeof( buf ) - strm.avail_out );
    } while( ret != Z_STREAM_END );

    deflateEnd( &strm );
    return out;
}

class MockVectorImage : public VectorImage
{
public:
    MockVectorImage( int width, int height )
        : m_width( width )
        , m_height( height )
    {
    }

    [[nodiscard]] bool IsValid() const override { return true; }
    [[nodiscard]] int Width() const override { return m_width; }
    [[nodiscard]] int Height() const override { return m_height; }

    [[nodiscard]] std::unique_ptr<Bitmap> Rasterize( int width, int height ) const override
    {
        requestedWidth = width;
        requestedHeight = height;
        return std::make_unique<Bitmap>( width, height );
    }

    mutable int requestedWidth = 0;
    mutable int requestedHeight = 0;

private:
    int m_width;
    int m_height;
};

}

TEST_CASE( "Vector image rasterization", "[vector]" )
{
    SECTION( "Known intrinsic size is used" )
    {
        MockVectorImage image( 12, 7 );
        auto bmp = RasterizeVectorImage( image, 64, 32 );
        REQUIRE( bmp != nullptr );
        REQUIRE( bmp->Width() == 12 );
        REQUIRE( bmp->Height() == 7 );
        REQUIRE( image.requestedWidth == 12 );
        REQUIRE( image.requestedHeight == 7 );
    }

    SECTION( "Unknown intrinsic size falls back to target size" )
    {
        MockVectorImage image( -1, -1 );
        auto bmp = RasterizeVectorImage( image, 64, 32 );
        REQUIRE( bmp != nullptr );
        REQUIRE( bmp->Width() == 64 );
        REQUIRE( bmp->Height() == 32 );
        REQUIRE( image.requestedWidth == 64 );
        REQUIRE( image.requestedHeight == 32 );
    }

    SECTION( "Missing target size fails" )
    {
        MockVectorImage image( -1, -1 );
        REQUIRE( RasterizeVectorImage( image, 0, 32 ) == nullptr );
    }

    SECTION( "Oversized intrinsic dimensions are clamped" )
    {
        MockVectorImage image( 100000, 50000 );
        auto bmp = RasterizeVectorImage( image, 64, 32 );
        REQUIRE( bmp != nullptr );
        REQUIRE( bmp->Width() <= MaxVectorImageDimension );
        REQUIRE( bmp->Height() <= MaxVectorImageDimension );
        REQUIRE( uint64_t( bmp->Width() ) * uint64_t( bmp->Height() ) <= MaxVectorImagePixels );
        REQUIRE( image.requestedWidth == bmp->Width() );
        REQUIRE( image.requestedHeight == bmp->Height() );
        REQUIRE( bmp->Width() > bmp->Height() );
    }
}

TEST_CASE( "SVG rasterization", "[vector]" )
{
    static constexpr const char* svg =
        "<?xml version=\"1.0\"?>\n"
        "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"8\" height=\"4\">"
        "<rect width=\"8\" height=\"4\" fill=\"#ffff00\" fill-opacity=\"0.5\"/>"
        "</svg>";

    TempFile file = TempFile::create( svg, strlen( svg ) );
    REQUIRE( IsVectorImage( file.path() ) );

    FileWrapper wrapper( file.path(), "rb" );
    SvgImage image( wrapper );
    REQUIRE( image.IsValid() );
    REQUIRE( image.Width() == 8 );
    REQUIRE( image.Height() == 4 );

    auto bmp = RasterizeVectorImage( image, 64, 32 );
    REQUIRE( bmp != nullptr );
    REQUIRE( bmp->Width() == 8 );
    REQUIRE( bmp->Height() == 4 );

    const auto center = bmp->Data() + ( 2 * bmp->Width() + 4 ) * 4;
    REQUIRE( center[0] >= 240 );
    REQUIRE( center[1] >= 240 );
    REQUIRE( center[2] == 0 );
    REQUIRE( center[3] >= 120 );
    REQUIRE( center[3] <= 136 );
}

TEST_CASE( "SVGZ rasterization", "[vector]" )
{
    static constexpr const char* svg =
        "<?xml version=\"1.0\"?>\n"
        "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"8\" height=\"4\">"
        "<rect width=\"8\" height=\"4\" fill=\"#ffff00\" fill-opacity=\"0.5\"/>"
        "</svg>";

    const auto compressed = Gzip( svg );
    TempFile file = TempFile::create( reinterpret_cast<const char*>( compressed.data() ), compressed.size() );

    FileWrapper wrapper( file.path(), "rb" );
    SvgImage image( wrapper );
    REQUIRE( image.IsValid() );
    REQUIRE( image.Width() == 8 );
    REQUIRE( image.Height() == 4 );

    auto bmp = RasterizeVectorImage( image, 64, 32 );
    REQUIRE( bmp != nullptr );
    REQUIRE( bmp->Width() == 8 );
    REQUIRE( bmp->Height() == 4 );

    const auto center = bmp->Data() + ( 2 * bmp->Width() + 4 ) * 4;
    REQUIRE( center[0] >= 240 );
    REQUIRE( center[1] >= 240 );
    REQUIRE( center[2] == 0 );
    REQUIRE( center[3] >= 120 );
    REQUIRE( center[3] <= 136 );
}

TEST_CASE( "Vector image detection", "[vector]" )
{
    SECTION( "SVG is detected" )
    {
        static constexpr const char* svg = "<!-- comment -->\n<svg xmlns=\"http://www.w3.org/2000/svg\"/>";
        TempFile file = TempFile::create( svg, strlen( svg ) );
        REQUIRE( IsVectorImage( file.path() ) );
    }

    SECTION( "SVG with doctype internal subset is detected" )
    {
        static constexpr const char* svg =
            "<!DOCTYPE svg [<!ENTITY foo \"bar\">]>\n"
            "<svg xmlns=\"http://www.w3.org/2000/svg\"/>";
        TempFile file = TempFile::create( svg, strlen( svg ) );
        REQUIRE( IsVectorImage( file.path() ) );
    }

    SECTION( "SVG with doctype subset comments is detected" )
    {
        static constexpr const char* svg =
            "<!DOCTYPE svg [<!-- don't --><!-- ] --><?pi don't ?>]>\n"
            "<svg xmlns=\"http://www.w3.org/2000/svg\"/>";
        TempFile file = TempFile::create( svg, strlen( svg ) );
        REQUIRE( IsVectorImage( file.path() ) );
    }

    SECTION( "UTF-16 SVG is detected" )
    {
        static constexpr std::string_view svg = "<svg xmlns=\"http://www.w3.org/2000/svg\"/>";
        std::vector<char> data;
        data.reserve( 2 + svg.size() * 2 );
        data.push_back( char( 0xFF ) );
        data.push_back( char( 0xFE ) );
        for( const char c : svg )
        {
            data.push_back( c );
            data.push_back( 0 );
        }
        TempFile file = TempFile::create( data.data(), data.size() );
        REQUIRE( IsVectorImage( file.path() ) );
    }

    SECTION( "SVGZ is detected" )
    {
        static constexpr const char* svg = "<svg xmlns=\"http://www.w3.org/2000/svg\"/>";
        const auto compressed = Gzip( svg );
        TempFile file = TempFile::create( reinterpret_cast<const char*>( compressed.data() ), compressed.size() );
        REQUIRE( IsVectorImage( file.path() ) );
    }

    SECTION( "Gzip-compressed non-vector file is rejected" )
    {
        static constexpr const char* text = "not an image";
        const auto compressed = Gzip( text );
        TempFile file = TempFile::create( reinterpret_cast<const char*>( compressed.data() ), compressed.size() );
        REQUIRE_FALSE( IsVectorImage( file.path() ) );
    }

    SECTION( "Truncated svg tag is rejected" )
    {
        static constexpr const char* svg = "<svg";
        TempFile file = TempFile::create( svg, strlen( svg ) );
        REQUIRE_FALSE( IsVectorImage( file.path() ) );
    }

    SECTION( "Non-vector file is rejected" )
    {
        static constexpr const char* text = "not an image";
        TempFile file = TempFile::create( text, strlen( text ) );
        REQUIRE_FALSE( IsVectorImage( file.path() ) );
    }

    SECTION( "PDF detection follows poppler availability" )
    {
        static constexpr const char* pdf = "%PDF-1.7\n";
        TempFile file = TempFile::create( pdf, strlen( pdf ) );
        REQUIRE( IsVectorImage( file.path() ) == PdfImage::IsSupported() );
    }
}
