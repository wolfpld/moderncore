#include "FastIccTransform.hpp"

#include "util/TaskDispatch.hpp"

#include <algorithm>
#include <cmath>
#include <immintrin.h>
#include <type_traits>

#include "contrib/half.hpp"

namespace
{
// Resolution of the linear -> coded(u8) LUT; shared by PrepareCoded and CodedToU8Range.
constexpr size_t EncodeGrid = 8192;

bool HasLinearTrc( cmsHPROFILE profile )
{
    const cmsTagSignature trcTags[3] = { cmsSigRedTRCTag, cmsSigGreenTRCTag, cmsSigBlueTRCTag };
    for( size_t c = 0; c < 3; c++ )
    {
        if( !cmsIsTag( profile, trcTags[c] ) ) continue;
        const cmsToneCurve* trc = (const cmsToneCurve*)cmsReadTag( profile, trcTags[c] );
        if( !trc || !cmsIsToneCurveLinear( (cmsToneCurve*)trc ) ) return false;
    }
    return true;
}

#ifdef __AVX512F__
struct Coeffs
{
    __m512 c0, c1, c2;
    __m512i i0, i1, i2;
};

Coeffs MakeCoeffs( const float* mat )
{
    Coeffs k;
    auto tile = []( float a, float b, float c )
    {
        return _mm512_setr_ps( a, b, c, 0, a, b, c, 0, a, b, c, 0, a, b, c, 0 );
    };
    k.c0 = tile( mat[0], mat[3], mat[6] );
    k.c1 = tile( mat[1], mat[4], mat[7] );
    k.c2 = tile( mat[2], mat[5], mat[8] );
    k.i0 = _mm512_setr_epi32( 0, 0, 0, 0, 4, 4, 4, 4, 8, 8, 8, 8, 12, 12, 12, 12 );
    k.i1 = _mm512_setr_epi32( 1, 1, 1, 1, 5, 5, 5, 5, 9, 9, 9, 9, 13, 13, 13, 13 );
    k.i2 = _mm512_setr_epi32( 2, 2, 2, 2, 6, 6, 6, 6, 10, 10, 10, 10, 14, 14, 14, 14 );
    return k;
}

void Store512( float* dst, __m512 v, bool nt )
{
    if( nt ) _mm512_stream_ps( dst, v );
    else _mm512_storeu_ps( dst, v );
}
#endif

#if defined __AVX2__ && defined __FMA__
struct Coeffs256
{
    __m256 c0, c1, c2;
    __m256i i0, i1, i2;
    __m256 keepAlpha;
};

Coeffs256 MakeCoeffs256( const float* mat )
{
    Coeffs256 k;
    auto tile = []( float a, float b, float c )
    {
        return _mm256_setr_ps( a, b, c, 0, a, b, c, 0 );
    };
    k.c0 = tile( mat[0], mat[3], mat[6] );
    k.c1 = tile( mat[1], mat[4], mat[7] );
    k.c2 = tile( mat[2], mat[5], mat[8] );
    k.i0 = _mm256_setr_epi32( 0, 0, 0, 0, 4, 4, 4, 4 );
    k.i1 = _mm256_setr_epi32( 1, 1, 1, 1, 5, 5, 5, 5 );
    k.i2 = _mm256_setr_epi32( 2, 2, 2, 2, 6, 6, 6, 6 );
    k.keepAlpha = _mm256_castsi256_ps( _mm256_setr_epi32( 0, 0, 0, -1, 0, 0, 0, -1 ) );
    return k;
}

void Store256( float* dst, __m256 v, bool nt )
{
    if( nt ) _mm256_stream_ps( dst, v );
    else _mm256_storeu_ps( dst, v );
}
#endif

void FloatPixels( const float* in, float* out, size_t n, const float* mat )
{
    for( size_t i = 0; i < n; i++ )
    {
        const float r = in[0], g = in[1], b = in[2];
#if defined __SSE4_1__ && defined __FMA__
        out[0] = fmaf( b, mat[2], fmaf( g, mat[1], r * mat[0] ) );
        out[1] = fmaf( b, mat[5], fmaf( g, mat[4], r * mat[3] ) );
        out[2] = fmaf( b, mat[8], fmaf( g, mat[7], r * mat[6] ) );
#else
        out[0] = mat[0]*r + mat[1]*g + mat[2]*b;
        out[1] = mat[3]*r + mat[4]*g + mat[5]*b;
        out[2] = mat[6]*r + mat[7]*g + mat[8]*b;
#endif
        out[3] = in[3];
        in += 4;
        out += 4;
    }
}

void FloatRange( const float* in, float* out, size_t n, const float* mat )
{
#if defined __AVX512F__ || ( defined __AVX2__ && defined __FMA__ )
    uintptr_t skew = ( (uintptr_t)out ) & 63;
    const bool nt = ( out != in ) && !( skew & 15 );
    if( nt && skew )
    {
        const size_t peel = std::min( ( 64 - skew ) / 16, n );
        FloatPixels( in, out, peel, mat );
        in += peel * 4;
        out += peel * 4;
        n -= peel;
    }
#endif
#ifdef __AVX512F__
    const Coeffs k = MakeCoeffs( mat );
    while( n >= 4 )
    {
        const __m512 v = _mm512_loadu_ps( in );
        __m512 o = _mm512_mul_ps( _mm512_permutexvar_ps( k.i0, v ), k.c0 );
        o = _mm512_fmadd_ps( _mm512_permutexvar_ps( k.i1, v ), k.c1, o );
        o = _mm512_fmadd_ps( _mm512_permutexvar_ps( k.i2, v ), k.c2, o );
        Store512( out, _mm512_mask_blend_ps( 0x8888, o, v ), nt );
        in += 16;
        out += 16;
        n -= 4;
    }
#endif
#if defined __AVX2__ && defined __FMA__
    const Coeffs256 k2 = MakeCoeffs256( mat );
    while( n >= 2 )
    {
        const __m256 v = _mm256_loadu_ps( in );
        __m256 o = _mm256_mul_ps( _mm256_permutevar8x32_ps( v, k2.i0 ), k2.c0 );
        o = _mm256_fmadd_ps( _mm256_permutevar8x32_ps( v, k2.i1 ), k2.c1, o );
        o = _mm256_fmadd_ps( _mm256_permutevar8x32_ps( v, k2.i2 ), k2.c2, o );
        Store256( out, _mm256_blendv_ps( o, v, k2.keepAlpha ), nt );
        in += 8;
        out += 8;
        n -= 2;
    }
#endif
    FloatPixels( in, out, n, mat );
#if defined __AVX512F__ || ( defined __AVX2__ && defined __FMA__ )
    if( nt ) _mm_sfence();
#endif
}

void HalfRange( uint16_t* data, size_t n, const float* mat )
{
#ifdef __AVX512F__
    const Coeffs k = MakeCoeffs( mat );
    while( n >= 4 )
    {
        const __m512 v = _mm512_cvtph_ps( _mm256_loadu_si256( (const __m256i*)data ) );
        __m512 o = _mm512_mul_ps( _mm512_permutexvar_ps( k.i0, v ), k.c0 );
        o = _mm512_fmadd_ps( _mm512_permutexvar_ps( k.i1, v ), k.c1, o );
        o = _mm512_fmadd_ps( _mm512_permutexvar_ps( k.i2, v ), k.c2, o );
        o = _mm512_mask_blend_ps( 0x8888, o, v );
        _mm256_storeu_si256( (__m256i*)data, _mm512_cvtps_ph( o, _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC ) );
        data += 16;
        n -= 4;
    }
#endif
#if defined __AVX2__ && defined __FMA__ && defined __F16C__
    const Coeffs256 k2 = MakeCoeffs256( mat );
    while( n >= 2 )
    {
        const __m256 v = _mm256_cvtph_ps( _mm_loadu_si128( (const __m128i*)data ) );
        __m256 o = _mm256_mul_ps( _mm256_permutevar8x32_ps( v, k2.i0 ), k2.c0 );
        o = _mm256_fmadd_ps( _mm256_permutevar8x32_ps( v, k2.i1 ), k2.c1, o );
        o = _mm256_fmadd_ps( _mm256_permutevar8x32_ps( v, k2.i2 ), k2.c2, o );
        o = _mm256_blendv_ps( o, v, k2.keepAlpha );
        _mm_storeu_si128( (__m128i*)data, _mm256_cvtps_ph( o, _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC ) );
        data += 8;
        n -= 2;
    }
#endif
    for( size_t i = 0; i < n; i++ )
    {
        auto px = (half_float::half*)data;
        const float r = float( px[0] ), g = float( px[1] ), b = float( px[2] );
        px[0] = half_float::half( mat[0]*r + mat[1]*g + mat[2]*b );
        px[1] = half_float::half( mat[3]*r + mat[4]*g + mat[5]*b );
        px[2] = half_float::half( mat[6]*r + mat[7]*g + mat[8]*b );
        data += 4;
    }
}

bool GetColorantMatrix( cmsHPROFILE profile, cmsFloat64Number out[9] )
{
    const cmsCIEXYZ* xyz[3] = {
        (const cmsCIEXYZ*)cmsReadTag( profile, cmsSigRedColorantTag ),
        (const cmsCIEXYZ*)cmsReadTag( profile, cmsSigGreenColorantTag ),
        (const cmsCIEXYZ*)cmsReadTag( profile, cmsSigBlueColorantTag )
    };
    for( auto p : xyz )
    {
        if( !p ) return false;
    }
    out[0] = xyz[0]->X; out[1] = xyz[1]->X; out[2] = xyz[2]->X;
    out[3] = xyz[0]->Y; out[4] = xyz[1]->Y; out[5] = xyz[2]->Y;
    out[6] = xyz[0]->Z; out[7] = xyz[1]->Z; out[8] = xyz[2]->Z;
    return true;
}

#if defined __SSE4_1__ && defined __FMA__
void StagePlanes( float* planes, const uint8_t* in, size_t count, const float (*lut)[256] )
{
    float* pr = planes, *pg = planes + count, *pb = planes + 2*count;
    for( size_t i = 0; i < count; i++ )
    {
        pr[i] = lut[0][in[0]];
        pg[i] = lut[1][in[1]];
        pb[i] = lut[2][in[2]];
        in += 4;
    }
}

#  ifdef __AVX512F__
template<typename Out>
void StoreShaper16( Out* dst, __m512 v, bool nt )
{
    if constexpr( std::is_same_v<Out, half_float::half> )
    {
#    ifdef __F16C__
        _mm256_storeu_si256( (__m256i*)dst, _mm512_cvtps_ph( v, _MM_FROUND_TO_NEAREST_INT ) );
#    else
        alignas( 64 ) float tmp[16];
        _mm512_store_ps( tmp, v );
        for( int i = 0; i < 16; i++ ) dst[i] = half_float::half( tmp[i] );
#    endif
    }
    else
    {
        if( nt ) _mm512_stream_ps( dst, v );
        else _mm512_storeu_ps( dst, v );
    }
}
#  endif

#  ifdef __AVX2__
template<typename Out>
void StoreShaper8( Out* dst, __m256 v, bool nt )
{
    if constexpr( std::is_same_v<Out, half_float::half> )
    {
#    ifdef __F16C__
        _mm_storeu_si128( (__m128i*)dst, _mm256_cvtps_ph( v, _MM_FROUND_TO_NEAREST_INT ) );
#    else
        alignas( 32 ) float tmp[8];
        _mm256_store_ps( tmp, v );
        for( int i = 0; i < 8; i++ ) dst[i] = half_float::half( tmp[i] );
#    endif
    }
    else
    {
        if( nt ) _mm256_stream_ps( dst, v );
        else _mm256_storeu_ps( dst, v );
    }
}
#  endif
#endif

template<typename Out>
inline void StoreShaperValue( Out* dst, float v )
{
    if constexpr( std::is_same_v<Out, half_float::half> ) *dst = half_float::half( v );
    else *dst = v;
}

template<typename Out>
void FastShaperScalar( const uint8_t* in, Out* out, size_t n, const float (*lut)[256], const float* mat )
{
    for( size_t i = 0; i < n; i++ )
    {
        const float r = lut[0][in[0]], g = lut[1][in[1]], b = lut[2][in[2]];
        in += 4;
        for( int k = 0; k < 3; k++ )
        {
#if defined __SSE4_1__ && defined __FMA__
            auto v = fmaf( mat[k*3], r, fmaf( mat[k*3+1], g, mat[k*3+2]*b ) );
#else
            auto v = mat[k*3]*r + mat[k*3+1]*g + mat[k*3+2]*b;
#endif
            v = v < 0.f ? 0.f : v;
            v = v > 1.f ? 1.f : v;
            StoreShaperValue( out++, v );
        }
        StoreShaperValue( out++, 1.f );
    }
}

template<typename Out>
void FastShaperRange( const uint8_t* in, Out* out, size_t n, const float (*lut)[256], const float* mat )
{
#if defined __SSE4_1__ && defined __FMA__
    uintptr_t skew = ( (uintptr_t)out ) & 63;
    const bool nt = !std::is_same_v<Out, half_float::half> && !( skew & 15 );
    if( nt && skew )
    {
        const size_t peel = std::min( ( 64 - skew ) / 16, n );
        FastShaperScalar<Out>( in, out, peel, lut, mat );
        in += peel * 4;
        out += peel * 4;
        n -= peel;
    }
#ifdef __AVX512F__
    const __m512 zero = _mm512_setzero_ps(), one = _mm512_set1_ps( 1.f );
    const __m512 m00 = _mm512_set1_ps( mat[0] ), m01 = _mm512_set1_ps( mat[1] ), m02 = _mm512_set1_ps( mat[2] );
    const __m512 m10 = _mm512_set1_ps( mat[3] ), m11 = _mm512_set1_ps( mat[4] ), m12 = _mm512_set1_ps( mat[5] );
    const __m512 m20 = _mm512_set1_ps( mat[6] ), m21 = _mm512_set1_ps( mat[7] ), m22 = _mm512_set1_ps( mat[8] );
    const __m512i idxOut = _mm512_setr_epi32( 0, 1, 16, 20, 4, 5, 17, 21, 8, 9, 18, 22, 12, 13, 19, 23 );
    const __m512i idxB[4] = {
        _mm512_setr_epi32( 0, 1, 2, 3, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4 ),
        _mm512_setr_epi32( 4, 5, 6, 7, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4 ),
        _mm512_setr_epi32( 8, 9, 10, 11, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4 ),
        _mm512_setr_epi32( 12, 13, 14, 15, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4 )
    };
    __m512i idxRG[4];
    for( int j = 0; j < 4; j++ )
    {
        const int b = j * 4;
        idxRG[j] = _mm512_setr_epi32( b, 16+b, 1, 1, b+1, 16+b+1, 1, 1, b+2, 16+b+2, 1, 1, b+3, 16+b+3, 1, 1 );
    }

    alignas(64) float planes512[96];
    while( n >= 32 )
    {
        StagePlanes( planes512, in, 32, lut );
        for( int h = 0; h < 2; h++ )
        {
            const __m512 r = _mm512_load_ps( planes512 + h*16 );
            const __m512 g = _mm512_load_ps( planes512 + 32 + h*16 );
            const __m512 b = _mm512_load_ps( planes512 + 64 + h*16 );

            __m512 x = _mm512_fmadd_ps( m00, r, _mm512_fmadd_ps( m01, g, _mm512_mul_ps( m02, b ) ) );
            __m512 y = _mm512_fmadd_ps( m10, r, _mm512_fmadd_ps( m11, g, _mm512_mul_ps( m12, b ) ) );
            __m512 z = _mm512_fmadd_ps( m20, r, _mm512_fmadd_ps( m21, g, _mm512_mul_ps( m22, b ) ) );
            x = _mm512_min_ps( _mm512_max_ps( x, zero ), one );
            y = _mm512_min_ps( _mm512_max_ps( y, zero ), one );
            z = _mm512_min_ps( _mm512_max_ps( z, zero ), one );

            for( int j = 0; j < 4; j++ )
            {
                const __m512 rg = _mm512_permutex2var_ps( x, idxRG[j], y );
                const __m512 bo = _mm512_mask_blend_ps( 0x00f0, _mm512_permutexvar_ps( idxB[j], z ), one );
                const __m512 v = _mm512_permutex2var_ps( rg, idxOut, bo );
                StoreShaper16( out + h*64 + j*16, v, nt );
            }
        }
        in += 128;
        out += 128;
        n -= 32;
    }
#endif

#ifdef __AVX2__
    const __m256 fone = _mm256_set1_ps( 1.f ), fzero = _mm256_setzero_ps();
    const __m256 k00 = _mm256_set1_ps( mat[0] ), k01 = _mm256_set1_ps( mat[1] ), k02 = _mm256_set1_ps( mat[2] );
    const __m256 k10 = _mm256_set1_ps( mat[3] ), k11 = _mm256_set1_ps( mat[4] ), k12 = _mm256_set1_ps( mat[5] );
    const __m256 k20 = _mm256_set1_ps( mat[6] ), k21 = _mm256_set1_ps( mat[7] ), k22 = _mm256_set1_ps( mat[8] );

    alignas(32) float planes256[48];
    while( n >= 16 )
    {
        StagePlanes( planes256, in, 16, lut );
        for( int h = 0; h < 2; h++ )
        {
            const __m256 r = _mm256_load_ps( planes256 + h*8 );
            const __m256 g = _mm256_load_ps( planes256 + 16 + h*8 );
            const __m256 b = _mm256_load_ps( planes256 + 32 + h*8 );

            __m256 x = _mm256_fmadd_ps( k00, r, _mm256_fmadd_ps( k01, g, _mm256_mul_ps( k02, b ) ) );
            __m256 y = _mm256_fmadd_ps( k10, r, _mm256_fmadd_ps( k11, g, _mm256_mul_ps( k12, b ) ) );
            __m256 z = _mm256_fmadd_ps( k20, r, _mm256_fmadd_ps( k21, g, _mm256_mul_ps( k22, b ) ) );
            x = _mm256_min_ps( _mm256_max_ps( x, fzero ), fone );
            y = _mm256_min_ps( _mm256_max_ps( y, fzero ), fone );
            z = _mm256_min_ps( _mm256_max_ps( z, fzero ), fone );

            const __m256 p0 = _mm256_unpacklo_ps( x, y );
            const __m256 p1 = _mm256_unpackhi_ps( x, y );
            const __m256 s0 = _mm256_unpacklo_ps( z, fone );
            const __m256 s1 = _mm256_unpackhi_ps( z, fone );
            const __m256 o0 = _mm256_shuffle_ps( p0, s0, _MM_SHUFFLE( 1, 0, 1, 0 ) );
            const __m256 o1 = _mm256_shuffle_ps( p0, s0, _MM_SHUFFLE( 3, 2, 3, 2 ) );
            const __m256 o2 = _mm256_shuffle_ps( p1, s1, _MM_SHUFFLE( 1, 0, 1, 0 ) );
            const __m256 o3 = _mm256_shuffle_ps( p1, s1, _MM_SHUFFLE( 3, 2, 3, 2 ) );

            Out* dst = out + h*32;
            const __m256 v0 = _mm256_permute2f128_ps( o0, o1, 0x20 );
            const __m256 v1 = _mm256_permute2f128_ps( o2, o3, 0x20 );
            const __m256 v2 = _mm256_permute2f128_ps( o0, o1, 0x31 );
            const __m256 v3 = _mm256_permute2f128_ps( o2, o3, 0x31 );
            StoreShaper8( dst + 0, v0, nt );
            StoreShaper8( dst + 8, v1, nt );
            StoreShaper8( dst + 16, v2, nt );
            StoreShaper8( dst + 24, v3, nt );
        }
        in += 64;
        out += 64;
        n -= 16;
    }
#endif
    FastShaperScalar<Out>( in, out, n, lut, mat );
    if( nt ) _mm_sfence();
#else
    FastShaperScalar<Out>( in, out, n, lut, mat );
#endif
}

void FastU8Scalar( uint8_t* data, size_t n, const float (*lut)[256], const float* mat, const uint8_t* encodeLut )
{
    const float scale = float( EncodeGrid - 1 );
    for( size_t i = 0; i < n; i++ )
    {
        const float r = lut[0][data[0]];
        const float g = lut[1][data[1]];
        const float b = lut[2][data[2]];
        float x, y, z;
#if defined __SSE4_1__ && defined __FMA__
        x = fmaf( mat[0], r, fmaf( mat[1], g, mat[2] * b ) );
        y = fmaf( mat[3], r, fmaf( mat[4], g, mat[5] * b ) );
        z = fmaf( mat[6], r, fmaf( mat[7], g, mat[8] * b ) );
#else
        x = mat[0] * r + mat[1] * g + mat[2] * b;
        y = mat[3] * r + mat[4] * g + mat[5] * b;
        z = mat[6] * r + mat[7] * g + mat[8] * b;
#endif
        x = std::min( std::max( x, 0.f ), 1.f );
        y = std::min( std::max( y, 0.f ), 1.f );
        z = std::min( std::max( z, 0.f ), 1.f );
        const uint8_t alpha = data[3];
        data[0] = encodeLut[0 * EncodeGrid + size_t( x * scale )];
        data[1] = encodeLut[1 * EncodeGrid + size_t( y * scale )];
        data[2] = encodeLut[2 * EncodeGrid + size_t( z * scale )];
        data[3] = alpha;
        data += 4;
    }
}

void FastU8Range( uint8_t* data, size_t n, const float (*lut)[256], const float* mat, const uint8_t* encodeLut )
{
#ifdef __AVX512F__
    {
    const __m512 zero = _mm512_setzero_ps();
    const __m512 one = _mm512_set1_ps( 1.f );
    const __m512 scale = _mm512_set1_ps( float( EncodeGrid - 1 ) );
    const __m512 m00 = _mm512_set1_ps( mat[0] ), m01 = _mm512_set1_ps( mat[1] ), m02 = _mm512_set1_ps( mat[2] );
    const __m512 m10 = _mm512_set1_ps( mat[3] ), m11 = _mm512_set1_ps( mat[4] ), m12 = _mm512_set1_ps( mat[5] );
    const __m512 m20 = _mm512_set1_ps( mat[6] ), m21 = _mm512_set1_ps( mat[7] ), m22 = _mm512_set1_ps( mat[8] );
    const __m512i byteMask = _mm512_set1_epi32( 0xFF );
    const __m512i alphaMask = _mm512_set1_epi32( 0xFF000000 );
    while( n >= 16 )
    {
        const __m512i p = _mm512_loadu_si512( (const void*)data );
        const __m512i ri = _mm512_and_si512( p, byteMask );
        const __m512i gi = _mm512_and_si512( _mm512_srli_epi32( p, 8 ), byteMask );
        const __m512i bi = _mm512_and_si512( _mm512_srli_epi32( p, 16 ), byteMask );
        const __m512 r = _mm512_i32gather_ps( ri, lut[0], 4 );
        const __m512 g = _mm512_i32gather_ps( gi, lut[1], 4 );
        const __m512 b = _mm512_i32gather_ps( bi, lut[2], 4 );
        __m512 x = _mm512_fmadd_ps( m00, r, _mm512_fmadd_ps( m01, g, _mm512_mul_ps( m02, b ) ) );
        __m512 y = _mm512_fmadd_ps( m10, r, _mm512_fmadd_ps( m11, g, _mm512_mul_ps( m12, b ) ) );
        __m512 z = _mm512_fmadd_ps( m20, r, _mm512_fmadd_ps( m21, g, _mm512_mul_ps( m22, b ) ) );
        x = _mm512_min_ps( _mm512_max_ps( x, zero ), one );
        y = _mm512_min_ps( _mm512_max_ps( y, zero ), one );
        z = _mm512_min_ps( _mm512_max_ps( z, zero ), one );
        const __m512i xi = _mm512_cvttps_epi32( _mm512_mul_ps( x, scale ) );
        const __m512i yi = _mm512_cvttps_epi32( _mm512_mul_ps( y, scale ) );
        const __m512i zi = _mm512_cvttps_epi32( _mm512_mul_ps( z, scale ) );
        const __m512i er = _mm512_and_si512( _mm512_i32gather_epi32( xi, encodeLut, 1 ), byteMask );
        const __m512i eg = _mm512_and_si512( _mm512_i32gather_epi32( yi, encodeLut + EncodeGrid, 1 ), byteMask );
        const __m512i eb = _mm512_and_si512( _mm512_i32gather_epi32( zi, encodeLut + 2 * EncodeGrid, 1 ), byteMask );
        __m512i out = _mm512_or_si512( er, _mm512_slli_epi32( eg, 8 ) );
        out = _mm512_or_si512( out, _mm512_slli_epi32( eb, 16 ) );
        out = _mm512_or_si512( out, _mm512_and_si512( p, alphaMask ) );
        _mm512_storeu_si512( (void*)data, out );
        data += 64;
        n -= 16;
    }
    }
#endif
#if defined __AVX2__ && defined __FMA__
    {
    const __m256 zero = _mm256_setzero_ps();
    const __m256 one = _mm256_set1_ps( 1.f );
    const __m256 scale = _mm256_set1_ps( float( EncodeGrid - 1 ) );
    const __m256 m00 = _mm256_set1_ps( mat[0] ), m01 = _mm256_set1_ps( mat[1] ), m02 = _mm256_set1_ps( mat[2] );
    const __m256 m10 = _mm256_set1_ps( mat[3] ), m11 = _mm256_set1_ps( mat[4] ), m12 = _mm256_set1_ps( mat[5] );
    const __m256 m20 = _mm256_set1_ps( mat[6] ), m21 = _mm256_set1_ps( mat[7] ), m22 = _mm256_set1_ps( mat[8] );
    const __m256i byteMask = _mm256_set1_epi32( 0xFF );
    const __m256i alphaMask = _mm256_set1_epi32( (int)0xFF000000 );
    while( n >= 8 )
    {
        const __m256i p = _mm256_loadu_si256( (const __m256i*)data );
        const __m256i ri = _mm256_and_si256( p, byteMask );
        const __m256i gi = _mm256_and_si256( _mm256_srli_epi32( p, 8 ), byteMask );
        const __m256i bi = _mm256_and_si256( _mm256_srli_epi32( p, 16 ), byteMask );
        const __m256 r = _mm256_i32gather_ps( lut[0], ri, 4 );
        const __m256 g = _mm256_i32gather_ps( lut[1], gi, 4 );
        const __m256 b = _mm256_i32gather_ps( lut[2], bi, 4 );
        __m256 x = _mm256_fmadd_ps( m00, r, _mm256_fmadd_ps( m01, g, _mm256_mul_ps( m02, b ) ) );
        __m256 y = _mm256_fmadd_ps( m10, r, _mm256_fmadd_ps( m11, g, _mm256_mul_ps( m12, b ) ) );
        __m256 z = _mm256_fmadd_ps( m20, r, _mm256_fmadd_ps( m21, g, _mm256_mul_ps( m22, b ) ) );
        x = _mm256_min_ps( _mm256_max_ps( x, zero ), one );
        y = _mm256_min_ps( _mm256_max_ps( y, zero ), one );
        z = _mm256_min_ps( _mm256_max_ps( z, zero ), one );
        const __m256i xi = _mm256_cvttps_epi32( _mm256_mul_ps( x, scale ) );
        const __m256i yi = _mm256_cvttps_epi32( _mm256_mul_ps( y, scale ) );
        const __m256i zi = _mm256_cvttps_epi32( _mm256_mul_ps( z, scale ) );
        const __m256i er = _mm256_and_si256( _mm256_i32gather_epi32( (const int*)encodeLut, xi, 1 ), byteMask );
        const __m256i eg = _mm256_and_si256( _mm256_i32gather_epi32( (const int*)( encodeLut + EncodeGrid ), yi, 1 ), byteMask );
        const __m256i eb = _mm256_and_si256( _mm256_i32gather_epi32( (const int*)( encodeLut + 2 * EncodeGrid ), zi, 1 ), byteMask );
        __m256i out = _mm256_or_si256( er, _mm256_slli_epi32( eg, 8 ) );
        out = _mm256_or_si256( out, _mm256_slli_epi32( eb, 16 ) );
        out = _mm256_or_si256( out, _mm256_and_si256( p, alphaMask ) );
        _mm256_storeu_si256( (__m256i*)data, out );
        data += 32;
        n -= 8;
    }
    }
#endif
    FastU8Scalar( data, n, lut, mat, encodeLut );
}

void CodedU8ToFloatRange( const uint8_t* in, float* out, size_t n, const float* lut, const float* mat, bool identity )
{
    constexpr float inv = 1.f / 255.f;
    for( size_t i = 0; i < n; i++ )
    {
        const float r = lut[in[0]];
        const float g = lut[256 + in[1]];
        const float b = lut[512 + in[2]];
        if( identity )
        {
            out[0] = r;
            out[1] = g;
            out[2] = b;
        }
        else
        {
#if defined __SSE4_1__ && defined __FMA__
            out[0] = fmaf( mat[0], r, fmaf( mat[1], g, mat[2] * b ) );
            out[1] = fmaf( mat[3], r, fmaf( mat[4], g, mat[5] * b ) );
            out[2] = fmaf( mat[6], r, fmaf( mat[7], g, mat[8] * b ) );
#else
            out[0] = mat[0] * r + mat[1] * g + mat[2] * b;
            out[1] = mat[3] * r + mat[4] * g + mat[5] * b;
            out[2] = mat[6] * r + mat[7] * g + mat[8] * b;
#endif
        }
        out[3] = in[3] * inv;
        in += 4;
        out += 4;
    }
}

void CodedU16ToFloatRange( const uint8_t* in, float* out, size_t n, const float* lut, const float* mat, bool identity )
{
    constexpr float inv = 1.f / 65535.f;
    constexpr size_t grid = size_t( 1 ) << 16;
    for( size_t i = 0; i < n; i++ )
    {
        const uint32_t rv = ( uint32_t( in[0] ) << 8 ) | in[1];
        const uint32_t gv = ( uint32_t( in[2] ) << 8 ) | in[3];
        const uint32_t bv = ( uint32_t( in[4] ) << 8 ) | in[5];
        const uint32_t av = ( uint32_t( in[6] ) << 8 ) | in[7];
        const float r = lut[rv];
        const float g = lut[grid + gv];
        const float b = lut[2 * grid + bv];
        if( identity )
        {
            out[0] = r;
            out[1] = g;
            out[2] = b;
        }
        else
        {
#if defined __SSE4_1__ && defined __FMA__
            out[0] = fmaf( mat[0], r, fmaf( mat[1], g, mat[2] * b ) );
            out[1] = fmaf( mat[3], r, fmaf( mat[4], g, mat[5] * b ) );
            out[2] = fmaf( mat[6], r, fmaf( mat[7], g, mat[8] * b ) );
#else
            out[0] = mat[0] * r + mat[1] * g + mat[2] * b;
            out[1] = mat[3] * r + mat[4] * g + mat[5] * b;
            out[2] = mat[6] * r + mat[7] * g + mat[8] * b;
#endif
        }
        out[3] = float( av ) * inv;
        in += 8;
        out += 4;
    }
}
}

