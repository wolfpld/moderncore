#include <catch2/catch_all.hpp>
#include <string.h>

#include "src/image/vector/SvgImage.hpp"
#include "src/util/Bitmap.hpp"
#include "src/util/FileWrapper.hpp"
#include "tests/util/TestUtils.hpp"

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
