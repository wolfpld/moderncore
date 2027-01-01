#include <climits>
#include <math.h>
#include <string.h>
#include <vector>

#include <zlib.h>
#include <zstd.h>

#include "KtxLoader.hpp"
#include "BitmapAccumSink.hpp"
#include "TonemappingSink.hpp"
#include "image/block/BlockDecode.hpp"
#include "util/Bitmap.hpp"
#include "util/BitmapHdr.hpp"
#include "util/FileBuffer.hpp"
#include "util/FileWrapper.hpp"
#include "util/Panic.hpp"

static constexpr uint8_t ktx1Identifier[] = {
    0xAB, 0x4B, 0x54, 0x58, 0x20, 0x31, 0x31, 0xBB, 0x0D, 0x0A, 0x1A, 0x0A
};
static constexpr uint8_t ktx2Identifier[] = {
    0xAB, 0x4B, 0x54, 0x58, 0x20, 0x32, 0x30, 0xBB, 0x0D, 0x0A, 0x1A, 0x0A
};

static uint32_t Swap32( uint32_t v )
{
    return ( v >> 24 ) | ( ( v >> 8 ) & 0xFF00 ) | ( ( v << 8 ) & 0xFF0000 ) | ( v << 24 );
}

static bool MapKtx1Format( uint32_t format, BlockFormat& out )
{
    if( format >= 0x93B0 && format <= 0x93BD )
    {
        out = AstcFormat( format - 0x93B0, AstcMode::UNorm );
        return true;
    }
    if( format >= 0x93D0 && format <= 0x93DD )
    {
        out = AstcFormat( format - 0x93D0, AstcMode::SRGB );
        return true;
    }

    switch( format )
    {
    case 0x83F0:    // COMPRESSED_RGB_S3TC_DXT1_EXT
    case 0x8C4C:    // COMPRESSED_SRGB_S3TC_DXT1_EXT
        out = BlockFormat::BC1_RGB;
        return true;
    case 0x83F1:    // COMPRESSED_RGBA_S3TC_DXT1_EXT
    case 0x8C4D:    // COMPRESSED_SRGB_ALPHA_S3TC_DXT1_EXT
        out = BlockFormat::BC1;
        return true;
    case 0x83F2:    // COMPRESSED_RGBA_S3TC_DXT3_EXT
    case 0x8C4E:    // COMPRESSED_SRGB_ALPHA_S3TC_DXT3_EXT
        out = BlockFormat::BC2;
        return true;
    case 0x83F3:    // COMPRESSED_RGBA_S3TC_DXT5_EXT
    case 0x8C4F:    // COMPRESSED_SRGB_ALPHA_S3TC_DXT5_EXT
        out = BlockFormat::BC3;
        return true;
    case 0x8DBB:    // COMPRESSED_RED_RGTC1
        out = BlockFormat::BC4;
        return true;
    case 0x8DBC:    // COMPRESSED_SIGNED_RED_RGTC1
        out = BlockFormat::BC4_SNORM;
        return true;
    case 0x8DBD:    // COMPRESSED_RED_GREEN_RGTC2
        out = BlockFormat::BC5;
        return true;
    case 0x8DBE:    // COMPRESSED_SIGNED_RED_GREEN_RGTC2
        out = BlockFormat::BC5_SNORM;
        return true;
    case 0x8E8C:    // COMPRESSED_RGBA_BPTC_UNORM
    case 0x8E8D:    // COMPRESSED_SRGB_ALPHA_BPTC_UNORM
        out = BlockFormat::BC7;
        return true;
    case 0x8E8E:    // COMPRESSED_RGB_BPTC_SIGNED_FLOAT
        out = BlockFormat::BC6H_SFLOAT;
        return true;
    case 0x8E8F:    // COMPRESSED_RGB_BPTC_UNSIGNED_FLOAT
        out = BlockFormat::BC6H_UFLOAT;
        return true;
    case 0x8D64:    // ETC1_RGB8_OES
        out = BlockFormat::ETC1_RGB8;
        return true;
    case 0x9274:    // COMPRESSED_RGB8_ETC2
    case 0x9275:    // COMPRESSED_SRGB8_ETC2
        out = BlockFormat::ETC2_RGB8;
        return true;
    case 0x9276:    // COMPRESSED_RGB8_PUNCHTHROUGH_ALPHA1_ETC2
    case 0x9277:    // COMPRESSED_SRGB8_PUNCHTHROUGH_ALPHA1_ETC2
        out = BlockFormat::ETC2_RGB8_A1;
        return true;
    case 0x9278:    // COMPRESSED_RGBA8_ETC2_EAC
    case 0x9279:    // COMPRESSED_SRGB8_ALPHA8_ETC2_EAC
        out = BlockFormat::ETC2_RGBA8;
        return true;
    case 0x9270:    // COMPRESSED_R11_EAC
        out = BlockFormat::ETC2_R11;
        return true;
    case 0x9271:    // COMPRESSED_SIGNED_R11_EAC
        out = BlockFormat::ETC2_R11_SNORM;
        return true;
    case 0x9272:    // COMPRESSED_RG11_EAC
        out = BlockFormat::ETC2_RG11;
        return true;
    case 0x9273:    // COMPRESSED_SIGNED_RG11_EAC
        out = BlockFormat::ETC2_RG11_SNORM;
        return true;
    default:
        return false;
    }
}