FastIccTransform::FastIccTransform( cmsHPROFILE profileIn, cmsHPROFILE profileOut )
{
    if( !profileIn || !profileOut || !cmsIsMatrixShaper( profileIn ) || !cmsIsMatrixShaper( profileOut ) ||
        cmsIsCLUT( profileIn, IccRenderIntent, LCMS_USED_AS_INPUT ) ||
        cmsIsCLUT( profileOut, IccRenderIntent, LCMS_USED_AS_OUTPUT ) ||
        cmsChannelsOf( cmsGetColorSpace( profileIn ) ) != 3 )
    {
        return;
    }

    const cmsTagSignature trcTags[3] = { cmsSigRedTRCTag, cmsSigGreenTRCTag, cmsSigBlueTRCTag };
    for( size_t c = 0; c < 3; c++ )
    {
        const cmsToneCurve* trc = nullptr;
        if( cmsIsTag( profileIn, trcTags[c] ) )
        {
            trc = (const cmsToneCurve*)cmsReadTag( profileIn, trcTags[c] );
            if( !trc ) return;
        }
        for( int i = 0; i < 256; i++ )
        {
            m_lut[c][i] = trc ? static_cast<float>( cmsEvalToneCurveFloat( trc, i / 255.0 ) ) : i / 255.f;
        }
    }

    m_linear = HasLinearTrc( profileIn ) && HasLinearTrc( profileOut );

    cmsFloat64Number mr[9], mo[9];
    if( !GetColorantMatrix( profileIn, mr ) || !GetColorantMatrix( profileOut, mo ) ) return;

    const auto det = mo[0] * ( mo[4] * mo[8] - mo[5] * mo[7] ) -
        mo[1] * ( mo[3] * mo[8] - mo[5] * mo[6] ) +
        mo[2] * ( mo[3] * mo[7] - mo[4] * mo[6] );
    if( det < 1e-9 && det > -1e-9 ) return;

    cmsFloat64Number inv[9] = {
        ( mo[4] * mo[8] - mo[5] * mo[7] ) / det, ( mo[2] * mo[7] - mo[1] * mo[8] ) / det, ( mo[1] * mo[5] - mo[2] * mo[4] ) / det,
        ( mo[5] * mo[6] - mo[3] * mo[8] ) / det, ( mo[0] * mo[8] - mo[2] * mo[6] ) / det, ( mo[2] * mo[3] - mo[0] * mo[5] ) / det,
        ( mo[3] * mo[7] - mo[4] * mo[6] ) / det, ( mo[1] * mo[6] - mo[0] * mo[7] ) / det, ( mo[0] * mo[4] - mo[1] * mo[3] ) / det
    };
    m_matNearIdentity = true;
    for( int r = 0; r < 3; r++ )
    {
        for( int c = 0; c < 3; c++ )
        {
            const auto v = static_cast<float>(
                inv[r*3] * mr[c] + inv[r*3+1] * mr[3+c] + inv[r*3+2] * mr[6+c] );
            m_mat[r*3+c] = v;
            const float want = r == c ? 1.f : 0.f;
            if( std::fabs( v - want ) > 1e-5f ) m_matNearIdentity = false;
        }
    }
    m_valid = HasLinearTrc( profileOut );

    for( size_t c = 0; c < 3; c++ )
    {
        if( cmsIsTag( profileIn, trcTags[c] ) )
        {
            m_inTrc[c] = cmsDupToneCurve( (const cmsToneCurve*)cmsReadTag( profileIn, trcTags[c] ) );
            if( !m_inTrc[c] ) return;
        }
        if( cmsIsTag( profileOut, trcTags[c] ) )
        {
            m_outTrc[c] = cmsDupToneCurve( (const cmsToneCurve*)cmsReadTag( profileOut, trcTags[c] ) );
            if( !m_outTrc[c] ) return;
        }
        if( m_outTrc[c] && ( !cmsIsToneCurveMonotonic( m_outTrc[c] ) || cmsIsToneCurveDescending( m_outTrc[c] ) ) ) return;
    }
    m_encodeValid = true;
}

