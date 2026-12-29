#pragma once

#include <algorithm>
#include <cairo.h>
#include <climits>
#include <stdint.h>

#include "util/Bitmap.hpp"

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
    auto dst = reinterpret_cast<uint32_t*>( img->Data() );

    for( int y = 0; y < height; y++ )
    {
        const uint8_t* row = src + size_t( y ) * pitch;
        for( int x = 0; x < width; x++ )
        {
            const uint32_t px = *reinterpret_cast<const uint32_t*>( row + size_t( x ) * 4 );
            const uint32_t a = px >> 24;
            if( a == 0 )
            {
                *dst++ = 0;
            }
            else
            {
                uint32_t r = ( px >> 16 ) & 0xFF;
                uint32_t g = ( px >> 8 ) & 0xFF;
                uint32_t b = px & 0xFF;
                if( a != 255 )
                {
                    r = std::min( 255u, ( r * 255u + a / 2 ) / a );
                    g = std::min( 255u, ( g * 255u + a / 2 ) / a );
                    b = std::min( 255u, ( b * 255u + a / 2 ) / a );
                }
                *dst++ = ( a << 24 ) | ( b << 16 ) | ( g << 8 ) | r;
            }
        }
    }

    return img;
}
