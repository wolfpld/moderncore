#pragma once

#include <stddef.h>

#include "contrib/half.hpp"

#if defined __F16C__
#  include <x86intrin.h>
#endif

namespace HalfConv
{

static inline void FloatToHalf( const float* src, half_float::half* dst, size_t sz )
{
#ifdef __F16C__
  #ifdef __AVX512F__
    while( sz >= 16 )
    {
        __m512 f = _mm512_loadu_ps( src );
        __m256i h = _mm512_cvtps_ph( f, _MM_FROUND_TO_NEAREST_INT );
        _mm256_storeu_si256( (__m256i*)dst, h );
        src += 16;
        dst += 16;
        sz -= 16;
    }
  #endif
  #ifdef __AVX2__
    while( sz >= 8 )
    {
        __m256 f = _mm256_loadu_ps( src );
        __m128i h = _mm256_cvtps_ph( f, _MM_FROUND_TO_NEAREST_INT );
        _mm_storeu_si128( (__m128i*)dst, h );
        src += 8;
        dst += 8;
        sz -= 8;
    }
  #endif
#endif

    while( sz-- > 0 )
    {
        *dst++ = half_float::half( *src++ );
    }
}

static inline void HalfToFloat( const half_float::half* src, float* dst, size_t sz )
{
#ifdef __F16C__
  #ifdef __AVX512F__
    while( sz >= 16 )
    {
        __m256i h = _mm256_loadu_si256( (const __m256i*)src );
        __m512 f = _mm512_cvtph_ps( h );
        _mm512_storeu_ps( dst, f );
        src += 16;
        dst += 16;
        sz -= 16;
    }
  #endif
  #ifdef __AVX2__
    while( sz >= 8 )
    {
        __m128i h = _mm_loadu_si128( (const __m128i*)src );
        __m256 f = _mm256_cvtph_ps( h );
        _mm256_storeu_ps( dst, f );
        src += 8;
        dst += 8;
        sz -= 8;
    }
  #endif
#endif

    while( sz-- > 0 )
    {
        *dst++ = *src++;
    }
}

} // namespace HalfConv