FastIccTransform::~FastIccTransform()
{
    for( auto t : m_inTrc ) if( t ) cmsFreeToneCurve( t );
    for( auto t : m_outTrc ) if( t ) cmsFreeToneCurve( t );
}

bool FastIccTransform::Run( TaskDispatch* td, uint8_t* input, float* output, size_t pixels ) const
{
    if( !m_valid ) return false;

    if( !td )
    {
        FastShaperRange( input, output, pixels, m_lut, m_mat );
    }
    else
    {
        auto size = pixels;
        while( size > 0 )
        {
            auto chunk = std::min<size_t>( size, 128 * 1024 );
            td->Queue( [this, input, output, chunk] {
                FastShaperRange( input, output, chunk, m_lut, m_mat );
            } );
            input += chunk * 4;
            output += chunk * 4;
            size -= chunk;
        }
        td->Sync();
    }
    return true;
}

bool FastIccTransform::RunToHalf( TaskDispatch* td, const uint8_t* input, uint16_t* output, size_t pixels ) const
{
    if( !m_valid ) return false;

    auto* out = reinterpret_cast<half_float::half*>( output );
    if( !td )
    {
        FastShaperRange( input, out, pixels, m_lut, m_mat );
    }
    else
    {
        auto size = pixels;
        while( size > 0 )
        {
            const auto chunk = std::min<size_t>( size, 128 * 1024 );
            td->Queue( [input, out, chunk, this] {
                FastShaperRange( input, out, chunk, m_lut, m_mat );
            } );
            input += chunk * 4;
            out += chunk * 4;
            size -= chunk;
        }
        td->Sync();
    }
    return true;
}

