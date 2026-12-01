#include <catch2/catch_all.hpp>
#include <contrib/half.hpp>
#include <src/util/BitmapHdr.hpp>
#include <src/util/Colorspace.hpp>
#include <src/vulkan/shader/MipGenWeights.h>
#include <cmath>
#include <functional>
#include <vector>

namespace
{
struct Tap
{
    int idx;
    float w;
};

void AxisTaps( int o, int srcSize, int dstSize, std::vector<Tap>& taps )
{
    taps.clear();

    const int n = Num( srcSize, dstSize );
    const int d = Den( srcSize, dstSize );
    const int base = int( AxisCenter( o, srcSize, dstSize ) );

    float total = 0.0f;
    for( int t = -MIPGEN_TAP_MARGIN; t <= MIPGEN_TAP_MARGIN; t++ )
    {
        const float w = TapWeight( n, d, o, base + t, srcSize > dstSize ? 1 : 0 );
        if( w != 0.0f )
        {
            taps.push_back( { base + t, w } );
            total += w;
        }
    }

    const float scale = RenormScale( srcSize, dstSize, total );
    if( scale == 0.0f )
    {
        taps = { { 0, 0.0f } };
        return;
    }
    if( scale != 1.0f )
    {
        for( Tap& tap : taps ) tap.w = tap.w * scale;
    }
}

float RawWeight( int o, int srcSize, int dstSize, int i )
{
    return TapWeight( Num( srcSize, dstSize ), Den( srcSize, dstSize ), o, i, srcSize > dstSize ? 1 : 0 );
}

void DownscaleRef( const BitmapHdr& src, uint32_t dw, uint32_t dh, std::vector<float>& dst )
{
    const uint32_t sw = src.Width();
    const uint32_t sh = src.Height();
    dst.resize( size_t( dw ) * dh * 4 );

    std::vector<Tap> xTaps;
    std::vector<Tap> yTaps;

    for( uint32_t oy = 0; oy < dh; oy++ )
    {
        AxisTaps( int( oy ), int( sh ), int( dh ), yTaps );

        for( uint32_t ox = 0; ox < dw; ox++ )
        {
            AxisTaps( int( ox ), int( sw ), int( dw ), xTaps );

            float acc[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
            for( const Tap& yt : yTaps )
            {
                const int sy = std::min( std::max( yt.idx, 0 ), int( sh ) - 1 );
                float row[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
                for( const Tap& xt : xTaps )
                {
                    const int sx = std::min( std::max( xt.idx, 0 ), int( sw ) - 1 );
                    const half_float::half* p = src.Data() + ( size_t( sy ) * sw + sx ) * 4;
                    const float a = p[3];
                    for( int c = 0; c < 3; c++ ) row[c] += xt.w * ( p[c] * a );
                    row[3] += xt.w * a;
                }
                for( int c = 0; c < 4; c++ ) acc[c] += yt.w * row[c];
            }

            float* o = dst.data() + ( size_t( oy ) * dw + ox ) * 4;
            o[3] = acc[3];
            if( acc[3] >= float( MIPGEN_ALPHA_TOO_SMALL ) )
            {
                const float inv = 1.0f / acc[3];
                for( int c = 0; c < 3; c++ ) o[c] = acc[c] * inv;
            }
            else
            {
                for( int c = 0; c < 3; c++ ) o[c] = acc[c];
            }
        }
    }
}

[[nodiscard]] float Tolerance( float alpha )
{
    return 2e-3f / std::max( alpha, 0.01f );
}

struct Fixture
{
    uint32_t sw, sh;
    uint32_t dw, dh;
    std::function<void( BitmapHdr& )> fill;
};

void RunParity( const Fixture& fx )
{
    BitmapHdr bmp( fx.sw, fx.sh, Colorspace::BT709 );
    fx.fill( bmp );

    auto resized = bmp.ResizeNew( fx.dw, fx.dh );
    REQUIRE( resized->Width() == fx.dw );
    REQUIRE( resized->Height() == fx.dh );

    std::vector<float> ref;
    DownscaleRef( bmp, fx.dw, fx.dh, ref );

    for( uint32_t y = 0; y < fx.dh; y++ )
    {
        for( uint32_t x = 0; x < fx.dw; x++ )
        {
            const float* a = ref.data() + ( size_t( y ) * fx.dw + x ) * 4;
            const half_float::half* b = resized->Data() + ( size_t( y ) * fx.dw + x ) * 4;
            const float bA = float( b[3] );
            const float tolA = 2e-3f;
            INFO( "pixel " << x << "," << y << " src " << fx.sw << "x" << fx.sh
                << " -> " << fx.dw << "x" << fx.dh );

            REQUIRE( std::abs( a[3] - bA ) <= tolA );
            const float tolRGB = std::max( Tolerance( a[3] ), Tolerance( bA ) );
            for( int c = 0; c < 3; c++ ) REQUIRE( std::abs( a[c] - float( b[c] ) ) <= tolRGB );
        }
    }
}

void FillGradient( BitmapHdr& bmp )
{
    for( uint32_t y = 0; y < bmp.Height(); y++ )
    {
        for( uint32_t x = 0; x < bmp.Width(); x++ )
        {
            half_float::half* d = bmp.Data() + ( size_t( y ) * bmp.Width() + x ) * 4;
            d[0] = float( x ) / float( std::max( 1u, bmp.Width() - 1 ) );
            d[1] = float( y ) / float( std::max( 1u, bmp.Height() - 1 ) );
            d[2] = 0.5f;
            d[3] = 1.0f;
        }
    }
}

void FillDeltas( BitmapHdr& bmp )
{
    for( uint32_t y = 0; y < bmp.Height(); y++ )
    {
        for( uint32_t x = 0; x < bmp.Width(); x++ )
        {
            half_float::half* d = bmp.Data() + ( size_t( y ) * bmp.Width() + x ) * 4;
            const bool spike = ( x % 7 == 3 ) && ( y % 5 == 2 );
            d[0] = spike ? 1.0f : 0.125f;
            d[1] = spike ? 0.25f : 0.5f;
            d[2] = 0.75f;
            d[3] = 1.0f;
        }
    }
}

void FillAlphaRamp( BitmapHdr& bmp )
{
    for( uint32_t y = 0; y < bmp.Height(); y++ )
    {
        for( uint32_t x = 0; x < bmp.Width(); x++ )
        {
            half_float::half* d = bmp.Data() + ( size_t( y ) * bmp.Width() + x ) * 4;
            const float t = float( x ) / float( std::max( 1u, bmp.Width() - 1 ) );
            const float a = t <= 0.5f ? 1.0f : std::max( 0.0f, 1.0f - 2.0f * ( t - 0.5f ) );
            d[0] = 0.9f;
            d[1] = a > 0.0f ? 0.3f : 1.0f;
            d[2] = a > 0.0f ? 0.3f : 0.0f;
            d[3] = a;
        }
    }
}
}

TEST_CASE( "MipGen tap math parity with stbir", "[mipgen][parity]" )
{
    RunParity( { 16, 10, 8, 5, FillGradient } );
    RunParity( { 16, 10, 8, 5, FillDeltas } );
    RunParity( { 5, 5, 2, 2, FillGradient } );
    RunParity( { 3, 3, 1, 1, FillDeltas } );
    RunParity( { 9, 9, 4, 4, FillDeltas } );
    RunParity( { 7, 7, 3, 3, FillGradient } );
    RunParity( { 16383, 4, 8192, 2, FillGradient } );
    RunParity( { 16383, 4, 8192, 2, FillDeltas } );
    RunParity( { 4, 1, 2, 1, FillGradient } );
    RunParity( { 8, 2, 4, 1, FillDeltas } );
    RunParity( { 17, 6, 8, 3, FillAlphaRamp } );
}

TEST_CASE( "MipGen tap math parity with stbir, non-power-of-two", "[mipgen][parity][npot]" )
{
    RunParity( { 9999, 7, 4999, 3, FillGradient } );
    RunParity( { 4095, 1023, 2047, 511, FillDeltas } );
    RunParity( { 65, 33, 32, 16, FillGradient } );
    RunParity( { 33, 65, 16, 32, FillDeltas } );
    RunParity( { 777, 123, 388, 61, FillGradient } );
    RunParity( { 1025, 31, 512, 15, FillDeltas } );

    RunParity( { 2047, 3, 1023, 1, FillGradient } );
    RunParity( { 3, 2047, 1, 1023, FillDeltas } );
    RunParity( { 511, 1, 255, 1, FillGradient } );
    RunParity( { 1, 511, 1, 255, FillDeltas } );

    RunParity( { 16383, 3, 8191, 1, FillGradient } );
    RunParity( { 16381, 5, 8190, 2, FillDeltas } );
}

TEST_CASE( "Tap weights at dimensions where naive products overflow int32", "[mipgen][overflow]" )
{
    auto checkAxis = []( int src, int dst )
    {
        const int n = Num( src, dst );
        const int d = Den( src, dst );
        for( int o = 0; o < dst; o += 211 )
        {
            const float ic = ( float( o ) + 0.5f ) * float( d ) / float( n ) - 0.5f;
            const int base = int( std::floor( ic ) );
            for( int t = -8; t <= 8; t++ )
            {
                const int i = base + t;
                if( i < 0 || i >= src ) continue;
                const long long exactNum = 2LL * o * d + d - 2LL * i * n - n;
                const float exact = float( exactNum ) / float( 2LL * d );
                INFO( "src " << src << " dst " << dst << " o " << o << " i " << i );
                CHECK( TapX( n, d, o, i ) == exact );
            }
        }
    };
    checkAxis( 46341, 23170 );
    checkAxis( 50001, 25000 );
    checkAxis( 113960, 56980 );
    checkAxis( 113961, 56980 );
    checkAxis( 200001, 100000 );

    auto checkSums = []( int src, int dst )
    {
        const int n = Num( src, dst );
        const int d = Den( src, dst );
        double refA = 0.0, refB = 0.0;
        float sumA = 0.0f, sumB = 0.0f;
        const int baseA = int( AxisCenter( dst / 2, src, dst ) );
        const int baseB = int( AxisCenter( dst - 2, src, dst ) );
        for( int i = 0; i < src; i++ )
        {
            if( std::abs( i - baseA ) > MIPGEN_TAP_MARGIN + 2 &&
                std::abs( i - baseB ) > MIPGEN_TAP_MARGIN + 2 ) continue;
            const double w = TapWeight( n, d, dst / 2, i, 1 );
            sumA += float( w );
            refA += w;
            const double w2 = TapWeight( n, d, dst - 2, i, 1 );
            sumB += float( w2 );
            refB += w2;
        }
        CHECK( std::abs( sumA - float( refA ) ) < 1e-3f );
        CHECK( std::abs( sumB - float( refB ) ) < 1e-3f );
    };
    checkSums( 150001, 75000 );
    checkSums( 100001, 50000 );
}

TEST_CASE( "Halving-step tap windows fit the shared margin", "[mipgen][window]" )
{
    for( int src = 2; src <= 2048; src++ )
    {
        const int dst = std::max( 1, src / 2 );
        for( int o = 0; o < dst; o += std::max( 1, dst / 8 ) )
        {
            const int base = int( AxisCenter( o, src, dst ) );
            for( int t = -16; t <= 16; t++ )
            {
                if( std::abs( t ) <= MIPGEN_TAP_MARGIN ) continue;
                const int i = base + t;
                if( i < 0 || i >= src ) continue;
                INFO( "src " << src << " dst " << dst << " o " << o << " t " << t );
                CHECK( RawWeight( o, src, dst, i ) == 0.0f );
            }
        }
    }
}

TEST_CASE( "SrgbEncode matches the piecewise sRGB curve", "[mipgen][srgb]" )
{
    CHECK( SrgbEncode( 0.0f ) == 0.0f );
    CHECK( SrgbEncode( 1.0f ) == Catch::Approx( 1.0f ) );
    CHECK( SrgbEncode( 0.0031308f ) == Catch::Approx( 0.0031308f * 12.92 ) );
    for( float v : { 0.01f, 0.05f, 0.2f, 0.5f, 0.9f } )
    {
        CHECK( SrgbEncode( v ) == Catch::Approx( v <= 0.0031308f ? v * 12.92f : 1.055 * std::pow( double( v ), 1.0 / 2.4 ) - 0.055 ) );
    }
}
