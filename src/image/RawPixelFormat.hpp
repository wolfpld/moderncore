#pragma once

#include <stddef.h>
#include <stdint.h>

inline void UnpremultiplyAlpha( uint8_t* rgba, uint32_t width, uint32_t height )
{
    const size_t pixels = size_t( width ) * height;
    for( size_t i = 0; i < pixels; ++i )
    {
        uint8_t* p = rgba + i * 4;
        const uint32_t a = p[3];
        if( a == 0 )
        {
            p[0] = 0;
            p[1] = 0;
            p[2] = 0;
            continue;
        }
        if( a == 255 ) continue;
        for( int c = 0; c < 3; ++c )
        {
            const uint32_t v = ( uint32_t( p[c] ) * 255 + a / 2 ) / a;
            p[c] = uint8_t( v > 255 ? 255 : v );
        }
    }
}