bool FastIccTransform::RunFloat( TaskDispatch* td, const float* input, float* output, size_t pixels ) const
{
    if( !SupportsFloat() ) return false;

    if( !td )
    {
        FloatRange( input, output, pixels, m_mat );
    }
    else
    {
        auto size = pixels;
        while( size > 0 )
        {
            auto chunk = std::min<size_t>( size, 128 * 1024 );
            td->Queue( [this, input, output, chunk] {
                FloatRange( input, output, chunk, m_mat );
            } );
            input += chunk * 4;
            output += chunk * 4;
            size -= chunk;
        }
        td->Sync();
    }
    return true;
}

bool FastIccTransform::RunHalf( TaskDispatch* td, uint16_t* data, size_t pixels ) const
{
    if( !QueueHalf( td, data, pixels ) ) return false;
    if( td ) td->Sync();
    return true;
}

bool FastIccTransform::QueueHalf( TaskDispatch* td, uint16_t* data, size_t pixels ) const
{
    if( !SupportsFloat() ) return false;

    if( !td )
    {
        HalfRange( data, pixels, m_mat );
    }
    else
    {
        auto size = pixels;
        while( size > 0 )
        {
            auto chunk = std::min<size_t>( size, 32 * 1024 );
            td->Queue( [this, data, chunk] {
                HalfRange( data, chunk, m_mat );
            } );
            data += chunk * 4;
            size -= chunk;
        }
    }
    return true;
}

