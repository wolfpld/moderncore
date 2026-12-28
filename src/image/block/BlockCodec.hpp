#pragma once

#include <stdint.h>

#include "image/block/BlockFormat.hpp"

void DecodeBcBlock( BlockFormat format, const uint8_t* block, uint32_t* dst, uint32_t width );
void DecodeEtcBlock( BlockFormat format, const uint8_t* block, uint32_t* dst, uint32_t width );
