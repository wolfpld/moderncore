#include <string.h>

#include "PvrLoader.hpp"
#include "BitmapAccumSink.hpp"
#include "TonemappingSink.hpp"
#include "image/RawPixelFormat.hpp"
#include "image/block/BlockDecode.hpp"
#include "util/Bitmap.hpp"
#include "util/BitmapHdr.hpp"
#include "util/FileBuffer.hpp"
#include "util/FileWrapper.hpp"
#include "util/Panic.hpp"

PvrLoader::PvrLoader( std::shared_ptr<FileWrapper> file, ToneMap::Operator tonemap, TaskDispatch* td )
    : m_valid( false )
    , m_file( std::move( file ) )
    , m_tonemap( tonemap )
    , m_td( td )
    , m_format( BlockFormat::BC1 )
    , m_v2( false )
    , m_premultipliedAlpha( false )
    , m_flipHorizontal( false )
    , m_flipVertical( false )
{
    fseek( *m_file, 0, SEEK_SET );
    uint32_t magic;
    if( fread( &magic, 1, 4, *m_file ) != 4 ) return;

    if( magic == 52 )
    {
        uint8_t header[52];
        fseek( *m_file, 0, SEEK_SET );
        if( fread( header, 1, sizeof( header ), *m_file ) != sizeof( header ) ) return;
        if( memcmp( header + 44, "PVR!", 4 ) != 0 ) return;

        const uint32_t flags = uint32_t( header[16] ) | ( uint32_t( header[17] ) << 8 ) |
                               ( uint32_t( header[18] ) << 16 ) | ( uint32_t( header[19] ) << 24 );
        const uint32_t pf = flags & 0xFF;
        if( flags & 0x200 ) return; // Twiddled texture data is unsupported.

        switch( pf )
        {
        case 0x20:    // DXT1
            m_format = BlockFormat::BC1;
            break;
        case 0x21:    // DXT2 / premultiplied BC2
            m_format = BlockFormat::BC2;
            m_premultipliedAlpha = true;
            break;
        case 0x22:    // DXT3 / BC2
            m_format = BlockFormat::BC2;
            break;
        case 0x23:    // DXT4 / premultiplied BC3
            m_format = BlockFormat::BC3;
            m_premultipliedAlpha = true;
            break;
        case 0x24:    // DXT5 / BC3
            m_format = BlockFormat::BC3;
            break;
        case 0x36:    // ETC
            m_format = BlockFormat::ETC1_RGB8;
            break;
        default:
            return;
        }

        if( flags & 0x10000 ) m_flipVertical = true;
        m_v2 = true;
        m_valid = true;
        return;
    }

    if( magic != 0x03525650 ) return;

    fseek( *m_file, 4, SEEK_SET );
    uint32_t flags;
    if( fread( &flags, 1, 4, *m_file ) != 4 ) return;
    if( flags & 0x02 ) m_premultipliedAlpha = true;

    fseek( *m_file, 4*2, SEEK_SET );
    uint32_t format;
    if( fread( &format, 1, 4, *m_file ) != 4 ) return;

    fseek( *m_file, 4*4, SEEK_SET );
    uint32_t colourSpace;
    if( fread( &colourSpace, 1, 4, *m_file ) != 4 ) return;

    fseek( *m_file, 4*5, SEEK_SET );
    uint32_t channelType;
    if( fread( &channelType, 1, 4, *m_file ) != 4 ) return;

    switch( format )
    {
    case 6:     // ETC1
        m_format = BlockFormat::ETC1_RGB8;
        break;
    case 7:     // DXT1 / BC1
        m_format = BlockFormat::BC1;
        break;
    case 8:     // DXT2 / premultiplied BC2
        m_format = BlockFormat::BC2;
        m_premultipliedAlpha = true;
        break;
    case 9:     // DXT3 / BC2
        m_format = BlockFormat::BC2;
        break;
    case 10:    // DXT4 / premultiplied BC3
        m_format = BlockFormat::BC3;
        m_premultipliedAlpha = true;
        break;
    case 11:    // DXT5 / BC3
        m_format = BlockFormat::BC3;
        break;
    case 12:    // BC4
        m_format = ( channelType == 1 || channelType == 5 || channelType == 9 ) ? BlockFormat::BC4_SNORM : BlockFormat::BC4;
        break;
    case 13:    // BC5
        m_format = ( channelType == 1 || channelType == 5 || channelType == 9 ) ? BlockFormat::BC5_SNORM : BlockFormat::BC5;
        break;
    case 14:    // BC6H
        m_format = channelType == 12 ? BlockFormat::BC6H_SFLOAT : BlockFormat::BC6H_UFLOAT;
        break;
    case 15:    // BC7
        m_format = BlockFormat::BC7;
        break;
    case 22:    // ETC2 RGB
        m_format = BlockFormat::ETC2_RGB8;
        break;
    case 23:    // ETC2 RGBA
        m_format = BlockFormat::ETC2_RGBA8;
        break;
    case 24:    // ETC2 RGB A1
        m_format = BlockFormat::ETC2_RGB8_A1;
        break;
    case 25:    // EAC R11
        m_format = ( channelType == 1 || channelType == 5 || channelType == 9 ) ? BlockFormat::ETC2_R11_SNORM : BlockFormat::ETC2_R11;
        break;
    case 26:    // EAC RG11
        m_format = ( channelType == 1 || channelType == 5 || channelType == 9 ) ? BlockFormat::ETC2_RG11_SNORM : BlockFormat::ETC2_RG11;
        break;
    case 27:    // ASTC 4x4
    case 28:    // ASTC 5x4
    case 29:    // ASTC 5x5
    case 30:    // ASTC 6x5
    case 31:    // ASTC 6x6
    case 32:    // ASTC 8x5
    case 33:    // ASTC 8x6
    case 34:    // ASTC 8x8
    case 35:    // ASTC 10x5
    case 36:    // ASTC 10x6
    case 37:    // ASTC 10x8
    case 38:    // ASTC 10x10
    case 39:    // ASTC 12x10
    case 40:    // ASTC 12x12
        if( channelType == 12 )
        {
            m_format = AstcFormat( format - 27, AstcMode::SFloat );
        }
        else
        {
            m_format = AstcFormat( format - 27, colourSpace == 1 ? AstcMode::SRGB : AstcMode::UNorm );
        }
        break;
    default:
        return;
    }

    fseek( *m_file, 48, SEEK_SET );
    uint32_t metaDataSize;
    if( fread( &metaDataSize, 1, 4, *m_file ) == 4 && metaDataSize > 0 )
    {
        fseek( *m_file, 52, SEEK_SET );
        uint32_t consumed = 0;
        while( consumed + 12 <= metaDataSize )
        {
            uint8_t chunk[12];
            if( fread( chunk, 1, sizeof( chunk ), *m_file ) != sizeof( chunk ) ) break;
            uint32_t key, dataSize;
            memcpy( &key, chunk + 4, 4 );
            memcpy( &dataSize, chunk + 8, 4 );
            consumed += 12;
            if( dataSize > metaDataSize - consumed ) break;

            static constexpr uint8_t pvr3FourCC[4] = { 'P', 'V', 'R', 3 };
            if( memcmp( chunk, pvr3FourCC, 4 ) == 0 && key == 3 && dataSize >= 3 )
            {
                uint8_t orientation[3];
                if( fread( orientation, 1, sizeof( orientation ), *m_file ) == sizeof( orientation ) )
                {
                    if( orientation[0] ) m_flipHorizontal = true;
                    if( orientation[1] ) m_flipVertical = true;
                }
                if( dataSize > 3 ) fseek( *m_file, long( dataSize - 3 ), SEEK_CUR );
            }
            else
            {
                fseek( *m_file, long( dataSize ), SEEK_CUR );
            }
            consumed += dataSize;
        }
    }

    m_valid = true;
}

