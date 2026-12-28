#pragma once

#include <stddef.h>
#include <stdint.h>

enum class BlockFormat : uint8_t
{
    BC1,
    BC3,
    BC4,
    BC5,
    BC7,
};

enum class Channels : uint8_t
{
    R,
    RG,
    RGB,
    RGBA,
};

struct BlockFormatDesc
{
    uint8_t blockW;
    uint8_t blockH;
    uint8_t bytesPerBlock;
    Channels channels;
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
