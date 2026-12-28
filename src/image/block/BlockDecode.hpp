#pragma once

#include <stdint.h>

#include "image/block/BlockFormat.hpp"

bool DecodeSurface( const CompressedSurface& surface, uint8_t* rgba, uint32_t pitch );
bool DecodeBlockRow( BlockFormat format, const uint8_t* blockRow, uint32_t width, uint32_t rows, uint8_t* rgba, uint32_t pitch );