static bool MapKtx2Format( uint32_t format, BlockFormat& out )
{
    if( format >= 157 && format <= 184 )
    {
        const uint32_t offset = format - 157;
        out = AstcFormat( offset / 2, ( offset & 1 ) ? AstcMode::SRGB : AstcMode::UNorm );
        return true;
    }
    if( format >= 1000066000 && format <= 1000066013 )
    {
        out = AstcFormat( format - 1000066000, AstcMode::SFloat );
        return true;
    }

    switch( format )
    {
    case 131:   // VK_FORMAT_BC1_RGB_UNORM_BLOCK
    case 132:   // VK_FORMAT_BC1_RGB_SRGB_BLOCK
        out = BlockFormat::BC1_RGB;
        return true;
    case 133:   // VK_FORMAT_BC1_RGBA_UNORM_BLOCK
    case 134:   // VK_FORMAT_BC1_RGBA_SRGB_BLOCK
        out = BlockFormat::BC1;
        return true;
    case 135:   // VK_FORMAT_BC2_UNORM_BLOCK
    case 136:   // VK_FORMAT_BC2_SRGB_BLOCK
        out = BlockFormat::BC2;
        return true;
    case 137:   // VK_FORMAT_BC3_UNORM_BLOCK
    case 138:   // VK_FORMAT_BC3_SRGB_BLOCK
        out = BlockFormat::BC3;
        return true;
    case 139:   // VK_FORMAT_BC4_UNORM_BLOCK
        out = BlockFormat::BC4;
        return true;
    case 140:   // VK_FORMAT_BC4_SNORM_BLOCK
        out = BlockFormat::BC4_SNORM;
        return true;
    case 141:   // VK_FORMAT_BC5_UNORM_BLOCK
        out = BlockFormat::BC5;
        return true;
    case 142:   // VK_FORMAT_BC5_SNORM_BLOCK
        out = BlockFormat::BC5_SNORM;
        return true;
    case 143:   // VK_FORMAT_BC6H_UFLOAT_BLOCK
        out = BlockFormat::BC6H_UFLOAT;
        return true;
    case 144:   // VK_FORMAT_BC6H_SFLOAT_BLOCK
        out = BlockFormat::BC6H_SFLOAT;
        return true;
    case 145:   // VK_FORMAT_BC7_UNORM_BLOCK
    case 146:   // VK_FORMAT_BC7_SRGB_BLOCK
        out = BlockFormat::BC7;
        return true;
    case 147:   // VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK
    case 148:   // VK_FORMAT_ETC2_R8G8B8_SRGB_BLOCK
        out = BlockFormat::ETC2_RGB8;
        return true;
    case 149:   // VK_FORMAT_ETC2_R8G8B8A1_UNORM_BLOCK
    case 150:   // VK_FORMAT_ETC2_R8G8B8A1_SRGB_BLOCK
        out = BlockFormat::ETC2_RGB8_A1;
        return true;
    case 151:   // VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK
    case 152:   // VK_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK
        out = BlockFormat::ETC2_RGBA8;
        return true;
    case 153:   // VK_FORMAT_EAC_R11_UNORM_BLOCK
        out = BlockFormat::ETC2_R11;
        return true;
    case 154:   // VK_FORMAT_EAC_R11_SNORM_BLOCK
        out = BlockFormat::ETC2_R11_SNORM;
        return true;
    case 155:   // VK_FORMAT_EAC_R11G11_UNORM_BLOCK
        out = BlockFormat::ETC2_RG11;
        return true;
    case 156:   // VK_FORMAT_EAC_R11G11_SNORM_BLOCK
        out = BlockFormat::ETC2_RG11_SNORM;
        return true;
    default:
        return false;
    }
}

static bool MapKtx1RawFormat( uint32_t format, RawFormatDesc& out )
{
    switch( format )
    {
    case 0x8229:    // GL_R8
        out = RawDesc( 1, false, RawU( 0, 8 ), RawNone(), RawNone(), RawNone() );
        return true;
    case 0x8F94:    // GL_R8_SNORM
        out = RawDesc( 1, false, RawS( 0, 8 ), RawNone(), RawNone(), RawNone() );
        return true;
    case 0x822B:    // GL_RG8
        out = RawDesc( 2, false, RawU( 0, 8 ), RawU( 8, 8 ), RawNone(), RawNone() );
        return true;
    case 0x8F95:    // GL_RG8_SNORM
        out = RawDesc( 2, false, RawS( 0, 8 ), RawS( 8, 8 ), RawNone(), RawNone() );
        return true;
    case 0x8051:    // GL_RGB8
    case 0x8C41:    // GL_SRGB8
        out = RawDesc( 3, false, RawU( 0, 8 ), RawU( 8, 8 ), RawU( 16, 8 ), RawNone() );
        return true;
    case 0x8F96:    // GL_RGB8_SNORM
        out = RawDesc( 3, false, RawS( 0, 8 ), RawS( 8, 8 ), RawS( 16, 8 ), RawNone() );
        return true;
    case 0x8058:    // GL_RGBA8
    case 0x8C43:    // GL_SRGB8_ALPHA8
        out = RawDesc( 4, false, RawU( 0, 8 ), RawU( 8, 8 ), RawU( 16, 8 ), RawU( 24, 8 ) );
        return true;
    case 0x8F97:    // GL_RGBA8_SNORM
        out = RawDesc( 4, false, RawS( 0, 8 ), RawS( 8, 8 ), RawS( 16, 8 ), RawS( 24, 8 ) );
        return true;
    case 0x93A1:    // GL_BGRA8_EXT
        out = RawDesc( 4, false, RawU( 16, 8 ), RawU( 8, 8 ), RawU( 0, 8 ), RawU( 24, 8 ) );
        return true;
    case 0x822A:    // GL_R16
        out = RawDesc( 2, false, RawU( 0, 16 ), RawNone(), RawNone(), RawNone() );
        return true;
    case 0x8F98:    // GL_R16_SNORM
        out = RawDesc( 2, false, RawS( 0, 16 ), RawNone(), RawNone(), RawNone() );
        return true;
    case 0x822C:    // GL_RG16
        out = RawDesc( 4, false, RawU( 0, 16 ), RawU( 16, 16 ), RawNone(), RawNone() );
        return true;
    case 0x8F99:    // GL_RG16_SNORM
        out = RawDesc( 4, false, RawS( 0, 16 ), RawS( 16, 16 ), RawNone(), RawNone() );
        return true;
    case 0x8054:    // GL_RGB16
        out = RawDesc( 6, false, RawU( 0, 16 ), RawU( 16, 16 ), RawU( 32, 16 ), RawNone() );
        return true;
    case 0x8F9A:    // GL_RGB16_SNORM
        out = RawDesc( 6, false, RawS( 0, 16 ), RawS( 16, 16 ), RawS( 32, 16 ), RawNone() );
        return true;
    case 0x805B:    // GL_RGBA16
        out = RawDesc( 8, false, RawU( 0, 16 ), RawU( 16, 16 ), RawU( 32, 16 ), RawU( 48, 16 ) );
        return true;
    case 0x8F9B:    // GL_RGBA16_SNORM
        out = RawDesc( 8, false, RawS( 0, 16 ), RawS( 16, 16 ), RawS( 32, 16 ), RawS( 48, 16 ) );
        return true;
    case 0x822D:    // GL_R16F
        out = RawDesc( 2, true, RawF16( 0 ), RawNone(), RawNone(), RawNone() );
        return true;
    case 0x822F:    // GL_RG16F
        out = RawDesc( 4, true, RawF16( 0 ), RawF16( 2 ), RawNone(), RawNone() );
        return true;
    case 0x881B:    // GL_RGB16F
        out = RawDesc( 6, true, RawF16( 0 ), RawF16( 2 ), RawF16( 4 ), RawNone() );
        return true;
    case 0x881A:    // GL_RGBA16F
        out = RawDesc( 8, true, RawF16( 0 ), RawF16( 2 ), RawF16( 4 ), RawF16( 6 ) );
        return true;
    case 0x822E:    // GL_R32F
        out = RawDesc( 4, true, RawF32( 0 ), RawNone(), RawNone(), RawNone() );
        return true;
    case 0x8230:    // GL_RG32F
        out = RawDesc( 8, true, RawF32( 0 ), RawF32( 4 ), RawNone(), RawNone() );
        return true;
    case 0x8815:    // GL_RGB32F
        out = RawDesc( 12, true, RawF32( 0 ), RawF32( 4 ), RawF32( 8 ), RawNone() );
        return true;
    case 0x8814:    // GL_RGBA32F
        out = RawDesc( 16, true, RawF32( 0 ), RawF32( 4 ), RawF32( 8 ), RawF32( 12 ) );
        return true;
    case 0x8C3A:    // GL_R11F_G11F_B10F
        out = RawDesc( 4, true, RawF11( 0 ), RawF11( 11 ), RawF10( 22 ), RawNone() );
        return true;
    case 0x8C3D:    // GL_RGB9_E5
        out = RawDesc( 4, true, RawF9E5( 0 ), RawF9E5( 9 ), RawF9E5( 18 ), RawNone(), 27 );
        return true;
    case 0x8D62:    // GL_RGB565
        out = RawDesc( 2, false, RawU( 11, 5 ), RawU( 5, 6 ), RawU( 0, 5 ), RawNone() );
        return true;
    case 0x8056:    // GL_RGBA4
        out = RawDesc( 2, false, RawU( 12, 4 ), RawU( 8, 4 ), RawU( 4, 4 ), RawU( 0, 4 ) );
        return true;
    case 0x8057:    // GL_RGB5_A1
        out = RawDesc( 2, false, RawU( 11, 5 ), RawU( 6, 5 ), RawU( 1, 5 ), RawU( 0, 1 ) );
        return true;
    default:
        return false;
    }
}

