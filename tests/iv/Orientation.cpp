#include <catch2/catch_all.hpp>
#include <cmath>
#include <cstring>
#include <src/tools/iv/Orientation.hpp>
#include <src/util/Bitmap.hpp>

namespace
{
uint32_t Pack( uint32_t x, uint32_t y )
{
    return ( x & 0xFFFFu ) | ( ( y & 0xFFFFu ) << 16 );
}

uint32_t Pixel( const Bitmap& bmp, uint32_t x, uint32_t y )
{
    uint32_t p;
    memcpy( &p, bmp.Data() + ( size_t( y ) * bmp.Width() + x ) * 4, 4 );
    return p;
}
}

TEST_CASE( "Orientation normalization treats missing and invalid values as identity", "[orientation]" )
{
    REQUIRE( Orientation::Normalize( -1 ) == 1 );
    REQUIRE( Orientation::Normalize( 0 ) == 1 );
    REQUIRE( Orientation::Normalize( 1 ) == 1 );
    for( int o = 2; o <= 8; o++ )
    {
        REQUIRE( Orientation::Normalize( o ) == o );
    }
    REQUIRE( Orientation::Normalize( 9 ) == 1 );
    REQUIRE( Orientation::Normalize( 0x7FFFFFFF ) == 1 );
}

TEST_CASE( "Orientation point mapping agrees with pixel normalization", "[orientation]" )
{
    const uint32_t W = 7, H = 3;

    for( int o = 1; o <= 8; o++ )
    {
        INFO( "orientation " << o );

        Bitmap stored( W, H, o );
        for( uint32_t y = 0; y < H; y++ )
        {
            for( uint32_t x = 0; x < W; x++ )
            {
                const uint32_t p = Pack( x, y );
                memcpy( stored.Data() + ( size_t( y ) * W + x ) * 4, &p, 4 );
            }
        }

        Bitmap normalized( W, H, o );
        memcpy( normalized.Data(), stored.Data(), size_t( W ) * H * 4 );
        normalized.NormalizeOrientation();
        REQUIRE( normalized.Orientation() == 1 );
        REQUIRE( normalized.Width() == ( Orientation::SwapsAxes( o ) ? H : W ) );
        REQUIRE( normalized.Height() == ( Orientation::SwapsAxes( o ) ? W : H ) );

        for( uint32_t y = 0; y < H; y++ )
        {
            for( uint32_t x = 0; x < W; x++ )
            {
                float dx, dy;
                Orientation::MapPoint( o, float( W ), float( H ), float( x ) + 0.5f, float( y ) + 0.5f, dx, dy );
                const uint32_t nx = uint32_t( std::floor( dx ) );
                const uint32_t ny = uint32_t( std::floor( dy ) );
                REQUIRE( nx < normalized.Width() );
                REQUIRE( ny < normalized.Height() );
                REQUIRE( Pixel( normalized, nx, ny ) == Pack( x, y ) );
            }
        }
    }
}

TEST_CASE( "Orientation UV mapping inverts point mapping", "[orientation]" )
{
    const float corners[4][2] = { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 1 } };

    for( int o = 1; o <= 8; o++ )
    {
        INFO( "orientation " << o );
        for( const auto& corner : corners )
        {
            float qx, qy;
            Orientation::MapUv( o, corner[0], corner[1], qx, qy );
            REQUIRE( qx >= 0.0f );
            REQUIRE( qx <= 1.0f );
            REQUIRE( qy >= 0.0f );
            REQUIRE( qy <= 1.0f );

            float px, py;
            Orientation::MapPoint( o, 1.0f, 1.0f, qx, qy, px, py );
            REQUIRE( px == Catch::Approx( corner[0] ) );
            REQUIRE( py == Catch::Approx( corner[1] ) );
        }
    }
}

