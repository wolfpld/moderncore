#include <assert.h>

#include "image/block/BlockFormat.hpp"

static constexpr BlockFormatDesc g_blockFormatDesc[] = {
    { 4, 4, 8,  Channels::RGBA, PixelFormat::RGBA8 },    // BC1
    { 4, 4, 8,  Channels::RGB,  PixelFormat::RGBA8 },    // BC1 RGB
    { 4, 4, 16, Channels::RGBA, PixelFormat::RGBA8 },    // BC2
    { 4, 4, 16, Channels::RGBA, PixelFormat::RGBA8 },    // BC3
    { 4, 4, 8,  Channels::R,    PixelFormat::RGBA8 },    // BC4
    { 4, 4, 8,  Channels::R,    PixelFormat::RGBA8 },    // BC4 SNORM
    { 4, 4, 16, Channels::RG,   PixelFormat::RGBA8 },    // BC5
    { 4, 4, 16, Channels::RG,   PixelFormat::RGBA8 },    // BC5 SNORM
    { 4, 4, 16, Channels::RGB,  PixelFormat::RGBA16F },  // BC6H UFLOAT
    { 4, 4, 16, Channels::RGB,  PixelFormat::RGBA16F },  // BC6H SFLOAT
    { 4, 4, 16, Channels::RGBA, PixelFormat::RGBA8 },    // BC7
    { 4, 4, 8,  Channels::RGB,  PixelFormat::RGBA8 },    // ETC1 RGB
    { 4, 4, 8,  Channels::RGB,  PixelFormat::RGBA8 },    // ETC2 RGB
    { 4, 4, 8,  Channels::RGBA, PixelFormat::RGBA8 },    // ETC2 RGB A1
    { 4, 4, 16, Channels::RGBA, PixelFormat::RGBA8 },    // ETC2 RGBA
    { 4, 4, 8,  Channels::R,    PixelFormat::RGBA8 },    // ETC2 R11
    { 4, 4, 16, Channels::RG,   PixelFormat::RGBA8 },    // ETC2 RG11
    { 4, 4, 8,  Channels::R,    PixelFormat::RGBA8 },    // ETC2 R11 SNORM
    { 4, 4, 16, Channels::RG,   PixelFormat::RGBA8 },    // ETC2 RG11 SNORM
};

static constexpr size_t kBlockFormatCount = sizeof( g_blockFormatDesc ) / sizeof( g_blockFormatDesc[0] );

bool IsValidBlockFormat( BlockFormat format )
{
    return size_t( format ) < kBlockFormatCount;
}

const BlockFormatDesc& Describe( BlockFormat format )
{
    assert( IsValidBlockFormat( format ) );
    if( !IsValidBlockFormat( format ) ) return g_blockFormatDesc[0];
    return g_blockFormatDesc[size_t( format )];
}

size_t BlockRowPitch( const BlockFormatDesc& desc, uint32_t width )
{
    return ( ( size_t( width ) + desc.blockW - 1 ) / desc.blockW ) * desc.bytesPerBlock;
}

bool ValidateSurface( const CompressedSurface& surface )
{
    if( !IsValidBlockFormat( surface.format ) ) return false;
    if( surface.blocks == nullptr || surface.width == 0 || surface.height == 0 ) return false;
    if( size_t( surface.width ) > SIZE_MAX / size_t( surface.height ) / 4 ) return false;

    const auto& desc = Describe( surface.format );
    const size_t blocksX = ( size_t( surface.width ) + desc.blockW - 1 ) / desc.blockW;
    const size_t blocksY = ( size_t( surface.height ) + desc.blockH - 1 ) / desc.blockH;
    const size_t blockRowBytes = blocksX * desc.bytesPerBlock;

    if( surface.rowPitch < blockRowBytes ) return false;
    if( blocksY > 1 && surface.rowPitch > ( SIZE_MAX - blockRowBytes ) / ( blocksY - 1 ) ) return false;

    const size_t required = ( blocksY - 1 ) * surface.rowPitch + blockRowBytes;
    return surface.size >= required;
}
