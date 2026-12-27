#pragma once

#include <stddef.h>
#include <stdint.h>

// Builds a minimal little-endian TIFF/EXIF block with only the Orientation tag
// (0x0112), suitable for a PNG eXIf chunk.
inline void BuildExifOrientation( int orientation, uint8_t* out )
{
    out[0] = 0x49; // "II"
    out[1] = 0x49;
    out[2] = 0x2A; // TIFF magic 42
    out[3] = 0x00;
    out[4] = 0x08; // IFD0 offset
    out[5] = 0x00;
    out[6] = 0x00;
    out[7] = 0x00;
    out[8] = 0x01; // IFD entry count
    out[9] = 0x00;
    out[10] = 0x12; // Orientation tag 0x0112
    out[11] = 0x01;
    out[12] = 0x03; // SHORT
    out[13] = 0x00;
    out[14] = 0x01; // count
    out[15] = 0x00;
    out[16] = 0x00;
    out[17] = 0x00;
    out[18] = uint8_t( orientation );
    out[19] = 0x00;
    out[20] = 0x00;
    out[21] = 0x00;
    out[22] = 0x00; // next IFD offset
    out[23] = 0x00;
    out[24] = 0x00;
    out[25] = 0x00;
}

constexpr size_t ExifOrientationSize = 26;