bool FastIccTransform::BuildEncodeLut()
{
    if( m_encodeLutBuilt ) return true;
    if( !m_encodeValid ) return false;

    m_encodeLut.resize( 3 * EncodeGrid + 4 );
    for( size_t c = 0; c < 3; c++ )
    {
        float bounds[256];
        for( size_t v = 0; v < 256; v++ )
        {
            auto coded = v / 255.f;
            bounds[v] = m_outTrc[c] ?
                static_cast<float>( cmsEvalToneCurveFloat( m_outTrc[c], coded ) ) : coded;
            bounds[v] = std::min( std::max( bounds[v], 0.f ), 1.f );
        }
        auto dst = m_encodeLut.data() + c * EncodeGrid;
        size_t v = 0;
        for( size_t j = 0; j < EncodeGrid; j++ )
        {
            const float x = j / float( EncodeGrid - 1 );
            const size_t prev = v;
            while( v + 1 < 256 && x > 0.5f * ( bounds[v] + bounds[v+1] ) ) v++;
            // An output band narrower than one grid cell ( pure-gamma TRCs squeeze the darkest codes
            // below cell width ) makes the walk jump past that code and the LUT would never emit it,
            // crushing deep shadows. Refuse the coded path instead; the caller falls back to lcms
            if( v > prev + 1 ) return false;
            dst[j] = static_cast<uint8_t>( v );
        }
        if( v < 255 ) return false; // top band likewise unreachable at this resolution
    }

    m_encodeLutBuilt = true;
    return true;
}

