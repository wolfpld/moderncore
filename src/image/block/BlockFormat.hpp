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

bool IsValidBlockFormat( BlockFormat format );
const BlockFormatDesc& Describe( BlockFormat format );
size_t BlockRowPitch( const BlockFormatDesc& desc, uint32_t width );
bool ValidateSurface( const CompressedSurface& surface );
