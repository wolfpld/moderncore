#pragma once

#include <algorithm>
#include <cairo.h>
#include <climits>
#include <stdint.h>

#if defined __AVX512F__ || defined __AVX2__
#  include <immintrin.h>
#endif

#include "util/Bitmap.hpp"

inline uint32_t CairoPixelToRgba( uint32_t px )
{
    const uint32_t a = px >> 24;
    if( a == 0 ) return 0;

    uint32_t r = ( px >> 16 ) & 0xFF;
    uint32_t g = ( px >> 8 ) & 0xFF;
    uint32_t b = px & 0xFF;
    if( a != 255 )
    {
        r = std::min( 255u, ( r * 255u + a / 2 ) / a );
        g = std::min( 255u, ( g * 255u + a / 2 ) / a );
        b = std::min( 255u, ( b * 255u + a / 2 ) / a );
    }
    return ( a << 24 ) | ( b << 16 ) | ( g << 8 ) | r;
}

#if defined __AVX512F__
inline void CairoRowAvx512( const uint8_t* src, uint8_t* dst, int width )
{
    const __m512i zero = _mm512_setzero_si512();
    const __m512i ff = _mm512_set1_epi32( 0xFF );
    const __m512i alphaMask = _mm512_set1_epi32( 0xFF000000 );
    const __m512i greenMask = _mm512_set1_epi32( 0xFF00 );
    const __m512i redMask = _mm512_set1_epi32( 0xFF0000 );
    const __m512i full = _mm512_set1_epi32( 0xFF );
    const __m512 v255 = _mm512_set1_ps( 255.f );

    int x = 0;
    for( ; x + 16 <= width; x += 16 )
    {
        const __m512i v = _mm512_loadu_si512( src + size_t( x ) * 4 );
        const __m512i a = _mm512_srli_epi32( v, 24 );

        if( _mm512_cmpeq_epi32_mask( a, full ) == 0xFFFF )
        {
            const __m512i out = _mm512_or_si512(
                _mm512_and_si512( v, alphaMask ),
                _mm512_or_si512(
                    _mm512_slli_epi32( _mm512_and_si512( v, ff ), 16 ),
                    _mm512_or_si512(
                        _mm512_and_si512( v, greenMask ),
                        _mm512_srli_epi32( _mm512_and_si512( v, redMask ), 16 )
                    )
                )
            );
            _mm512_storeu_si512( dst + size_t( x ) * 4, out );
            continue;
        }
        if( _mm512_cmpeq_epi32_mask( a, zero ) == 0xFFFF )
        {
            _mm512_storeu_si512( dst + size_t( x ) * 4, zero );
            continue;
        }

        const __m512i aSafe = _mm512_max_epi32( a, _mm512_set1_epi32( 1 ) );
        const __m512 vf = _mm512_cvtepi32_ps( aSafe );
        const __m512 hf = _mm512_cvtepi32_ps( _mm512_srli_epi32( a, 1 ) );
        const __mmask16 nz = _mm512_cmpneq_epi32_mask( a, zero );

        const auto unpremultiply = [&]( __m512i c )
        {
            __m512 q = _mm512_mul_ps( _mm512_cvtepi32_ps( c ), v255 );
            q = _mm512_add_ps( q, hf );
            q = _mm512_div_ps( q, vf );
            q = _mm512_min_ps( q, v255 );
            return _mm512_maskz_cvttps_epi32( nz, q );
        };

        const __m512i r = unpremultiply( _mm512_and_si512( _mm512_srli_epi32( v, 16 ), ff ) );
        const __m512i g = unpremultiply( _mm512_and_si512( _mm512_srli_epi32( v, 8 ), ff ) );
        const __m512i b = unpremultiply( _mm512_and_si512( v, ff ) );
        const __m512i out = _mm512_or_si512(
            _mm512_slli_epi32( a, 24 ),
            _mm512_or_si512(
                _mm512_slli_epi32( b, 16 ),
                _mm512_or_si512( _mm512_slli_epi32( g, 8 ), r )
            )
        );
        _mm512_storeu_si512( dst + size_t( x ) * 4, out );
    }

    for( ; x < width; x++ )
    {
        *reinterpret_cast<uint32_t*>( dst + size_t( x ) * 4 ) = CairoPixelToRgba( *reinterpret_cast<const uint32_t*>( src + size_t( x ) * 4 ) );
    }
}
#endif