struct VkRawFormatEntry
{
    uint32_t vkFormat;
    RawFormatDesc desc;
};

static constexpr VkRawFormatEntry g_vkRawFormats[] = {
    { 1,   RawDesc( 1, false, RawU( 4, 4 ), RawU( 0, 4 ), RawNone(), RawNone() ) },           // R4G4_UNORM_PACK8
    { 2,   RawDesc( 2, false, RawU( 12, 4 ), RawU( 8, 4 ), RawU( 4, 4 ), RawU( 0, 4 ) ) },   // R4G4B4A4_UNORM_PACK16
    { 3,   RawDesc( 2, false, RawU( 4, 4 ), RawU( 8, 4 ), RawU( 12, 4 ), RawU( 0, 4 ) ) },   // B4G4R4A4_UNORM_PACK16
    { 4,   RawDesc( 2, false, RawU( 11, 5 ), RawU( 5, 6 ), RawU( 0, 5 ), RawNone() ) },      // R5G6B5_UNORM_PACK16
    { 5,   RawDesc( 2, false, RawU( 0, 5 ), RawU( 5, 6 ), RawU( 11, 5 ), RawNone() ) },      // B5G6R5_UNORM_PACK16
    { 6,   RawDesc( 2, false, RawU( 11, 5 ), RawU( 6, 5 ), RawU( 1, 5 ), RawU( 0, 1 ) ) },   // R5G5B5A1_UNORM_PACK16
    { 7,   RawDesc( 2, false, RawU( 1, 5 ), RawU( 6, 5 ), RawU( 11, 5 ), RawU( 0, 1 ) ) },   // B5G5R5A1_UNORM_PACK16
    { 8,   RawDesc( 2, false, RawU( 10, 5 ), RawU( 5, 5 ), RawU( 0, 5 ), RawU( 15, 1 ) ) },  // A1R5G5B5_UNORM_PACK16
    { 9,   RawDesc( 1, false, RawU( 0, 8 ), RawNone(), RawNone(), RawNone() ) },             // R8_UNORM
    { 10,  RawDesc( 1, false, RawS( 0, 8 ), RawNone(), RawNone(), RawNone() ) },             // R8_SNORM
    { 15,  RawDesc( 1, false, RawU( 0, 8 ), RawNone(), RawNone(), RawNone() ) },             // R8_SRGB
    { 16,  RawDesc( 2, false, RawU( 0, 8 ), RawU( 8, 8 ), RawNone(), RawNone() ) },          // R8G8_UNORM
    { 17,  RawDesc( 2, false, RawS( 0, 8 ), RawS( 8, 8 ), RawNone(), RawNone() ) },          // R8G8_SNORM
    { 22,  RawDesc( 2, false, RawU( 0, 8 ), RawU( 8, 8 ), RawNone(), RawNone() ) },          // R8G8_SRGB
    { 23,  RawDesc( 3, false, RawU( 0, 8 ), RawU( 8, 8 ), RawU( 16, 8 ), RawNone() ) },      // R8G8B8_UNORM
    { 24,  RawDesc( 3, false, RawS( 0, 8 ), RawS( 8, 8 ), RawS( 16, 8 ), RawNone() ) },      // R8G8B8_SNORM
    { 29,  RawDesc( 3, false, RawU( 0, 8 ), RawU( 8, 8 ), RawU( 16, 8 ), RawNone() ) },      // R8G8B8_SRGB
    { 30,  RawDesc( 3, false, RawU( 16, 8 ), RawU( 8, 8 ), RawU( 0, 8 ), RawNone() ) },      // B8G8R8_UNORM
    { 31,  RawDesc( 3, false, RawS( 16, 8 ), RawS( 8, 8 ), RawS( 0, 8 ), RawNone() ) },      // B8G8R8_SNORM
    { 36,  RawDesc( 3, false, RawU( 16, 8 ), RawU( 8, 8 ), RawU( 0, 8 ), RawNone() ) },      // B8G8R8_SRGB
    { 37,  RawDesc( 4, false, RawU( 0, 8 ), RawU( 8, 8 ), RawU( 16, 8 ), RawU( 24, 8 ) ) },  // R8G8B8A8_UNORM
    { 38,  RawDesc( 4, false, RawS( 0, 8 ), RawS( 8, 8 ), RawS( 16, 8 ), RawS( 24, 8 ) ) },  // R8G8B8A8_SNORM
    { 43,  RawDesc( 4, false, RawU( 0, 8 ), RawU( 8, 8 ), RawU( 16, 8 ), RawU( 24, 8 ) ) },  // R8G8B8A8_SRGB
    { 44,  RawDesc( 4, false, RawU( 16, 8 ), RawU( 8, 8 ), RawU( 0, 8 ), RawU( 24, 8 ) ) },  // B8G8R8A8_UNORM
    { 45,  RawDesc( 4, false, RawS( 16, 8 ), RawS( 8, 8 ), RawS( 0, 8 ), RawS( 24, 8 ) ) },  // B8G8R8A8_SNORM
    { 50,  RawDesc( 4, false, RawU( 16, 8 ), RawU( 8, 8 ), RawU( 0, 8 ), RawU( 24, 8 ) ) },  // B8G8R8A8_SRGB
    { 51,  RawDesc( 4, false, RawU( 0, 8 ), RawU( 8, 8 ), RawU( 16, 8 ), RawU( 24, 8 ) ) },  // A8B8G8R8_UNORM_PACK32
    { 52,  RawDesc( 4, false, RawS( 0, 8 ), RawS( 8, 8 ), RawS( 16, 8 ), RawS( 24, 8 ) ) },  // A8B8G8R8_SNORM_PACK32
    { 57,  RawDesc( 4, false, RawU( 0, 8 ), RawU( 8, 8 ), RawU( 16, 8 ), RawU( 24, 8 ) ) },  // A8B8G8R8_SRGB_PACK32
    { 58,  RawDesc( 4, false, RawU( 20, 10 ), RawU( 10, 10 ), RawU( 0, 10 ), RawU( 30, 2 ) ) }, // A2R10G10B10_UNORM_PACK32
    { 59,  RawDesc( 4, false, RawS( 20, 10 ), RawS( 10, 10 ), RawS( 0, 10 ), RawS( 30, 2 ) ) }, // A2R10G10B10_SNORM_PACK32
    { 64,  RawDesc( 4, false, RawU( 0, 10 ), RawU( 10, 10 ), RawU( 20, 10 ), RawU( 30, 2 ) ) }, // A2B10G10R10_UNORM_PACK32
    { 65,  RawDesc( 4, false, RawS( 0, 10 ), RawS( 10, 10 ), RawS( 20, 10 ), RawS( 30, 2 ) ) }, // A2B10G10R10_SNORM_PACK32
    { 70,  RawDesc( 2, false, RawU( 0, 16 ), RawNone(), RawNone(), RawNone() ) },             // R16_UNORM
    { 71,  RawDesc( 2, false, RawS( 0, 16 ), RawNone(), RawNone(), RawNone() ) },             // R16_SNORM
    { 76,  RawDesc( 2, true, RawF16( 0 ), RawNone(), RawNone(), RawNone() ) },                // R16_SFLOAT
    { 77,  RawDesc( 4, false, RawU( 0, 16 ), RawU( 16, 16 ), RawNone(), RawNone() ) },        // R16G16_UNORM
    { 78,  RawDesc( 4, false, RawS( 0, 16 ), RawS( 16, 16 ), RawNone(), RawNone() ) },        // R16G16_SNORM
    { 83,  RawDesc( 4, true, RawF16( 0 ), RawF16( 2 ), RawNone(), RawNone() ) },              // R16G16_SFLOAT
    { 84,  RawDesc( 6, false, RawU( 0, 16 ), RawU( 16, 16 ), RawU( 32, 16 ), RawNone() ) },    // R16G16B16_UNORM
    { 85,  RawDesc( 6, false, RawS( 0, 16 ), RawS( 16, 16 ), RawS( 32, 16 ), RawNone() ) },    // R16G16B16_SNORM
    { 90,  RawDesc( 6, true, RawF16( 0 ), RawF16( 2 ), RawF16( 4 ), RawNone() ) },              // R16G16B16_SFLOAT
    { 91,  RawDesc( 8, false, RawU( 0, 16 ), RawU( 16, 16 ), RawU( 32, 16 ), RawU( 48, 16 ) ) }, // R16G16B16A16_UNORM
    { 92,  RawDesc( 8, false, RawS( 0, 16 ), RawS( 16, 16 ), RawS( 32, 16 ), RawS( 48, 16 ) ) }, // R16G16B16A16_SNORM
    { 97,  RawDesc( 8, true, RawF16( 0 ), RawF16( 2 ), RawF16( 4 ), RawF16( 6 ) ) },           // R16G16B16A16_SFLOAT
    { 100, RawDesc( 4, true, RawF32( 0 ), RawNone(), RawNone(), RawNone() ) },                // R32_SFLOAT
    { 103, RawDesc( 8, true, RawF32( 0 ), RawF32( 4 ), RawNone(), RawNone() ) },              // R32G32_SFLOAT
    { 106, RawDesc( 12, true, RawF32( 0 ), RawF32( 4 ), RawF32( 8 ), RawNone() ) },            // R32G32B32_SFLOAT
    { 109, RawDesc( 16, true, RawF32( 0 ), RawF32( 4 ), RawF32( 8 ), RawF32( 12 ) ) },        // R32G32B32A32_SFLOAT
    { 122, RawDesc( 4, true, RawF11( 0 ), RawF11( 11 ), RawF10( 22 ), RawNone() ) },          // B10G11R11_UFLOAT_PACK32
    { 123, RawDesc( 4, true, RawF9E5( 0 ), RawF9E5( 9 ), RawF9E5( 18 ), RawNone(), 27 ) },    // E5B9G9R9_UFLOAT_PACK32
    { 1000340000, RawDesc( 2, false, RawU( 8, 4 ), RawU( 4, 4 ), RawU( 0, 4 ), RawU( 12, 4 ) ) }, // A4R4G4B4_UNORM_PACK16
    { 1000340001, RawDesc( 2, false, RawU( 0, 4 ), RawU( 4, 4 ), RawU( 8, 4 ), RawU( 12, 4 ) ) }, // A4B4G4R4_UNORM_PACK16
    { 1000470000, RawDesc( 2, false, RawU( 0, 5 ), RawU( 5, 5 ), RawU( 10, 5 ), RawU( 15, 1 ) ) }, // A1B5G5R5_UNORM_PACK16
};

