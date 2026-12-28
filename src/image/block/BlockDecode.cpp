#include <climits>

#include "image/block/BlockDecode.hpp"
#include "image/block/BlockCodec.hpp"

static void DecodeBlock( BlockFormat format, const uint8_t* block, uint32_t* dst, uint32_t width )
{
    if( format >= BlockFormat::ASTC_4x4_UNORM && format <= BlockFormat::ASTC_12x12_SFLOAT )
    {
        DecodeAstcBlock( format, block, dst, width );
        return;
    }
    switch( format )
    {
    case BlockFormat::BC1:
    case BlockFormat::BC1_RGB:
    case BlockFormat::BC2:
    case BlockFormat::BC3:
    case BlockFormat::BC4:
    case BlockFormat::BC4_SNORM:
    case BlockFormat::BC5:
    case BlockFormat::BC5_SNORM:
    case BlockFormat::BC7:
        DecodeBcBlock( format, block, dst, width );
        break;
    case BlockFormat::ETC1_RGB8:
    case BlockFormat::ETC2_RGB8:
    case BlockFormat::ETC2_RGB8_A1:
    case BlockFormat::ETC2_RGBA8:
    case BlockFormat::ETC2_R11:
    case BlockFormat::ETC2_RG11:
    case BlockFormat::ETC2_R11_SNORM:
    case BlockFormat::ETC2_RG11_SNORM:
        DecodeEtcBlock( format, block, dst, width );
        break;
    default:
        break;
    }
}

bool DecodeBlockRow( BlockFormat format, const uint8_t* blockRow, uint32_t width, uint32_t rows, uint8_t* rgba, uint32_t pitch )
{
    if( !IsValidBlockFormat( format ) ) return false;
    const auto& desc = Describe( format );
    if( desc.pixelFormat != PixelFormat::RGBA8 ) return false;
    if( width == 0 || rows == 0 || rows > desc.blockH ) return false;
    if( pitch % 4 != 0 || size_t( pitch ) < size_t( width ) * 4 ) return false;
    if( pitch > uint32_t( INT_MAX ) ) return false;

    const uint32_t stride = pitch / 4;
    const uint32_t blocksX = ( width + desc.blockW - 1 ) / desc.blockW;
    uint32_t* dst = reinterpret_cast<uint32_t*>( rgba );

    for( uint32_t bx = 0; bx < blocksX; ++bx )
    {
        const uint32_t x = bx * desc.blockW;
        const uint32_t cols = width - x < desc.blockW ? width - x : desc.blockW;
        const uint8_t* block = blockRow + size_t( bx ) * desc.bytesPerBlock;

        if( cols == desc.blockW && rows == desc.blockH )
        {
            DecodeBlock( format, block, dst + x, stride );
        }
        else
        {
            uint32_t tile[12 * 12];
            DecodeBlock( format, block, tile, desc.blockW );
            for( uint32_t r = 0; r < rows; ++r )
            {
                for( uint32_t c = 0; c < cols; ++c )
                {
                    dst[size_t( r ) * stride + x + c] = tile[r * desc.blockW + c];
                }
            }
        }
    }
    return true;
}

bool DecodeSurface( const CompressedSurface& surface, uint8_t* rgba, uint32_t pitch )
{
    if( !ValidateSurface( surface ) ) return false;
    const auto& desc = Describe( surface.format );
    if( desc.pixelFormat != PixelFormat::RGBA8 ) return false;
    if( pitch % 4 != 0 || size_t( pitch ) < size_t( surface.width ) * 4 ) return false;
    const size_t blocksY = ( size_t( surface.height ) + desc.blockH - 1 ) / desc.blockH;

    for( size_t by = 0; by < blocksY; ++by )
    {
        const size_t y = by * desc.blockH;
        const size_t remaining = surface.height - y;
        const uint32_t rows = remaining < desc.blockH ? uint32_t( remaining ) : desc.blockH;
        if( !DecodeBlockRow( surface.format, surface.blocks + by * surface.rowPitch, surface.width, rows,
                             rgba + y * pitch, pitch ) )
        {
            return false;
        }
    }
    return true;
}

static void DecodeBlockHdr( BlockFormat format, const uint8_t* block, uint16_t* dst, uint32_t width )
{
    if( format >= BlockFormat::ASTC_4x4_UNORM && format <= BlockFormat::ASTC_12x12_SFLOAT )
    {
        DecodeAstcBlockHdr( format, block, dst, width );
        return;
    }
    switch( format )
    {
    case BlockFormat::BC6H_UFLOAT:
    case BlockFormat::BC6H_SFLOAT:
        DecodeBcBlockHdr( format, block, dst, width );
        break;
    default:
        break;
    }
}

bool DecodeBlockRowHdr( BlockFormat format, const uint8_t* blockRow, uint32_t width, uint32_t rows, uint16_t* rgba16, uint32_t pitch )
{
    if( !IsValidBlockFormat( format ) ) return false;
    const auto& desc = Describe( format );
    if( desc.pixelFormat != PixelFormat::RGBA16F ) return false;
    if( width == 0 || rows == 0 || rows > desc.blockH ) return false;
    if( pitch % 8 != 0 || size_t( pitch ) < size_t( width ) * 8 ) return false;
    if( pitch > uint32_t( INT_MAX ) ) return false;

    const uint32_t stride = pitch / 8;
    const uint32_t blocksX = ( width + desc.blockW - 1 ) / desc.blockW;

    for( uint32_t bx = 0; bx < blocksX; ++bx )
    {
        const uint32_t x = bx * desc.blockW;
        const uint32_t cols = width - x < desc.blockW ? width - x : desc.blockW;
        const uint8_t* block = blockRow + size_t( bx ) * desc.bytesPerBlock;

        if( cols == desc.blockW && rows == desc.blockH )
        {
            DecodeBlockHdr( format, block, rgba16 + size_t( x ) * 4, stride );
        }
        else
        {
            uint16_t tile[12 * 12 * 4];
            DecodeBlockHdr( format, block, tile, desc.blockW );
            for( uint32_t r = 0; r < rows; ++r )
            {
                for( uint32_t c = 0; c < cols; ++c )
                {
                    const uint16_t* src = tile + ( r * desc.blockW + c ) * 4;
                    uint16_t* dst = rgba16 + ( size_t( r ) * stride + x + c ) * 4;
                    dst[0] = src[0];
                    dst[1] = src[1];
                    dst[2] = src[2];
                    dst[3] = src[3];
                }
            }
        }
    }
    return true;
}

bool DecodeSurfaceHdr( const CompressedSurface& surface, uint16_t* rgba16, uint32_t pitch )
{
    if( !ValidateSurface( surface ) ) return false;
    const auto& desc = Describe( surface.format );
    if( desc.pixelFormat != PixelFormat::RGBA16F ) return false;
    if( pitch % 8 != 0 || size_t( pitch ) < size_t( surface.width ) * 8 ) return false;

    const uint32_t stride = pitch / 8;
    const size_t blocksY = ( size_t( surface.height ) + desc.blockH - 1 ) / desc.blockH;

    for( size_t by = 0; by < blocksY; ++by )
    {
        const size_t y = by * desc.blockH;
        const size_t remaining = surface.height - y;
        const uint32_t rows = remaining < desc.blockH ? uint32_t( remaining ) : desc.blockH;
        if( !DecodeBlockRowHdr( surface.format, surface.blocks + by * surface.rowPitch, surface.width, rows,
                                rgba16 + y * stride * 4, pitch ) )
        {
            return false;
        }
    }
    return true;
}
