#include <catch2/catch_all.hpp>
#include <string.h>

#include "src/image/ImageLoader.hpp"
#include "src/image/vector/SvgImage.hpp"
#include "src/util/Bitmap.hpp"
#include "src/util/FileWrapper.hpp"
#include "src/util/VectorImage.hpp"
#include "tests/util/TestUtils.hpp"

namespace
{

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

    FileWrapper wrapper( file.path(), "rb" );
    SvgImage image( wrapper );
    REQUIRE( image.IsValid() );
    REQUIRE( image.Width() == 8 );
    REQUIRE( image.Height() == 4 );

    auto bmp = image.Rasterize( 8, 4 );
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
