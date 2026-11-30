#include "tests/util/TestUtils.hpp"
#include <catch2/catch_all.hpp>
#include <random>
#include <vector>

#include <src/tools/iv/TilePack.hpp>

namespace
{
void roundTrip( uint32_t pitch, uint32_t bpp, const std::vector<uint8_t>& tile )
{
    const uint32_t size = pitch * pitch * bpp;
    REQUIRE( tile.size() == size );

    std::vector<uint8_t> blob( TilePack::PackBound( pitch, bpp ) );
    const uint32_t blobSize = TilePack::Pack( tile.data(), pitch, bpp, blob.data(), uint32_t( blob.size() ) );
    REQUIRE( blobSize <= blob.size() );

    std::vector<uint8_t> out( size, 0xAA ), temp( size, 0x55 );
    TilePack::Unpack( blob.data(), blobSize, out.data(), temp.data(), pitch, bpp );
    CHECK( out == tile );
}

std::vector<uint8_t> makeSmooth( uint32_t pitch, uint32_t bpp )
{
    std::vector<uint8_t> v( size_t( pitch ) * pitch * bpp );
    for( uint32_t y = 0; y < pitch; y++ )
    {
        for( uint32_t x = 0; x < pitch; x++ )
        {
            for( uint32_t b = 0; b < bpp; b++ )
            {
                v[( size_t( y ) * pitch + x ) * bpp + b] = uint8_t( ( x / 2 + y / 2 ) & 0xFF );
            }
        }
    }
    return v;
}

std::vector<uint8_t> makeRandom( uint32_t pitch, uint32_t bpp, uint32_t seed )
{
    std::vector<uint8_t> v( size_t( pitch ) * pitch * bpp );
    std::mt19937 rng( seed );
    for( auto& b : v ) b = uint8_t( rng() );
    return v;
}
}

TEST_CASE( "TilePack roundtrip SDR", "[tilepack]" )
{
    roundTrip( 4, 4, makeSmooth( 4, 4 ) );
    roundTrip( 64, 4, makeSmooth( 64, 4 ) );
    roundTrip( 64, 4, makeRandom( 64, 4, 1 ) );
    roundTrip( 1, 4, std::vector<uint8_t> { 1, 2, 3, 4 } );

    SECTION( "smooth data compresses, random falls back to stored raw" )
    {
        std::vector<uint8_t> blob( TilePack::PackBound( 64, 4 ) );
        const auto smoothSize = TilePack::Pack( makeSmooth( 64, 4 ).data(), 64, 4, blob.data(), uint32_t( blob.size() ) );
        CHECK( smoothSize < 4 + 64 * 64 * 4 );
        const auto randomSize = TilePack::Pack( makeRandom( 64, 4, 2 ).data(), 64, 4, blob.data(), uint32_t( blob.size() ) );
        CHECK( randomSize == 4 + 64 * 64 * 4 );
    }
}

TEST_CASE( "TilePack roundtrip HDR", "[tilepack]" )
{
    roundTrip( 4, 8, makeSmooth( 4, 8 ) );
    roundTrip( 64, 8, makeSmooth( 64, 8 ) );
    roundTrip( 64, 8, makeRandom( 64, 8, 3 ) );

    SECTION( "byte plane split compresses interleaved fp16-like data better than plain" )
    {
        // R,G,B share a high-byte ramp, low bytes vary: split should win big.
        std::vector<uint8_t> v( size_t( 128 ) * 128 * 8 );
        for( size_t i = 0; i < 128 * 128; i++ )
        {
            for( uint32_t c = 0; c < 4; c++ )
            {
                v[i * 8 + c * 2 + 0] = uint8_t( i );
                v[i * 8 + c * 2 + 1] = uint8_t( 0x3C + c / 2 );
            }
        }
        std::vector<uint8_t> blob( TilePack::PackBound( 128, 8 ) );
        const auto blobSize = TilePack::Pack( v.data(), 128, 8, blob.data(), uint32_t( blob.size() ) );
        CHECK( blobSize * 4 < 128u * 128u * 8u );
        roundTrip( 128, 8, v );
    }
}

TEST_CASE( "TilePack SDR unpack allows in-place temp", "[tilepack]" )
{
    const uint32_t pitch = 32, bpp = 4, size = pitch * pitch * bpp;
    const auto tile = makeSmooth( pitch, bpp );
    std::vector<uint8_t> blob( TilePack::PackBound( pitch, bpp ) );
    const auto blobSize = TilePack::Pack( tile.data(), pitch, bpp, blob.data(), uint32_t( blob.size() ) );
    std::vector<uint8_t> out( size );
    TilePack::Unpack( blob.data(), blobSize, out.data(), out.data(), pitch, bpp );
    CHECK( out == tile );
}

TEST_CASE( "TilePack rejects corrupt blobs and unsupported bpp", "[tilepack]" )
{
    const uint32_t pitch = 16, bpp = 4, size = pitch * pitch * bpp;
    std::vector<uint8_t> blob( TilePack::PackBound( pitch, bpp ) );
    const auto blobSize = TilePack::Pack( makeSmooth( pitch, bpp ).data(), pitch, bpp, blob.data(), uint32_t( blob.size() ) );
    std::vector<uint8_t> out( size ), temp( size );

    SECTION( "blob shorter than the u32 size prefix" )
    {
        REQUIRE_ABORTS( TilePack::Unpack( blob.data(), 3, out.data(), temp.data(), pitch, bpp ) );
    }

    SECTION( "payloadSize beyond the blob" )
    {
        blob[0] = 0xFF; blob[1] = 0xFF; blob[2] = 0xFF; blob[3] = 0x7F;
        REQUIRE_ABORTS( TilePack::Unpack( blob.data(), blobSize, out.data(), temp.data(), pitch, bpp ) );
    }

    SECTION( "unsupported bpp on unpack" )
    {
        REQUIRE_ABORTS( TilePack::Unpack( blob.data(), blobSize, out.data(), temp.data(), pitch, 2 ) );
    }

    SECTION( "unsupported bpp on pack" )
    {
        REQUIRE_ABORTS( TilePack::Pack( makeSmooth( pitch, 2 ).data(), pitch, 2, blob.data(), uint32_t( blob.size() ) ) );
    }

    SECTION( "out capacity below raw bound on pack" )
    {
        REQUIRE_ABORTS( TilePack::Pack( makeSmooth( pitch, bpp ).data(), pitch, bpp, blob.data(), 4 ) );
    }
}