static bool MapKtx2RawFormat( uint32_t format, RawFormatDesc& out )
{
    for( const auto& entry : g_vkRawFormats )
    {
        if( entry.vkFormat == format )
        {
            out = entry.desc;
            return true;
        }
    }
    return false;
}

static void ParseOrientationValue( const uint8_t* value, size_t len, bool& flipHorizontal, bool& flipVertical )
{
    while( len > 0 && value[len - 1] == 0 ) --len;
    if( len == 0 ) return;

    if( ( value[0] == 'r' || value[0] == 'l' ) && len >= 2 && ( value[1] == 'd' || value[1] == 'u' ) )
    {
        if( value[0] == 'l' ) flipHorizontal = true;
        if( value[1] == 'u' ) flipVertical = true;
        return;
    }

    for( size_t i = 0; i + 2 < len; ++i )
    {
        if( value[i] == 'S' && value[i + 1] == '=' && value[i + 2] == 'l' ) flipHorizontal = true;
        else if( value[i] == 'T' && value[i + 1] == '=' && value[i + 2] == 'u' ) flipVertical = true;
    }
}

static void ParseKeyValueData( const uint8_t* data, size_t size, bool swap, bool& flipHorizontal, bool& flipVertical )
{
    size_t off = 0;
    while( off + 4 <= size )
    {
        uint32_t len;
        memcpy( &len, data + off, 4 );
        if( swap ) len = Swap32( len );
        off += 4;
        if( len == 0 || len > size - off ) break;

        const uint8_t* pair = data + off;
        const uint8_t* nul = static_cast<const uint8_t*>( memchr( pair, 0, len ) );
        if( nul && size_t( nul - pair ) == 14 && memcmp( pair, "KTXorientation", 14 ) == 0 )
        {
            ParseOrientationValue( nul + 1, len - size_t( nul - pair ) - 1, flipHorizontal, flipVertical );
        }

        const size_t padded = ( size_t( len ) + 3 ) & ~size_t( 3 );
        if( padded > size - off ) break;
        off += padded;
    }
}

