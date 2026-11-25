#ifndef MIPGEN_WEIGHTS_H
#define MIPGEN_WEIGHTS_H

#ifdef __cplusplus
#include <cmath>
#endif

#define MIPGEN_TOO_SMALL 1.4901161193847656e-08
#define MIPGEN_ALPHA_TOO_SMALL 7.523163845247995e-37
#define MIPGEN_TAP_MARGIN 8
#define MIPGEN_TOO_SMALL_SUM 1.52587890625e-05

const int maxTaps = 2 * MIPGEN_TAP_MARGIN + 3;
const int tapMargin = MIPGEN_TAP_MARGIN;

int Gcd( int a, int b )
{
    while( b != 0 )
    {
        int t = a % b;
        a = b;
        b = t;
    }
    return a;
}

float KernelDown( float x )
{
    if( x < 0.0 ) x = -x;
    if( x < 1.0 ) return ( 5.333333492279 + x * x * ( 7.0 * x - 12.0 ) ) / 6.0;
    if( x < 2.0 ) return ( 10.666666984558 + x * ( -20.0 + x * ( 12.0 - 2.33333325386 * x ) ) ) / 6.0;
    return 0.0;
}

float KernelUp( float x )
{
    if( x < 0.0 ) x = -x;
    if( x < 1.0 ) return 1.0 - x * x * ( 2.5 - 1.5 * x );
    if( x < 2.0 ) return 2.0 - x * ( 4.0 + x * ( 0.5 * x - 2.5 ) );
    return 0.0;
}

int Num( int srcSize, int dstSize )
{
    return dstSize / Gcd( srcSize, dstSize );
}

int Den( int srcSize, int dstSize )
{
    return srcSize / Gcd( srcSize, dstSize );
}

int TapNumerator( int n, int d, int o, int i )
{
    const int delta = d - 2 * n;
    const int r = 2 * o - i;
    return ( 2 * r + 1 ) * n + delta * ( 2 * o + 1 );
}

float TapX( int n, int d, int o, int i )
{
    return float( TapNumerator( n, d, o, i ) ) / float( 2 * d );
}

float TapWeight( int n, int d, int o, int i, int down )
{
    float x = down != 0 ? float( TapNumerator( n, d, o, i ) ) / float( 2 * d )
                        : float( TapNumerator( n, d, o, i ) ) / float( 2 * n );
    float w = down != 0 ? KernelDown( x ) : KernelUp( x );
    if( w < MIPGEN_TOO_SMALL && w > -MIPGEN_TOO_SMALL ) return 0.0;
    return w * float( n ) / float( d );
}

float AxisCenter( int o, int srcSize, int dstSize )
{
    int n = Num( srcSize, dstSize );
    int d = Den( srcSize, dstSize );
    return floor( ( float( o ) + float( 0.5 ) ) * float( d ) / float( n ) - float( 0.5 ) );
}

float RenormScale( int srcSize, int dstSize, float total )
{
    int n = Num( srcSize, dstSize );
    int d = Den( srcSize, dstSize );
    const float tooSmallSum = float( MIPGEN_TOO_SMALL_SUM ) * float( n ) / float( d );
    if( total < tooSmallSum && total > -tooSmallSum ) return 0.0;
    if( total < float( 1.0 - MIPGEN_TOO_SMALL ) || total > float( 1.0 + MIPGEN_TOO_SMALL ) ) return float( 1.0 ) / total;
    return 1.0;
}

#ifndef __cplusplus
void AxisTaps( int o, int srcSize, int dstSize, out int idx[maxTaps], out float w[maxTaps], out int count )
{
    int n = Num( srcSize, dstSize );
    int d = Den( srcSize, dstSize );
    int base = int( AxisCenter( o, srcSize, dstSize ) );

    float total = 0.0;
    count = 0;
    for( int t = -tapMargin; t <= tapMargin; t++ )
    {
        int i = base + t;
        float weight = TapWeight( n, d, o, i, srcSize > dstSize ? 1 : 0 );
        if( weight != 0.0 )
        {
            idx[count] = i;
            w[count] = weight;
            total += weight;
            count++;
        }
    }

    const float scale = RenormScale( srcSize, dstSize, total );
    if( scale == 0.0 )
    {
        idx[0] = 0;
        w[0] = 0.0;
        count = 1;
        return;
    }

    if( scale != 1.0 )
    {
        for( int k = 0; k < count; k++ ) w[k] = w[k] * scale;
    }
}
#endif

float SrgbEncode( float c )
{
    if( c <= 0.0031308 ) return c * 12.92;
    return 1.055 * pow( c, 1.0 / 2.4 ) - 0.055;
}

#endif
