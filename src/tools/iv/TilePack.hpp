#pragma once

#include <cstdint>

namespace TilePack
{
    [[nodiscard]] uint32_t PackBound( uint32_t pitch, uint32_t bpp );

    uint32_t Pack( const void* tile, uint32_t pitch, uint32_t bpp, uint8_t* out, uint32_t outCap );

    void Unpack( const uint8_t* blob, uint32_t blobSize, uint8_t* dst, uint8_t* temp, uint32_t pitch, uint32_t bpp );
}