bool FastIccTransform::PrepareCoded( int bits )
{
    m_ready = false;
    if( !m_encodeValid || bits < 8 || bits > 16 ) return false;
    if( m_codedBits == bits ) { m_ready = true; return true; }
    // Drop the depth stamp before rebuilding: a throwing resize below would otherwise leave m_codedBits
    // describing a layout the buffers no longer have, and a later call for the same depth would mark
    // those stale (or empty) LUTs ready.
    m_codedBits = 0;

    const size_t grid = size_t( 1 ) << bits;
    const size_t stride = grid + 2;
    m_codedLut.resize( 3 * stride );
    for( size_t c = 0; c < 3; c++ )
    {
        const auto max = double( grid - 1 );
        auto row = m_codedLut.data() + c * stride + 1;
        for( size_t k = 0; k < grid; k++ )
        {
            row[k] = m_inTrc[c] ?
                static_cast<float>( cmsEvalToneCurveFloat( m_inTrc[c], double( k ) / max ) ) : k / max;
        }
        row[-1] = row[0];
        row[grid] = row[grid - 1];
    }

    if( !BuildEncodeLut() ) return false;

    m_codedBits = bits;
    m_ready = true;
    return true;
}

namespace
{
void CodedToU8Range( const float* in, uint8_t* out, size_t n, int bits, const float* codedLut,
                     const uint8_t* encodeLut, const float* mat )
{
    const size_t grid = size_t( 1 ) << bits;
    const size_t stride = grid + 2;
    const float scale = float( grid - 1 );
    const float rkMax = float( grid - 1 );
    for( size_t i = 0; i < n; i++ )
    {
        float v[3];
        for( int c = 0; c < 3; c++ )
        {
            const float f = std::min( std::max( in[c], 0.f ), 1.f );
            const float pos = f * scale;
            const float rk = std::min( std::max( std::nearbyintf( pos ), 0.f ), rkMax );
            const float* p = codedLut + c * stride + 1 + size_t( rk );
            // Lerp towards whichever node pos fell past: below rk the slope runs p[-1] -> p[0],
            // so reusing the upward difference would mirror the sample away from pos.
            const float d = pos - rk;
            v[c] = p[0] + d * ( d >= 0 ? p[1] - p[0] : p[0] - p[-1] );
        }
        for( int r = 0; r < 3; r++ )
        {
            float x = mat[r*3] * v[0] + mat[r*3+1] * v[1] + mat[r*3+2] * v[2];
            x = std::min( std::max( x, 0.f ), 1.f );
            out[r] = encodeLut[size_t( r ) * EncodeGrid + size_t( x * ( EncodeGrid - 1 ) )];
        }
        const float a = std::min( std::max( in[3], 0.f ), 1.f );
        out[3] = static_cast<uint8_t>( std::lroundf( 255.f * a ) );
        in += 4;
        out += 4;
    }
}
}