static bool ReadFileRange( FILE* file, uint32_t offset, uint32_t length, std::vector<uint8_t>& out )
{
    if( length == 0 ) return false;
    fseek( file, 0, SEEK_END );
    const long fileSize = ftell( file );
    if( fileSize < 0 || offset > size_t( fileSize ) || length > size_t( fileSize ) - offset ) return false;
    out.resize( length );
    fseek( file, offset, SEEK_SET );
    return fread( out.data(), 1, length, file ) == length;
}

static void ParseKtx2Dfd( FILE* file, uint32_t dfdOffset, uint32_t dfdLength,
                          bool& premultiplied, bool& hasSourceColorspace, Colorspace& sourceColorspace,
                          uint8_t& transferFunction )
{
    if( dfdLength < 28 ) return;
    uint8_t dfd[28];
    fseek( file, dfdOffset, SEEK_SET );
    if( fread( dfd, 1, sizeof( dfd ), file ) != sizeof( dfd ) ) return;

    uint32_t totalSize, w0, w1;
    memcpy( &totalSize, dfd, 4 );
    memcpy( &w0, dfd + 4, 4 );
    memcpy( &w1, dfd + 8, 4 );

    if( totalSize != dfdLength ) return;
    const uint32_t descriptorType = ( w0 >> 17 ) & 0x7FFF;
    const uint32_t vendorId = w0 & 0x1FFFF;
    const uint32_t descriptorBlockSize = w1 >> 16;
    if( descriptorType != 0 || vendorId != 0 || descriptorBlockSize < 24 ) return;

    const uint8_t colorPrimaries = dfd[13];
    transferFunction = dfd[14];
    const uint8_t flags = dfd[15];
    if( flags & 0x1 ) premultiplied = true;

    if( colorPrimaries == 1 )
    {
        hasSourceColorspace = true;
        sourceColorspace = Colorspace::BT709;
    }
    else if( colorPrimaries == 4 )
    {
        hasSourceColorspace = true;
        sourceColorspace = Colorspace::BT2020;
    }
}

static float DecodeTransfer( float v, uint8_t transferFunction )
{
    if( v <= 0.f ) return v;
    switch( transferFunction )
    {
    case 1:     // LINEAR
        return v;
    case 2:     // SRGB
        return v <= 0.04045f ? v / 12.92f : powf( ( v + 0.055f ) / 1.055f, 2.4f );
    case 3:     // ITU / BT.709 inverse OETF
        return v <= 0.081f ? v / 4.5f : powf( ( v + 0.099f ) / 1.099f, 1.f / 0.45f );
    case 4:     // NTSC gamma
        return powf( v, 2.2f );
    case 7:     // BT.1886
        return powf( v, 2.4f );
    default:
        return v;
    }
}

static uint8_t LinearToSrgbU8( float linear )
{
    if( linear <= 0.f ) return 0;
    if( linear >= 1.f ) return 255;
    const float srgb = linear <= 0.0031308f ? linear * 12.92f : 1.055f * powf( linear, 1.f / 2.4f ) - 0.055f;
    return uint8_t( srgb * 255.f + 0.5f );
}