#if defined __AVX2__
inline void CairoRowAvx2( const uint8_t* src, uint8_t* dst, int width )
{
    const __m256i zero = _mm256_setzero_si256();
    const __m256i ff = _mm256_set1_epi32( 0xFF );
    const __m256i alphaMask = _mm256_set1_epi32( 0xFF000000 );
    const __m256i greenMask = _mm256_set1_epi32( 0xFF00 );
    const __m256i redMask = _mm256_set1_epi32( 0xFF0000 );
    const __m256i full = _mm256_set1_epi32( 0xFF );
    const __m256 v255 = _mm256_set1_ps( 255.f );

    int x = 0;
    for( ; x + 8 <= width; x += 8 )
    {
        const __m256i v = _mm256_loadu_si256( reinterpret_cast<const __m256i*>( src + size_t( x ) * 4 ) );
        const __m256i a = _mm256_srli_epi32( v, 24 );

        if( _mm256_movemask_epi8( _mm256_cmpeq_epi32( a, full ) ) == -1 )
        {
            const __m256i out = _mm256_or_si256(
                _mm256_and_si256( v, alphaMask ),
                _mm256_or_si256(
                    _mm256_slli_epi32( _mm256_and_si256( v, ff ), 16 ),
                    _mm256_or_si256(
                        _mm256_and_si256( v, greenMask ),
                        _mm256_srli_epi32( _mm256_and_si256( v, redMask ), 16 )
                    )
                )
            );
            _mm256_storeu_si256( reinterpret_cast<__m256i*>( dst + size_t( x ) * 4 ), out );
            continue;
        }
        if( _mm256_movemask_epi8( _mm256_cmpeq_epi32( a, zero ) ) == -1 )
        {
            _mm256_storeu_si256( reinterpret_cast<__m256i*>( dst + size_t( x ) * 4 ), zero );
            continue;
        }

        const __m256i aSafe = _mm256_max_epi32( a, _mm256_set1_epi32( 1 ) );
        const __m256 vf = _mm256_cvtepi32_ps( aSafe );
        const __m256 hf = _mm256_cvtepi32_ps( _mm256_srli_epi32( a, 1 ) );
        const __m256i nz = _mm256_cmpgt_epi32( a, zero );

        const auto unpremultiply = [&]( __m256i c )
        {
            __m256 q = _mm256_mul_ps( _mm256_cvtepi32_ps( c ), v255 );
            q = _mm256_add_ps( q, hf );
            q = _mm256_div_ps( q, vf );
            q = _mm256_min_ps( q, v255 );
            return _mm256_and_si256( _mm256_cvttps_epi32( q ), nz );
        };

        const __m256i r = unpremultiply( _mm256_and_si256( _mm256_srli_epi32( v, 16 ), ff ) );
        const __m256i g = unpremultiply( _mm256_and_si256( _mm256_srli_epi32( v, 8 ), ff ) );
        const __m256i b = unpremultiply( _mm256_and_si256( v, ff ) );
        const __m256i out = _mm256_or_si256(
            _mm256_slli_epi32( a, 24 ),
            _mm256_or_si256(
                _mm256_slli_epi32( b, 16 ),
                _mm256_or_si256( _mm256_slli_epi32( g, 8 ), r )
            )
        );
        _mm256_storeu_si256( reinterpret_cast<__m256i*>( dst + size_t( x ) * 4 ), out );
    }

    for( ; x < width; x++ )
    {
        *reinterpret_cast<uint32_t*>( dst + size_t( x ) * 4 ) = CairoPixelToRgba( *reinterpret_cast<const uint32_t*>( src + size_t( x ) * 4 ) );
    }
}
#endif

// Converts a premultiplied CAIRO_FORMAT_ARGB32 surface to a straight-alpha RGBA Bitmap.
inline std::unique_ptr<Bitmap> CairoToBitmap( cairo_surface_t* surface )
{
    cairo_surface_flush( surface );

    const int width = cairo_image_surface_get_width( surface );
    const int height = cairo_image_surface_get_height( surface );
    const int stride = cairo_image_surface_get_stride( surface );
    const uint8_t* src = cairo_image_surface_get_data( surface );
    if( width <= 0 || height <= 0 || width > INT_MAX / 4 || !src ) return nullptr;

    const size_t pitch = size_t( stride );
    if( pitch < size_t( width ) * 4 ) return nullptr;

    auto img = std::make_unique<Bitmap>( uint32_t( width ), uint32_t( height ) );

    for( int y = 0; y < height; y++ )
    {
        const uint8_t* row = src + size_t( y ) * pitch;
        uint8_t* dst = img->Data() + size_t( y ) * size_t( width ) * 4;

#if defined __AVX512F__
        CairoRowAvx512( row, dst, width );
#elif defined __AVX2__
        CairoRowAvx2( row, dst, width );
#else
        for( int x = 0; x < width; x++ )
        {
            *reinterpret_cast<uint32_t*>( dst + size_t( x ) * 4 ) = CairoPixelToRgba( *reinterpret_cast<const uint32_t*>( row + size_t( x ) * 4 ) );
        }
#endif
    }

    return img;
}