bool FastIccTransform::RunCodedToU8( TaskDispatch* td, const float* input, uint8_t* output, size_t pixels ) const
{
    if( !m_ready ) return false;

    const int bits = m_codedBits;
    if( !td )
    {
        CodedToU8Range( input, output, pixels, bits, m_codedLut.data(), m_encodeLut.data(), m_mat );
    }
    else
    {
        auto size = pixels;
        while( size > 0 )
        {
            auto chunk = std::min<size_t>( size, 256 * 1024 );
            td->Queue( [this, input, output, chunk, bits] {
                CodedToU8Range( input, output, chunk, bits, m_codedLut.data(), m_encodeLut.data(), m_mat );
            } );
            input += chunk * 4;
            output += chunk * 4;
            size -= chunk;
        }
        td->Sync();
    }
    return true;
}

bool FastIccTransform::PrepareCodedInput( int bits )
{
    if( !m_valid ) return false;
    if( bits != 8 && bits != 16 ) return false;
    if( m_codedInputBits == bits ) return true;
    m_codedInputBits = 0;

    const size_t grid = size_t( 1 ) << bits;
    const float inv = 1.f / float( grid - 1 );
    m_codedInputLut.resize( 3 * grid );
    for( size_t c = 0; c < 3; c++ )
    {
        auto row = m_codedInputLut.data() + c * grid;
        for( size_t k = 0; k < grid; k++ )
        {
            const float v = float( k ) * inv;
            row[k] = m_inTrc[c] ? static_cast<float>( cmsEvalToneCurveFloat( m_inTrc[c], v ) ) : v;
        }
    }
    m_codedInputBits = bits;
    return true;
}