static void ApplyKtxSdrPost( Bitmap& bmp, bool flipHorizontal, bool flipVertical,
                             bool premultiplied, uint8_t transferFunction )
{
    if( flipHorizontal ) bmp.FlipHorizontal();
    if( flipVertical ) bmp.FlipVertical();
    if( premultiplied ) UnpremultiplyAlpha( bmp.Data(), bmp.Width(), bmp.Height() );

    if( transferFunction == 1 || transferFunction == 3 || transferFunction == 4 || transferFunction == 7 )
    {
        uint8_t lut[256];
        for( int i = 0; i < 256; ++i ) lut[i] = LinearToSrgbU8( DecodeTransfer( float( i ) / 255.f, transferFunction ) );
        uint8_t* p = bmp.Data();
        const size_t pixels = size_t( bmp.Width() ) * bmp.Height();
        for( size_t i = 0; i < pixels; ++i )
        {
            p[i * 4 + 0] = lut[p[i * 4 + 0]];
            p[i * 4 + 1] = lut[p[i * 4 + 1]];
            p[i * 4 + 2] = lut[p[i * 4 + 2]];
        }
    }
}

static void ApplyKtxHdrPost( BitmapHdr& hdr, bool flipHorizontal, bool flipVertical,
                             bool premultiplied, uint8_t transferFunction )
{
    if( flipHorizontal ) hdr.FlipHorizontal();
    if( flipVertical ) hdr.FlipVertical();
    if( premultiplied ) UnpremultiplyAlphaHdr( hdr.Data(), hdr.Width(), hdr.Height() );

    if( transferFunction == 2 || transferFunction == 3 || transferFunction == 4 || transferFunction == 7 )
    {
        half_float::half* p = hdr.Data();
        const size_t pixels = size_t( hdr.Width() ) * hdr.Height();
        for( size_t i = 0; i < pixels; ++i )
        {
            p[i * 4 + 0] = half_float::half( DecodeTransfer( float( p[i * 4 + 0] ), transferFunction ) );
            p[i * 4 + 1] = half_float::half( DecodeTransfer( float( p[i * 4 + 1] ), transferFunction ) );
            p[i * 4 + 2] = half_float::half( DecodeTransfer( float( p[i * 4 + 2] ), transferFunction ) );
        }
    }
}

static size_t RawRowPitch( uint32_t width, uint8_t bytesPerPixel, bool ktx1 )
{
    size_t pitch = size_t( width ) * bytesPerPixel;
    if( ktx1 ) pitch = ( pitch + 3 ) & ~size_t( 3 );
    return pitch;
}

static void SwapRawRow( uint8_t* dst, const uint8_t* src, size_t rowBytes, uint32_t unit )
{
    memcpy( dst, src, rowBytes );
    if( unit <= 1 ) return;
    for( size_t i = 0; i + unit <= rowBytes; i += unit )
    {
        for( uint32_t j = 0; j < unit / 2; ++j )
        {
            const uint8_t tmp = dst[i + j];
            dst[i + j] = dst[i + unit - 1 - j];
            dst[i + unit - 1 - j] = tmp;
        }
    }
}

bool KtxLoader::ValidateDimensions( bool hdr ) const
{
    if( m_width == 0 || m_height == 0 ) return false;
    const uint32_t pixelBytes = hdr ? 8 : 4;
    if( m_width > UINT32_MAX / pixelBytes ) return false;
    if( size_t( m_width ) > SIZE_MAX / size_t( m_height ) / pixelBytes ) return false;
    if( m_rawDesc.bytesPerPixel != 0 && size_t( m_width ) > SIZE_MAX / m_rawDesc.bytesPerPixel ) return false;
    return true;
}

bool KtxLoader::InflateLevel( const uint8_t* compressed, size_t compressedSize, std::vector<uint8_t>& out ) const
{
    if( compressedSize == 0 || m_uncompressedSize == 0 ) return false;
    if( m_supercompression != 2 && m_supercompression != 3 ) return false;

    size_t expected;
    if( m_rawDesc.bytesPerPixel != 0 )
    {
        if( m_width == 0 || m_height == 0 ) return false;
        if( size_t( m_width ) > SIZE_MAX / size_t( m_height ) / 4 ) return false;
        if( size_t( m_width ) > SIZE_MAX / m_rawDesc.bytesPerPixel ) return false;
        const size_t rowPitch = RawRowPitch( m_width, m_rawDesc.bytesPerPixel, m_ktx1 );
        if( rowPitch > SIZE_MAX / m_height ) return false;
        expected = rowPitch * m_height;
    }
    else
    {
        if( m_width == 0 || m_height == 0 ) return false;
        const auto& desc = Describe( m_format );
        const size_t blocksY = ( size_t( m_height ) - 1 ) / desc.blockH + 1;
        const size_t rowPitch = BlockRowPitch( desc, m_width );
        if( rowPitch > SIZE_MAX / blocksY ) return false;
        expected = rowPitch * blocksY;
    }
    if( m_uncompressedSize != expected ) return false;

    out.resize( m_uncompressedSize );
    if( m_supercompression == 3 )
    {
        if( compressedSize > ULONG_MAX || m_uncompressedSize > ULONG_MAX ) return false;
        uLongf destLen = uLongf( m_uncompressedSize );
        const int ret = uncompress( out.data(), &destLen, compressed, uLong( compressedSize ) );
        return ret == Z_OK && destLen == m_uncompressedSize;
    }

    const size_t ret = ZSTD_decompress( out.data(), out.size(), compressed, compressedSize );
    return !ZSTD_isError( ret ) && ret == m_uncompressedSize;
}

