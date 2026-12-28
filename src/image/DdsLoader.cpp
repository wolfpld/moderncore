#include "DdsLoader.hpp"
#include "BitmapAccumSink.hpp"
#include "TonemappingSink.hpp"
#include "image/block/BlockDecode.hpp"
#include "util/Bitmap.hpp"
#include "util/BitmapHdr.hpp"
#include "util/FileBuffer.hpp"
#include "util/FileWrapper.hpp"
#include "util/Panic.hpp"

DdsLoader::DdsLoader( std::shared_ptr<FileWrapper> file, ToneMap::Operator tonemap, TaskDispatch* td )
    : m_valid( false )
    , m_file( std::move( file ) )
    , m_tonemap( tonemap )
    , m_td( td )
{
    fseek( *m_file, 0, SEEK_SET );
    uint32_t magic;
    if( fread( &magic, 1, 4, *m_file ) != 4 || magic != 0x20534444 ) return;

    fseek( *m_file, 21*4, SEEK_SET );
    uint32_t format;
    if( fread( &format, 1, 4, *m_file ) != 4 ) return;

    switch( format )
    {
    case 0x31545844:    // BC1
        m_format = BlockFormat::BC1;
        m_offset = 128;
        break;
    case 0x33545844:    // DXT3 / BC2
        m_format = BlockFormat::BC2;
        m_offset = 128;
        break;
    case 0x35545844:    // DXT5 / BC3
        m_format = BlockFormat::BC3;
        m_offset = 128;
        break;
    case 0x31495441:    // BC4
    case 0x55344342:    // BC4U
        m_format = BlockFormat::BC4;
        m_offset = 128;
        break;
    case 0x53344342:    // BC4S
        m_format = BlockFormat::BC4_SNORM;
        m_offset = 128;
        break;
    case 0x32495441:    // BC5
    case 0x55354342:    // BC5U
        m_format = BlockFormat::BC5;
        m_offset = 128;
        break;
    case 0x53354342:    // BC5S
        m_format = BlockFormat::BC5_SNORM;
        m_offset = 128;
        break;
    case 0x30315844:    // DX10
        fseek( *m_file, 32*4, SEEK_SET );
        if( fread( &format, 1, 4, *m_file ) != 4 ) return;
        switch( format )
        {
        case 71:    // BC1_UNORM
        case 72:    // BC1_UNORM_SRGB
            m_format = BlockFormat::BC1;
            break;
        case 74:    // BC2_UNORM
        case 75:    // BC2_UNORM_SRGB
            m_format = BlockFormat::BC2;
            break;
        case 77:    // BC3_UNORM
        case 78:    // BC3_UNORM_SRGB
            m_format = BlockFormat::BC3;
            break;
        case 80:    // BC4_UNORM
            m_format = BlockFormat::BC4;
            break;
        case 81:    // BC4_SNORM
            m_format = BlockFormat::BC4_SNORM;
            break;
        case 83:    // BC5_UNORM
            m_format = BlockFormat::BC5;
            break;
        case 84:    // BC5_SNORM
            m_format = BlockFormat::BC5_SNORM;
            break;
        case 98:    // BC7_UNORM
        case 99:    // BC7_UNORM_SRGB
            m_format = BlockFormat::BC7;
            break;
        case 95:    // BC6H_UF16
            m_format = BlockFormat::BC6H_UFLOAT;
            break;
        case 96:    // BC6H_SF16
            m_format = BlockFormat::BC6H_SFLOAT;
            break;
        default:
            return;
        }
        m_offset = 148;
        break;
    default:
        return;
    }

    m_valid = true;
}

bool DdsLoader::IsValidSignature( const uint8_t* buf, size_t size )
{
    if( size < 4 ) return false;
    uint32_t magic = *(uint32_t*)buf;
    return magic == 0x20534444;
}

bool DdsLoader::IsValid() const
{
    return m_valid;
}

bool DdsLoader::IsHdr()
{
    return m_valid && Describe( m_format ).pixelFormat == PixelFormat::RGBA16F;
}

bool DdsLoader::PreferHdr()
{
    return IsHdr();
}

std::unique_ptr<Bitmap> DdsLoader::Load()
{
    CheckPanic( m_valid, "Invalid DDS file" );

    if( IsHdr() )
    {
        BitmapAccumSink acc;
        TonemappingSink tone( acc, m_tonemap, m_td );
        if( !LoadChunksHdr( tone, Colorspace::BT709 ) ) return nullptr;
        return acc.TakeBitmap();
    }

    FileBuffer buf( m_file );
    if( buf.size() < m_offset ) return nullptr;

    const auto ptr = (const uint32_t*)buf.data();
    const uint32_t width = ptr[4];
    const uint32_t height = ptr[3];
    if( width == 0 || height == 0 || width > UINT32_MAX / 4 ) return nullptr;

    const auto& desc = Describe( m_format );
    CompressedSurface surface {
        .width = width,
        .height = height,
        .format = m_format,
        .blocks = (const uint8_t*)buf.data() + m_offset,
        .size = buf.size() - m_offset,
        .rowPitch = BlockRowPitch( desc, width ),
    };
    if( !ValidateSurface( surface ) ) return nullptr;

    auto bmp = std::make_unique<Bitmap>( width, height );
    if( !DecodeSurface( surface, bmp->Data(), width * 4 ) ) return nullptr;
    return bmp;
}

std::unique_ptr<BitmapHdr> DdsLoader::LoadHdr( Colorspace colorspace )
{
    CheckPanic( m_valid, "Invalid DDS file" );
    if( !IsHdr() ) return nullptr;

    FileBuffer buf( m_file );
    if( buf.size() < m_offset ) return nullptr;

    const auto ptr = (const uint32_t*)buf.data();
    const uint32_t width = ptr[4];
    const uint32_t height = ptr[3];
    if( width == 0 || height == 0 || width > UINT32_MAX / 8 ) return nullptr;

    const auto& desc = Describe( m_format );
    CompressedSurface surface {
        .width = width,
        .height = height,
        .format = m_format,
        .blocks = (const uint8_t*)buf.data() + m_offset,
        .size = buf.size() - m_offset,
        .rowPitch = BlockRowPitch( desc, width ),
    };
    if( !ValidateSurface( surface ) ) return nullptr;

    auto hdr = std::make_unique<BitmapHdr>( width, height, colorspace );
    if( !DecodeSurfaceHdr( surface, reinterpret_cast<uint16_t*>( hdr->Data() ), width * 8 ) ) return nullptr;
    return hdr;
}