bool FastIccTransform::RunCodedInput( TaskDispatch* td, const void* input, int bits, float* output, size_t pixels ) const
{
    if( !m_valid || m_codedInputBits != bits ) return false;

    const auto* lut = m_codedInputLut.data();
    const auto run = [lut, mat = m_mat, identity = m_matNearIdentity, bits]( const void* src, float* dst, size_t n )
    {
        if( bits == 8 ) CodedU8ToFloatRange( (const uint8_t*)src, dst, n, lut, mat, identity );
        else CodedU16ToFloatRange( (const uint8_t*)src, dst, n, lut, mat, identity );
    };

    if( !td )
    {
        run( input, output, pixels );
    }
    else
    {
        const auto* in = (const uint8_t*)input;
        auto size = pixels;
        while( size > 0 )
        {
            const auto chunk = std::min<size_t>( size, 32 * 1024 );
            td->Queue( [in, output, chunk, run] { run( in, output, chunk ); } );
            in += chunk * ( bits == 8 ? 4 : 8 );
            output += chunk * 4;
            size -= chunk;
        }
        td->Sync();
    }
    return true;
}

bool FastIccTransform::PrepareU8()
{
    m_u8Ready = false;
    m_u8Identity = false;
    if( !BuildEncodeLut() ) return false;
    m_u8Ready = true;

    float lmin[3], lmax[3];
    for( size_t c = 0; c < 3; c++ )
    {
        lmin[c] = lmax[c] = m_lut[c][0];
        for( size_t v = 1; v < 256; v++ )
        {
            lmin[c] = std::min( lmin[c], m_lut[c][v] );
            lmax[c] = std::max( lmax[c], m_lut[c][v] );
        }
    }

    bool identity = true;
    const double scale = double( EncodeGrid - 1 );
    for( size_t r = 0; r < 3 && identity; r++ )
    {
        double offMin = 0, offMax = 0;
        for( size_t c = 0; c < 3; c++ )
        {
            if( c == r ) continue;
            const double a = m_mat[r*3+c] * lmin[c];
            const double b = m_mat[r*3+c] * lmax[c];
            offMin += std::min( a, b );
            offMax += std::max( a, b );
        }
        const double diag = m_mat[r*3+r];
        for( size_t v = 0; v < 256; v++ )
        {
            const double lo = std::min( std::max( diag * m_lut[r][v] + offMin, 0.0 ), 1.0 );
            const double hi = std::min( std::max( diag * m_lut[r][v] + offMax, 0.0 ), 1.0 );
            const size_t i0 = size_t( std::max( lo * scale - 0.01, 0.0 ) );
            const size_t i1 = std::min( size_t( hi * scale + 0.01 ), EncodeGrid - 1 );
            const auto enc = m_encodeLut.data() + r * EncodeGrid;
            if( enc[i0] != v || enc[i1] != v )
            {
                identity = false;
                break;
            }
        }
    }
    m_u8Identity = identity;
    return true;
}

bool FastIccTransform::RunU8( TaskDispatch* td, uint8_t* data, size_t pixels ) const
{
    if( !QueueU8( td, data, pixels ) ) return false;
    if( td ) td->Sync();
    return true;
}

bool FastIccTransform::QueueU8( TaskDispatch* td, uint8_t* data, size_t pixels ) const
{
    if( !m_u8Ready ) return false;

    if( !td )
    {
        FastU8Range( data, pixels, m_lut, m_mat, m_encodeLut.data() );
    }
    else
    {
        auto size = pixels;
        while( size > 0 )
        {
            auto chunk = std::min<size_t>( size, 32 * 1024 );
            td->Queue( [this, data, chunk] {
                FastU8Range( data, chunk, m_lut, m_mat, m_encodeLut.data() );
            } );
            data += chunk * 4;
            size -= chunk;
        }
    }
    return true;
}
