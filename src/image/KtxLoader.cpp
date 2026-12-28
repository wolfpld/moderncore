#include <string.h>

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

KtxLoader::KtxLoader( std::shared_ptr<FileWrapper> file, ToneMap::Operator tonemap, TaskDispatch* td )
    : m_valid( false )
    , m_file( std::move( file ) )
    , m_tonemap( tonemap )
    , m_td( td )
{
    uint8_t identifier[12];
    fseek( *m_file, 0, SEEK_SET );
    if( fread( identifier, 1, sizeof( identifier ), *m_file ) != sizeof( identifier ) ) return;

    if( memcmp( identifier, ktx1Identifier, sizeof( identifier ) ) == 0 )
    {
        uint8_t header[64];
        fseek( *m_file, 0, SEEK_SET );
        if( fread( header, 1, sizeof( header ), *m_file ) != sizeof( header ) ) return;

        uint32_t endianness, glInternalFormat, width, height, depth, layers, faces, kvSize;
        memcpy( &endianness, header + 12, 4 );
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
            glInternalFormat = Swap32( glInternalFormat );
            width = Swap32( width );
            height = Swap32( height );
            depth = Swap32( depth );
            layers = Swap32( layers );
            faces = Swap32( faces );
            kvSize = Swap32( kvSize );
        }
        if( !MapKtx1Format( glInternalFormat, m_format ) ) return;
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
        m_valid = true;
    }
    else if( memcmp( identifier, ktx2Identifier, sizeof( identifier ) ) == 0 )
    {
        uint8_t header[80];
        fseek( *m_file, 0, SEEK_SET );
        if( fread( header, 1, sizeof( header ), *m_file ) != sizeof( header ) ) return;

        uint32_t vkFormat, width, height, depth, layers, faces, supercompression;
        memcpy( &vkFormat, header + 12, 4 );
        memcpy( &width, header + 20, 4 );
        memcpy( &height, header + 24, 4 );
        memcpy( &depth, header + 28, 4 );
        memcpy( &layers, header + 32, 4 );
        memcpy( &faces, header + 36, 4 );
        memcpy( &supercompression, header + 44, 4 );

        if( supercompression != 0 ) return;
        if( !MapKtx2Format( vkFormat, m_format ) ) return;
        if( width == 0 || height == 0 || depth != 0 || layers > 1 || faces != 1 ) return;

        uint8_t levelIndex[24];
        fseek( *m_file, 80, SEEK_SET );
        if( fread( levelIndex, 1, sizeof( levelIndex ), *m_file ) != sizeof( levelIndex ) ) return;

        uint64_t offset, byteLength;
        memcpy( &offset, levelIndex, 8 );
        memcpy( &byteLength, levelIndex + 8, 8 );
        if( offset > SIZE_MAX || byteLength > SIZE_MAX ) return;

        m_width = width;
        m_height = height;
        m_offset = size_t( offset );
        m_size = size_t( byteLength );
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
    return m_valid && Describe( m_format ).pixelFormat == PixelFormat::RGBA16F;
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

    FileBuffer buf( m_file );
    if( buf.size() < m_offset || m_size > buf.size() - m_offset ) return nullptr;
    if( m_width == 0 || m_height == 0 || m_width > UINT32_MAX / 4 ) return nullptr;

    const auto& desc = Describe( m_format );
    CompressedSurface surface {
        .width = m_width,
        .height = m_height,
        .format = m_format,
        .blocks = (const uint8_t*)buf.data() + m_offset,
        .size = m_size,
        .rowPitch = BlockRowPitch( desc, m_width ),
    };
    if( !ValidateSurface( surface ) ) return nullptr;

    auto bmp = std::make_unique<Bitmap>( m_width, m_height );
    if( !DecodeSurface( surface, bmp->Data(), m_width * 4 ) ) return nullptr;
    return bmp;
}

std::unique_ptr<BitmapHdr> KtxLoader::LoadHdr( Colorspace colorspace )
{
    CheckPanic( m_valid, "Invalid KTX file" );
    if( !IsHdr() ) return nullptr;

    FileBuffer buf( m_file );
    if( buf.size() < m_offset || m_size > buf.size() - m_offset ) return nullptr;
    if( m_width == 0 || m_height == 0 || m_width > UINT32_MAX / 8 ) return nullptr;

    const auto& desc = Describe( m_format );
    CompressedSurface surface {
        .width = m_width,
        .height = m_height,
        .format = m_format,
        .blocks = (const uint8_t*)buf.data() + m_offset,
        .size = m_size,
        .rowPitch = BlockRowPitch( desc, m_width ),
    };
    if( !ValidateSurface( surface ) ) return nullptr;

    auto hdr = std::make_unique<BitmapHdr>( m_width, m_height, colorspace );
    if( !DecodeSurfaceHdr( surface, reinterpret_cast<uint16_t*>( hdr->Data() ), m_width * 8 ) ) return nullptr;
    return hdr;
}