KtxLoader::KtxLoader( std::shared_ptr<FileWrapper> file, ToneMap::Operator tonemap, TaskDispatch* td )
    : m_valid( false )
    , m_file( std::move( file ) )
    , m_tonemap( tonemap )
    , m_td( td )
    , m_format( BlockFormat::BC1 )
    , m_rawDesc{}
    , m_width( 0 )
    , m_height( 0 )
    , m_offset( 0 )
    , m_size( 0 )
    , m_supercompression( 0 )
    , m_uncompressedSize( 0 )
    , m_ktx1( false )
    , m_rawSwapUnit( 1 )
    , m_flipHorizontal( false )
    , m_flipVertical( false )
    , m_premultipliedAlpha( false )
    , m_hasSourceColorspace( false )
    , m_sourceColorspace( Colorspace::BT709 )
    , m_transferFunction( 0 )
{
    uint8_t identifier[12];
    fseek( *m_file, 0, SEEK_SET );
    if( fread( identifier, 1, sizeof( identifier ), *m_file ) != sizeof( identifier ) ) return;

    if( memcmp( identifier, ktx1Identifier, sizeof( identifier ) ) == 0 )
    {
        uint8_t header[64];
        fseek( *m_file, 0, SEEK_SET );
        if( fread( header, 1, sizeof( header ), *m_file ) != sizeof( header ) ) return;

        uint32_t endianness, glTypeSize, glInternalFormat, width, height, depth, layers, faces, kvSize;
        memcpy( &endianness, header + 12, 4 );
        memcpy( &glTypeSize, header + 20, 4 );
        memcpy( &glInternalFormat, header + 28, 4 );
        memcpy( &width, header + 36, 4 );
        memcpy( &height, header + 40, 4 );
        memcpy( &depth, header + 44, 4 );
        memcpy( &layers, header + 48, 4 );
        memcpy( &faces, header + 52, 4 );
        memcpy( &kvSize, header + 60, 4 );

        bool swap = false;
        if( endianness == 0x01020304 ) swap = true;
        else if( endianness != 0x04030201 ) return;
        if( swap )
        {
            glTypeSize = Swap32( glTypeSize );
            glInternalFormat = Swap32( glInternalFormat );
            width = Swap32( width );
            height = Swap32( height );
            depth = Swap32( depth );
            layers = Swap32( layers );
            faces = Swap32( faces );
            kvSize = Swap32( kvSize );
        }
        if( glTypeSize > 4 ) return;
        if( !MapKtx1Format( glInternalFormat, m_format ) &&
            !MapKtx1RawFormat( glInternalFormat, m_rawDesc ) ) return;
        if( width == 0 || height == 0 || depth != 0 || layers > 1 || faces != 1 ) return;

        const size_t imageSizeOffset = 64 + size_t( kvSize );
        uint32_t imageSize;
        fseek( *m_file, imageSizeOffset, SEEK_SET );
        if( fread( &imageSize, 1, 4, *m_file ) != 4 ) return;
        if( swap ) imageSize = Swap32( imageSize );

        m_width = width;
        m_height = height;
        m_offset = imageSizeOffset + 4;
        m_size = imageSize;
        m_ktx1 = true;
        if( swap && glTypeSize > 1 ) m_rawSwapUnit = glTypeSize;
        if( kvSize > 0 )
        {
            std::vector<uint8_t> kv;
            if( ReadFileRange( *m_file, 64, kvSize, kv ) )
            {
                ParseKeyValueData( kv.data(), kv.size(), swap, m_flipHorizontal, m_flipVertical );
            }
        }
        m_valid = true;
    }
    else if( memcmp( identifier, ktx2Identifier, sizeof( identifier ) ) == 0 )
    {
        uint8_t header[80];
        fseek( *m_file, 0, SEEK_SET );
        if( fread( header, 1, sizeof( header ), *m_file ) != sizeof( header ) ) return;

        uint32_t vkFormat, width, height, depth, layers, faces, supercompression;
        uint32_t dfdOffset, dfdLength, kvdOffset, kvdLength;
        memcpy( &vkFormat, header + 12, 4 );
        memcpy( &width, header + 20, 4 );
        memcpy( &height, header + 24, 4 );
        memcpy( &depth, header + 28, 4 );
        memcpy( &layers, header + 32, 4 );
        memcpy( &faces, header + 36, 4 );
        memcpy( &supercompression, header + 44, 4 );
        memcpy( &dfdOffset, header + 48, 4 );
        memcpy( &dfdLength, header + 52, 4 );
        memcpy( &kvdOffset, header + 56, 4 );
        memcpy( &kvdLength, header + 60, 4 );

        if( supercompression != 0 && supercompression != 2 && supercompression != 3 ) return;
        if( !MapKtx2Format( vkFormat, m_format ) &&
            !MapKtx2RawFormat( vkFormat, m_rawDesc ) ) return;
        if( width == 0 || height == 0 || depth != 0 || layers > 1 || faces != 1 ) return;

        uint8_t levelIndex[24];
        fseek( *m_file, 80, SEEK_SET );
        if( fread( levelIndex, 1, sizeof( levelIndex ), *m_file ) != sizeof( levelIndex ) ) return;

        uint64_t offset, byteLength, uncompressedLength;
        memcpy( &offset, levelIndex, 8 );
        memcpy( &byteLength, levelIndex + 8, 8 );
        memcpy( &uncompressedLength, levelIndex + 16, 8 );
        if( offset > SIZE_MAX || byteLength > SIZE_MAX || uncompressedLength > SIZE_MAX ) return;

        m_width = width;
        m_height = height;
        m_offset = size_t( offset );
        m_size = size_t( byteLength );
        m_supercompression = supercompression;
        m_uncompressedSize = size_t( uncompressedLength );
        ParseKtx2Dfd( *m_file, dfdOffset, dfdLength, m_premultipliedAlpha, m_hasSourceColorspace,
                      m_sourceColorspace, m_transferFunction );
        if( kvdLength > 0 )
        {
            std::vector<uint8_t> kvd;
            if( ReadFileRange( *m_file, kvdOffset, kvdLength, kvd ) )
            {
                ParseKeyValueData( kvd.data(), kvd.size(), false, m_flipHorizontal, m_flipVertical );
            }
        }
        m_valid = true;
    }
}

bool KtxLoader::IsValidSignature( const uint8_t* buf, size_t size )
{
    if( size < 12 ) return false;
    return memcmp( buf, ktx1Identifier, 12 ) == 0 || memcmp( buf, ktx2Identifier, 12 ) == 0;
}

bool KtxLoader::IsValid() const
{
    return m_valid;
}

bool KtxLoader::IsHdr()
{
    if( !m_valid ) return false;
    if( m_rawDesc.bytesPerPixel != 0 ) return m_rawDesc.hdr;
    return Describe( m_format ).pixelFormat == PixelFormat::RGBA16F;
}

bool KtxLoader::PreferHdr()
{
    return IsHdr();
}

