#pragma once

#include <stdint.h>

// EXIF orientation values: 0 and 1 are identical (top-left), 2..8 are the
// remaining dihedral transforms. Orientation is applied at draw time by mapping
// display-space geometry to stored-space texture coordinates.
namespace Orientation
{
    [[nodiscard]] inline int Normalize( int orientation )
    {
        return orientation >= 2 && orientation <= 8 ? orientation : 1;
    }

    [[nodiscard]] inline bool SwapsAxes( int orientation )
    {
        return orientation >= 5 && orientation <= 8;
    }

    [[nodiscard]] inline uint32_t DisplayWidth( uint32_t width, uint32_t height, int orientation )
    {
        return SwapsAxes( orientation ) ? height : width;
    }

    [[nodiscard]] inline uint32_t DisplayHeight( uint32_t width, uint32_t height, int orientation )
    {
        return SwapsAxes( orientation ) ? width : height;
    }

    [[nodiscard]] inline int Inverse( int orientation )
    {
        if( orientation == 6 ) return 8;
        if( orientation == 8 ) return 6;
        return orientation;
    }

    // Maps (x, y) from stored pixel space into display pixel space.
    inline void MapPoint( int orientation, float width, float height, float x, float y, float& outX, float& outY )
    {
        switch( orientation )
        {
        case 1: outX = x;          outY = y;          break;
        case 2: outX = width - x;  outY = y;          break;
        case 3: outX = width - x;  outY = height - y; break;
        case 4: outX = x;          outY = height - y; break;
        case 5: outX = y;          outY = x;          break;
        case 6: outX = height - y; outY = x;          break;
        case 7: outX = height - y; outY = width - x;  break;
        case 8: outX = y;          outY = width - x;  break;
        default: outX = x;         outY = y;          break;
        }
    }

    // Maps an axis-aligned rectangle from stored pixel space into display pixel space.
    inline void MapRect( int orientation, float width, float height, float x0, float y0, float x1, float y1, float& outX0, float& outY0, float& outX1, float& outY1 )
    {
        float ax, ay, bx, by;
        MapPoint( orientation, width, height, x0, y0, ax, ay );
        MapPoint( orientation, width, height, x1, y1, bx, by );
        outX0 = ax < bx ? ax : bx;
        outX1 = ax < bx ? bx : ax;
        outY0 = ay < by ? ay : by;
        outY1 = ay < by ? by : ay;
    }

    // Maps a display-space local corner in [0,1]^2 into stored-space texture UV.
    inline void MapUv( int orientation, float x, float y, float& outX, float& outY )
    {
        MapPoint( Inverse( orientation ), 1.0f, 1.0f, x, y, outX, outY );
    }
}