bool PvrLoader::IsValid() const
{
    return m_valid;
}

bool PvrLoader::IsHdr()
{
    return m_valid && Describe( m_format ).pixelFormat == PixelFormat::RGBA16F;
}

bool PvrLoader::PreferHdr()
{
    return IsHdr();
}

bool PvrLoader::IsValidSignature( const uint8_t* buf, size_t size )
{
    if( size < 4 ) return false;
    uint32_t magic;
    memcpy( &magic, buf, 4 );
    return magic == 0x03525650 || magic == 52;
}

std::unique_ptr<Bitmap> PvrLoader::Load()
{
    CheckPanic( m_valid, "Invalid PVR file" );

    if( IsHdr() )
    {
        BitmapAccumSink acc;
        TonemappingSink tone( acc, m_tonemap, m_td );
        if( !LoadChunksHdr( tone, Colorspace::BT709 ) ) return nullptr;
        return acc.TakeBitmap();
    }

    FileBuffer buf( m_file );
    if( buf.size() < 52 ) return nullptr;

    const auto ptr = (const uint32_t*)buf.data();
    const uint32_t width = m_v2 ? ptr[2] : ptr[7];
    const uint32_t height = m_v2 ? ptr[1] : ptr[6];
    if( width == 0 || height == 0 || width > UINT32_MAX / 4 ) return nullptr;

    const size_t offset = m_v2 ? 52 : 52 + size_t( *( ptr + 12 ) );
    if( offset > buf.size() ) return nullptr;

    const auto& desc = Describe( m_format );
    CompressedSurface surface {
        .width = width,
        .height = height,
        .format = m_format,
        .blocks = (const uint8_t*)buf.data() + offset,
        .size = buf.size() - offset,
        .rowPitch = BlockRowPitch( desc, width ),
    };
    if( !ValidateSurface( surface ) ) return nullptr;

    auto bmp = std::make_unique<Bitmap>( width, height );
    if( !DecodeSurface( surface, bmp->Data(), width * 4 ) ) return nullptr;
    if( m_flipHorizontal ) bmp->FlipHorizontal();
    if( m_flipVertical ) bmp->FlipVertical();
    if( m_premultipliedAlpha ) UnpremultiplyAlpha( bmp->Data(), width, height );
    return bmp;
}

