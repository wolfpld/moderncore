#pragma once

#include <stddef.h>
#include <stdint.h>

enum class BlockFormat : uint8_t
{
    BC1,
    BC1_RGB,
    BC2,
    BC3,
    BC4,
    BC4_SNORM,
    BC5,
    BC5_SNORM,
    BC6H_UFLOAT,
    BC6H_SFLOAT,
    BC7,
    ETC1_RGB8,
    ETC2_RGB8,
    ETC2_RGB8_A1,
    ETC2_RGBA8,
    ETC2_R11,
    ETC2_RG11,
    ETC2_R11_SNORM,
    ETC2_RG11_SNORM,
    ASTC_4x4_UNORM,
    ASTC_4x4_SRGB,
    ASTC_4x4_SFLOAT,
    ASTC_5x4_UNORM,
    ASTC_5x4_SRGB,
    ASTC_5x4_SFLOAT,
    ASTC_5x5_UNORM,
    ASTC_5x5_SRGB,
    ASTC_5x5_SFLOAT,
    ASTC_6x5_UNORM,
    ASTC_6x5_SRGB,
    ASTC_6x5_SFLOAT,
    ASTC_6x6_UNORM,
    ASTC_6x6_SRGB,
    ASTC_6x6_SFLOAT,
    ASTC_8x5_UNORM,
    ASTC_8x5_SRGB,
    ASTC_8x5_SFLOAT,
    ASTC_8x6_UNORM,
    ASTC_8x6_SRGB,
    ASTC_8x6_SFLOAT,
    ASTC_8x8_UNORM,
    ASTC_8x8_SRGB,
    ASTC_8x8_SFLOAT,
    ASTC_10x5_UNORM,
    ASTC_10x5_SRGB,
    ASTC_10x5_SFLOAT,
    ASTC_10x6_UNORM,
    ASTC_10x6_SRGB,
    ASTC_10x6_SFLOAT,
    ASTC_10x8_UNORM,
    ASTC_10x8_SRGB,
    ASTC_10x8_SFLOAT,
    ASTC_10x10_UNORM,
    ASTC_10x10_SRGB,
    ASTC_10x10_SFLOAT,
    ASTC_12x10_UNORM,
    ASTC_12x10_SRGB,
    ASTC_12x10_SFLOAT,
    ASTC_12x12_UNORM,
    ASTC_12x12_SRGB,
    ASTC_12x12_SFLOAT,
};

enum class Channels : uint8_t
{
    R,
    RG,
    RGB,
    RGBA,
};

enum class PixelFormat : uint8_t
{
    RGBA8,
    RGBA16F,
};

struct BlockFormatDesc
{
    uint8_t blockW;
    uint8_t blockH;
    uint8_t bytesPerBlock;
    Channels channels;
    PixelFormat pixelFormat;
};

struct CompressedSurface
{
    uint32_t width;
    uint32_t height;
    BlockFormat format;
    const uint8_t* blocks;
    size_t size;
    size_t rowPitch;
};

enum class AstcMode : uint8_t
{
    UNorm,
    SRGB,
    SFloat,
};

BlockFormat AstcFormat( uint32_t footprintIndex, AstcMode mode );

bool IsValidBlockFormat( BlockFormat format );
const BlockFormatDesc& Describe( BlockFormat format );
size_t BlockRowPitch( const BlockFormatDesc& desc, uint32_t width );
bool ValidateSurface( const CompressedSurface& surface );