std::unique_ptr<Bitmap> KtxLoader::Load()
{
    CheckPanic( m_valid, "Invalid KTX file" );

    if( IsHdr() )
    {
        BitmapAccumSink acc;
        TonemappingSink tone( acc, m_tonemap, m_td );
        if( !LoadChunksHdr( tone, Colorspace::BT709 ) ) return nullptr;
        return acc.TakeBitmap();
    }

    if( !ValidateDimensions( false ) ) return nullptr;

    FileBuffer buf( m_file );
    if( buf.size() < m_offset || m_size > buf.size() - m_offset ) return nullptr;

    const uint8_t* levelData = (const uint8_t*)buf.data() + m_offset;
    size_t levelSize = m_size;
    std::vector<uint8_t> inflated;
    if( m_supercompression != 0 )
    {
        if( !InflateLevel( levelData, levelSize, inflated ) ) return nullptr;
        levelData = inflated.data();
        levelSize = inflated.size();
    }

    if( m_rawDesc.bytesPerPixel != 0 )
    {
        if( m_rawDesc.hdr ) return nullptr;
        const size_t rowPitch = RawRowPitch( m_width, m_rawDesc.bytesPerPixel, m_ktx1 );
        if( rowPitch > SIZE_MAX / m_height ) return nullptr;
        if( rowPitch * m_height > levelSize ) return nullptr;

        auto bmp = std::make_unique<Bitmap>( m_width, m_height );
        const uint8_t* src = levelData;
        if( m_rawSwapUnit > 1 )
        {
            const size_t tightRow = size_t( m_width ) * m_rawDesc.bytesPerPixel;
            std::vector<uint8_t> row( tightRow );
            for( uint32_t y = 0; y < m_height; ++y )
            {
                SwapRawRow( row.data(), src + size_t( y ) * rowPitch, tightRow, m_rawSwapUnit );
                DecodeRawSdrSurface( row.data(), tightRow, m_width, 1, m_rawDesc, bmp->Data() + size_t( y ) * m_width * 4 );
            }
        }
        else
        {
            DecodeRawSdrSurface( src, rowPitch, m_width, m_height, m_rawDesc, bmp->Data() );
        }
        ApplyKtxSdrPost( *bmp, m_flipHorizontal, m_flipVertical, m_premultipliedAlpha, m_transferFunction );
        return bmp;
    }

    const auto& desc = Describe( m_format );
    CompressedSurface surface {
        .width = m_width,
        .height = m_height,
        .format = m_format,
        .blocks = levelData,
        .size = levelSize,
        .rowPitch = BlockRowPitch( desc, m_width ),
    };
    if( !ValidateSurface( surface ) ) return nullptr;

    auto bmp = std::make_unique<Bitmap>( m_width, m_height );
    if( !DecodeSurface( surface, bmp->Data(), m_width * 4 ) ) return nullptr;
    ApplyKtxSdrPost( *bmp, m_flipHorizontal, m_flipVertical, m_premultipliedAlpha, m_transferFunction );
    return bmp;
}

std::unique_ptr<BitmapHdr> KtxLoader::LoadHdr( Colorspace colorspace )
{
    CheckPanic( m_valid, "Invalid KTX file" );
    if( !IsHdr() ) return nullptr;
    if( !ValidateDimensions( true ) ) return nullptr;

    FileBuffer buf( m_file );
    if( buf.size() < m_offset || m_size > buf.size() - m_offset ) return nullptr;

    const uint8_t* levelData = (const uint8_t*)buf.data() + m_offset;
    size_t levelSize = m_size;
    std::vector<uint8_t> inflated;
    if( m_supercompression != 0 )
    {
        if( !InflateLevel( levelData, levelSize, inflated ) ) return nullptr;
        levelData = inflated.data();
        levelSize = inflated.size();
    }

    const Colorspace sourceColorspace = m_hasSourceColorspace ? m_sourceColorspace : colorspace;

    if( m_rawDesc.bytesPerPixel != 0 )
    {
        if( !m_rawDesc.hdr ) return nullptr;
        const size_t rowPitch = RawRowPitch( m_width, m_rawDesc.bytesPerPixel, m_ktx1 );
        if( rowPitch > SIZE_MAX / m_height ) return nullptr;
        if( rowPitch * m_height > levelSize ) return nullptr;

        auto hdr = std::make_unique<BitmapHdr>( m_width, m_height, sourceColorspace );
        const uint8_t* src = levelData;
        if( m_rawSwapUnit > 1 )
        {
            const size_t tightRow = size_t( m_width ) * m_rawDesc.bytesPerPixel;
            std::vector<uint8_t> row( tightRow );
            for( uint32_t y = 0; y < m_height; ++y )
            {
                SwapRawRow( row.data(), src + size_t( y ) * rowPitch, tightRow, m_rawSwapUnit );
                DecodeRawHdrSurface( row.data(), tightRow, m_width, 1, m_rawDesc, hdr->Data() + size_t( y ) * m_width * 4 );
            }
        }
        else
        {
            DecodeRawHdrSurface( src, rowPitch, m_width, m_height, m_rawDesc, hdr->Data() );
        }
        ApplyKtxHdrPost( *hdr, m_flipHorizontal, m_flipVertical, m_premultipliedAlpha, m_transferFunction );
        if( sourceColorspace != colorspace ) hdr->SetColorspace( colorspace, m_td );
        return hdr;
    }

    const auto& desc = Describe( m_format );
    CompressedSurface surface {
        .width = m_width,
        .height = m_height,
        .format = m_format,
        .blocks = levelData,
        .size = levelSize,
        .rowPitch = BlockRowPitch( desc, m_width ),
    };
    if( !ValidateSurface( surface ) ) return nullptr;

    auto hdr = std::make_unique<BitmapHdr>( m_width, m_height, sourceColorspace );
    if( !DecodeSurfaceHdr( surface, reinterpret_cast<uint16_t*>( hdr->Data() ), m_width * 8 ) ) return nullptr;
    ApplyKtxHdrPost( *hdr, m_flipHorizontal, m_flipVertical, m_premultipliedAlpha, m_transferFunction );
    if( sourceColorspace != colorspace ) hdr->SetColorspace( colorspace, m_td );
    return hdr;
}