std::unique_ptr<BitmapHdr> PvrLoader::LoadHdr( Colorspace colorspace )
{
    CheckPanic( m_valid, "Invalid PVR file" );
    if( !IsHdr() ) return nullptr;

    FileBuffer buf( m_file );
    if( buf.size() < 52 ) return nullptr;

    const auto ptr = (const uint32_t*)buf.data();
    const uint32_t width = m_v2 ? ptr[2] : ptr[7];
    const uint32_t height = m_v2 ? ptr[1] : ptr[6];
    if( width == 0 || height == 0 || width > UINT32_MAX / 8 ) return nullptr;

    const size_t offset = m_v2 ? 52 : 52 + size_t( *( ptr + 12 ) );
    if( offset > buf.size() ) return nullptr;

    const auto& desc = Describe( m_format );
    CompressedSurface surface {
        .width = width,
        .height = height,
        .format = m_format,
        .blocks = (const uint8_t*)buf.data() + offset,
        .size = buf.size() - offset,
        .rowPitch = BlockRowPitch( desc, width ),
    };
    if( !ValidateSurface( surface ) ) return nullptr;

    auto hdr = std::make_unique<BitmapHdr>( width, height, colorspace );
    if( !DecodeSurfaceHdr( surface, reinterpret_cast<uint16_t*>( hdr->Data() ), width * 8 ) ) return nullptr;
    if( m_flipHorizontal ) hdr->FlipHorizontal();
    if( m_flipVertical ) hdr->FlipVertical();
    if( m_premultipliedAlpha ) UnpremultiplyAlphaHdr( hdr->Data(), width, height );
    return hdr;
}