TEST_CASE( "Orientation rectangle mapping round-trips through inverse", "[orientation]" )
{
    const uint32_t W = 100, H = 70;
    const float rect[4] = { 13, 17, 61, 53 };

    for( int o = 1; o <= 8; o++ )
    {
        INFO( "orientation " << o );
        const uint32_t dw = Orientation::DisplayWidth( W, H, o );
        const uint32_t dh = Orientation::DisplayHeight( W, H, o );
        const int inv = Orientation::Inverse( o );

        float dx0, dy0, dx1, dy1;
        Orientation::MapRect( o, float( W ), float( H ), rect[0], rect[1], rect[2], rect[3], dx0, dy0, dx1, dy1 );
        REQUIRE( dx1 > dx0 );
        REQUIRE( dy1 > dy0 );

        float sx0, sy0, sx1, sy1;
        Orientation::MapRect( inv, float( dw ), float( dh ), dx0, dy0, dx1, dy1, sx0, sy0, sx1, sy1 );
        REQUIRE( sx0 == Catch::Approx( rect[0] ) );
        REQUIRE( sy0 == Catch::Approx( rect[1] ) );
        REQUIRE( sx1 == Catch::Approx( rect[2] ) );
        REQUIRE( sy1 == Catch::Approx( rect[3] ) );
    }
}

#include <fcntl.h>
#include <unistd.h>
#include <vector>
#include <src/image/TiffReader.hpp>
#include <src/util/BitmapAnim.hpp>

namespace
{
std::vector<uint8_t> ReadFileBytes( const char* path )
{
    std::vector<uint8_t> data;
    FILE* f = fopen( path, "rb" );
    if( !f ) return data;
    fseek( f, 0, SEEK_END );
    const long size = ftell( f );
    fseek( f, 0, SEEK_SET );
    if( size > 0 )
    {
        data.resize( size_t( size ) );
        if( fread( data.data(), 1, data.size(), f ) != data.size() ) data.clear();
    }
    fclose( f );
    return data;
}

int PngExifOrientation( const std::vector<uint8_t>& data )
{
    if( data.size() < 8 ) return 0;
    size_t off = 8;
    while( off + 8 <= data.size() )
    {
        const uint32_t len = ( uint32_t( data[off] ) << 24 ) | ( uint32_t( data[off + 1] ) << 16 ) |
                             ( uint32_t( data[off + 2] ) << 8 ) | uint32_t( data[off + 3] );
        if( off + 12 + len > data.size() ) return 0;
        if( memcmp( data.data() + off + 4, "eXIf", 4 ) == 0 )
        {
            return FindExifOrientation( data.data() + off + 8, len );
        }
        off += 12 + len;
    }
    return 0;
}
}

TEST_CASE( "PNG and APNG writers emit orientation metadata", "[orientation]" )
{
    char pngPath[] = "/tmp/mcore-orient-png-XXXXXX";
    int fd = mkstemp( pngPath );
    REQUIRE( fd >= 0 );
    close( fd );
    {
        Bitmap bmp( 4, 2, 6 );
        memset( bmp.Data(), 0x80, 4 * 2 * 4 );
        REQUIRE( bmp.SavePng( pngPath ) );
    }
    auto png = ReadFileBytes( pngPath );
    unlink( pngPath );
    REQUIRE( PngExifOrientation( png ) == 6 );

    char apngPath[] = "/tmp/mcore-orient-apng-XXXXXX";
    fd = mkstemp( apngPath );
    REQUIRE( fd >= 0 );
    close( fd );
    {
        BitmapAnim anim( 2 );
        for( int i = 0; i < 2; i++ )
        {
            auto bmp = std::make_shared<Bitmap>( 4, 2, 8 );
            memset( bmp->Data(), 0x40 + i, 4 * 2 * 4 );
            anim.AddFrame( std::move( bmp ), 1000 );
        }
        REQUIRE( anim.SaveApng( apngPath ) );
    }
    auto apng = ReadFileBytes( apngPath );
    unlink( apngPath );
    REQUIRE( PngExifOrientation( apng ) == 8 );
}
