#include <bit>
#include <math.h>
#include <string.h>

#include "contrib/half.hpp"

#include "DdsLoader.hpp"
#include "BitmapAccumSink.hpp"
#include "TonemappingSink.hpp"
#include "image/RawPixelFormat.hpp"
#include "image/block/BlockDecode.hpp"
#include "util/Bitmap.hpp"
#include "util/BitmapHdr.hpp"
#include "util/FileBuffer.hpp"
#include "util/FileWrapper.hpp"
#include "util/Panic.hpp"

static constexpr uint32_t DDPF_ALPHAPIXELS = 0x1;
static constexpr uint32_t DDPF_ALPHA = 0x2;
static constexpr uint32_t DDPF_FOURCC = 0x4;
static constexpr uint32_t DDSD_PITCH = 0x8;
static constexpr uint32_t DDPF_RGB = 0x40;
static constexpr uint32_t DDPF_LUMINANCE = 0x20000;

static bool MaskBounds( uint32_t mask, uint32_t bitsPerPixel, uint32_t& shift, uint32_t& width )
{
    if( mask == 0 )
    {
        shift = 0;
        width = 0;
        return true;
    }
    if( bitsPerPixel < 32 && ( mask >> bitsPerPixel ) != 0 ) return false;
    shift = uint32_t( std::countr_zero( mask ) );
    const uint32_t m = mask >> shift;
    if( ( m & ( m + 1 ) ) != 0 ) return false;
    width = uint32_t( std::bit_width( m ) );
    return true;
}

static constexpr DdsRawChannelDesc RawCh( DdsRawChannelType type, uint16_t bitOffset, uint16_t bitWidth )
{
    return { type, bitOffset, bitWidth };
}

static constexpr DdsRawChannelDesc RawNone()
{
    return RawCh( DdsRawChannelType::Unorm, 0, 0 );
}

static constexpr DdsRawChannelDesc RawU( uint16_t bitOffset, uint16_t bitWidth )
{
    return RawCh( DdsRawChannelType::Unorm, bitOffset, bitWidth );
}

static constexpr DdsRawChannelDesc RawS( uint16_t bitOffset, uint16_t bitWidth )
{
    return RawCh( DdsRawChannelType::Snorm, bitOffset, bitWidth );
}

static constexpr DdsRawChannelDesc RawF16( uint16_t byteOffset )
{
    return RawCh( DdsRawChannelType::Float16, uint16_t( byteOffset * 8 ), 16 );
}

static constexpr DdsRawChannelDesc RawF32( uint16_t byteOffset )
{
    return RawCh( DdsRawChannelType::Float32, uint16_t( byteOffset * 8 ), 32 );
}

static constexpr DdsRawChannelDesc RawF11( uint16_t bitOffset )
{
    return RawCh( DdsRawChannelType::Float11, bitOffset, 11 );
}

static constexpr DdsRawChannelDesc RawF10( uint16_t bitOffset )
{
    return RawCh( DdsRawChannelType::Float10, bitOffset, 10 );
}

static constexpr DdsRawChannelDesc RawF9E5( uint16_t bitOffset )
{
    return RawCh( DdsRawChannelType::Float9E5, bitOffset, 9 );
}

static constexpr DdsRawFormatDesc RawDesc( uint8_t bytesPerPixel, bool hdr,
                                           DdsRawChannelDesc r, DdsRawChannelDesc g,
                                           DdsRawChannelDesc b, DdsRawChannelDesc a,
                                           uint16_t sharedExpBitOffset = 0 )
{
    return { bytesPerPixel, hdr, { r, g, b, a }, sharedExpBitOffset };
}

struct DxgiRawFormatEntry
{
    uint32_t dxgiFormat;
    DdsRawFormatDesc desc;
};

static constexpr DxgiRawFormatEntry g_dxgiRawFormats[] = {
    { 2,   RawDesc( 16, true,  RawF32( 0 ), RawF32( 4 ), RawF32( 8 ), RawF32( 12 ) ) },     // R32G32B32A32_FLOAT
    { 6,   RawDesc( 12, true,  RawF32( 0 ), RawF32( 4 ), RawF32( 8 ), RawNone() ) },        // R32G32B32_FLOAT
    { 10,  RawDesc( 8,  true,  RawF16( 0 ), RawF16( 2 ), RawF16( 4 ), RawF16( 6 ) ) },      // R16G16B16A16_FLOAT
    { 11,  RawDesc( 8,  false, RawU( 0, 16 ), RawU( 16, 16 ), RawU( 32, 16 ), RawU( 48, 16 ) ) }, // R16G16B16A16_UNORM
    { 13,  RawDesc( 8,  false, RawS( 0, 16 ), RawS( 16, 16 ), RawS( 32, 16 ), RawS( 48, 16 ) ) }, // R16G16B16A16_SNORM
    { 16,  RawDesc( 8,  true,  RawF32( 0 ), RawF32( 4 ), RawNone(), RawNone() ) },          // R32G32_FLOAT
    { 24,  RawDesc( 4,  false, RawU( 0, 10 ), RawU( 10, 10 ), RawU( 20, 10 ), RawU( 30, 2 ) ) },  // R10G10B10A2_UNORM
    { 26,  RawDesc( 4,  true,  RawF11( 0 ), RawF11( 11 ), RawF10( 22 ), RawNone() ) },      // R11G11B10_FLOAT
    { 28,  RawDesc( 4,  false, RawU( 0, 8 ), RawU( 8, 8 ), RawU( 16, 8 ), RawU( 24, 8 ) ) },// R8G8B8A8_UNORM
    { 29,  RawDesc( 4,  false, RawU( 0, 8 ), RawU( 8, 8 ), RawU( 16, 8 ), RawU( 24, 8 ) ) },// R8G8B8A8_UNORM_SRGB
    { 31,  RawDesc( 4,  false, RawS( 0, 8 ), RawS( 8, 8 ), RawS( 16, 8 ), RawS( 24, 8 ) ) },// R8G8B8A8_SNORM
    { 34,  RawDesc( 4,  true,  RawF16( 0 ), RawF16( 2 ), RawNone(), RawNone() ) },          // R16G16_FLOAT
    { 35,  RawDesc( 4,  false, RawU( 0, 16 ), RawU( 16, 16 ), RawNone(), RawNone() ) },     // R16G16_UNORM
    { 37,  RawDesc( 4,  false, RawS( 0, 16 ), RawS( 16, 16 ), RawNone(), RawNone() ) },     // R16G16_SNORM
    { 41,  RawDesc( 4,  true,  RawF32( 0 ), RawNone(), RawNone(), RawNone() ) },            // R32_FLOAT
    { 49,  RawDesc( 2,  false, RawU( 0, 8 ), RawU( 8, 8 ), RawNone(), RawNone() ) },        // R8G8_UNORM
    { 51,  RawDesc( 2,  false, RawS( 0, 8 ), RawS( 8, 8 ), RawNone(), RawNone() ) },        // R8G8_SNORM
    { 54,  RawDesc( 2,  true,  RawF16( 0 ), RawNone(), RawNone(), RawNone() ) },            // R16_FLOAT
    { 56,  RawDesc( 2,  false, RawU( 0, 16 ), RawNone(), RawNone(), RawNone() ) },          // R16_UNORM
    { 58,  RawDesc( 2,  false, RawS( 0, 16 ), RawNone(), RawNone(), RawNone() ) },          // R16_SNORM
    { 61,  RawDesc( 1,  false, RawU( 0, 8 ), RawNone(), RawNone(), RawNone() ) },           // R8_UNORM
    { 63,  RawDesc( 1,  false, RawS( 0, 8 ), RawNone(), RawNone(), RawNone() ) },           // R8_SNORM
    { 65,  RawDesc( 1,  false, RawNone(), RawNone(), RawNone(), RawU( 0, 8 ) ) },           // A8_UNORM
    { 67,  RawDesc( 4,  true,  RawF9E5( 0 ), RawF9E5( 9 ), RawF9E5( 18 ), RawNone(), 27 ) },// R9G9B9E5_SHAREDEXP
    { 85,  RawDesc( 2,  false, RawU( 11, 5 ), RawU( 5, 6 ), RawU( 0, 5 ), RawNone() ) },    // B5G6R5_UNORM
    { 86,  RawDesc( 2,  false, RawU( 10, 5 ), RawU( 5, 5 ), RawU( 0, 5 ), RawU( 15, 1 ) ) },// B5G5R5A1_UNORM
    { 87,  RawDesc( 4,  false, RawU( 16, 8 ), RawU( 8, 8 ), RawU( 0, 8 ), RawU( 24, 8 ) ) },// B8G8R8A8_UNORM
    { 88,  RawDesc( 4,  false, RawU( 16, 8 ), RawU( 8, 8 ), RawU( 0, 8 ), RawNone() ) },    // B8G8R8X8_UNORM
    { 91,  RawDesc( 4,  false, RawU( 16, 8 ), RawU( 8, 8 ), RawU( 0, 8 ), RawU( 24, 8 ) ) },// B8G8R8A8_UNORM_SRGB
    { 93,  RawDesc( 4,  false, RawU( 16, 8 ), RawU( 8, 8 ), RawU( 0, 8 ), RawNone() ) },    // B8G8R8X8_UNORM_SRGB
    { 115, RawDesc( 2,  false, RawU( 8, 4 ), RawU( 4, 4 ), RawU( 0, 4 ), RawU( 12, 4 ) ) }, // B4G4R4A4_UNORM
    { 191, RawDesc( 2,  false, RawU( 12, 4 ), RawU( 8, 4 ), RawU( 4, 4 ), RawU( 0, 4 ) ) }, // A4B4G4R4_UNORM
};

static uint64_t ReadLEBytes( const uint8_t* src, uint32_t bytes )
{
    uint64_t v = 0;
    for( uint32_t i = 0; i < bytes; ++i ) v |= uint64_t( src[i] ) << ( i * 8 );
    return v;
}

static uint32_t ExtractBits( const uint8_t* src, uint16_t bitOffset, uint16_t bitWidth )
{
    const uint32_t bytes = ( uint32_t( bitOffset ) + bitWidth + 7 ) / 8;
    const uint64_t mask = ( uint64_t( 1 ) << bitWidth ) - 1;
    return uint32_t( ( ReadLEBytes( src, bytes ) >> bitOffset ) & mask );
}

static uint8_t DecodeSdrChannel( const uint8_t* src, const DdsRawChannelDesc& ch, uint8_t absent )
{
    if( ch.bitWidth == 0 ) return absent;
    const uint32_t v = ExtractBits( src, ch.bitOffset, ch.bitWidth );
    if( ch.type == DdsRawChannelType::Snorm )
    {
        int64_t s = int64_t( v );
        if( v & ( 1u << ( ch.bitWidth - 1 ) ) ) s -= int64_t( uint64_t( 1 ) << ch.bitWidth );
        const int64_t maxPos = ( int64_t( 1 ) << ( ch.bitWidth - 1 ) ) - 1;
        if( s < -maxPos ) s = -maxPos;
        else if( s > maxPos ) s = maxPos;
        return uint8_t( ( ( s + maxPos ) * 255 + maxPos ) / ( 2 * maxPos ) );
    }
    const uint64_t max = ( uint64_t( 1 ) << ch.bitWidth ) - 1;
    return uint8_t( ( uint64_t( v ) * 255 + max / 2 ) / max );
}

static uint16_t FloatToHalfBits( float f )
{
    half_float::half h( f );
    uint16_t bits;
    memcpy( &bits, &h, sizeof( bits ) );
    return bits;
}

static float DecodePartialFloat( uint32_t v, uint32_t mantBits )
{
    const uint32_t exp = v >> mantBits;
    const uint32_t mant = v & ( ( 1u << mantBits ) - 1 );
    if( exp == 0 ) return ldexpf( float( mant ), 1 - 15 - int( mantBits ) );
    return ldexpf( 1.f + float( mant ) / float( 1u << mantBits ), int( exp ) - 15 );
}

static uint16_t DecodeHdrChannel( const uint8_t* src, const DdsRawChannelDesc& ch,
                                  const DdsRawFormatDesc& desc, uint16_t absent )
{
    if( ch.bitWidth == 0 ) return absent;
    switch( ch.type )
    {
    case DdsRawChannelType::Float16:
        return uint16_t( ReadLEBytes( src + ( ch.bitOffset / 8 ), 2 ) );
    case DdsRawChannelType::Float32:
    {
        const uint32_t bits = uint32_t( ReadLEBytes( src + ( ch.bitOffset / 8 ), 4 ) );
        float f;
        memcpy( &f, &bits, 4 );
        return FloatToHalfBits( f );
    }
    case DdsRawChannelType::Float11:
        return FloatToHalfBits( DecodePartialFloat( ExtractBits( src, ch.bitOffset, 11 ), 6 ) );
    case DdsRawChannelType::Float10:
        return FloatToHalfBits( DecodePartialFloat( ExtractBits( src, ch.bitOffset, 10 ), 5 ) );
    case DdsRawChannelType::Float9E5:
    {
        const uint32_t exp = ExtractBits( src, desc.sharedExpBitOffset, 5 );
        const uint32_t mant = ExtractBits( src, ch.bitOffset, 9 );
        return FloatToHalfBits( ldexpf( float( mant ), int( exp ) - 24 ) );
    }
    default:
        return absent;
    }
}

static void StoreHalfBits( half_float::half* dst, uint16_t bits )
{
    memcpy( dst, &bits, sizeof( bits ) );
}

static bool IsByteAlignedSdr( const DdsRawFormatDesc& desc )
{
    for( int i = 0; i < 4; ++i )
    {
        const auto& ch = desc.channels[i];
        if( ch.bitWidth == 0 ) continue;
        if( ch.type != DdsRawChannelType::Unorm || ch.bitWidth != 8 || ( ch.bitOffset & 7 ) != 0 ) return false;
    }
    return true;
}

static bool RawSurfaceInfo( const FileBuffer& buf, uint32_t offset, uint32_t bytesPerPixel,
                            uint32_t& width, uint32_t& height, size_t& rowPitch )
{
    if( buf.size() < offset || buf.size() < 28 ) return false;
    const auto ptr = (const uint32_t*)buf.data();
    width = ptr[4];
    height = ptr[3];
    if( width == 0 || height == 0 ) return false;
    if( size_t( width ) > SIZE_MAX / bytesPerPixel ) return false;
    const size_t tightPitch = size_t( width ) * bytesPerPixel;
    rowPitch = tightPitch;
    if( ptr[2] & DDSD_PITCH )
    {
        if( ptr[5] != 0 ) rowPitch = size_t( ptr[5] );
        if( rowPitch < tightPitch ) return false;
    }
    if( size_t( width ) > SIZE_MAX / size_t( height ) / 4 ) return false;
    if( rowPitch > SIZE_MAX / height ) return false;
    return buf.size() - offset >= rowPitch * height;
}

DdsLoader::DdsLoader( std::shared_ptr<FileWrapper> file, ToneMap::Operator tonemap, TaskDispatch* td )
    : m_valid( false )
    , m_file( std::move( file ) )
    , m_tonemap( tonemap )
    , m_td( td )
    , m_format( BlockFormat::BC1 )
    , m_offset( 0 )
    , m_rawDesc{}
    , m_premultipliedAlpha( false )
{
    fseek( *m_file, 0, SEEK_SET );
    uint32_t magic;
    if( fread( &magic, 1, 4, *m_file ) != 4 || magic != 0x20534444 ) return;

    uint8_t header[124];
    if( fread( header, 1, sizeof( header ), *m_file ) != sizeof( header ) ) return;

    uint32_t pfFlags, fourCC, bitCount, rMask, gMask, bMask, aMask;
    memcpy( &pfFlags, header + 76, 4 );
    memcpy( &fourCC, header + 80, 4 );
    memcpy( &bitCount, header + 84, 4 );
    memcpy( &rMask, header + 88, 4 );
    memcpy( &gMask, header + 92, 4 );
    memcpy( &bMask, header + 96, 4 );
    memcpy( &aMask, header + 100, 4 );

    if( pfFlags & DDPF_FOURCC )
    {
        switch( fourCC )
        {
        case 0x31545844:    // BC1
            m_format = BlockFormat::BC1;
            m_offset = 128;
            break;
        case 0x32545844:    // DXT2 / premultiplied BC2
            m_format = BlockFormat::BC2;
            m_premultipliedAlpha = true;
            m_offset = 128;
            break;
        case 0x33545844:    // DXT3 / BC2
            m_format = BlockFormat::BC2;
            m_offset = 128;
            break;
        case 0x34545844:    // DXT4 / premultiplied BC3
            m_format = BlockFormat::BC3;
            m_premultipliedAlpha = true;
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
        {
            fseek( *m_file, 128, SEEK_SET );
            uint32_t dxHeader[5];
            if( fread( dxHeader, 1, sizeof( dxHeader ), *m_file ) != sizeof( dxHeader ) ) return;
            const uint32_t dxgiFormat = dxHeader[0];
            if( ( dxHeader[4] & 0x7 ) == 2 ) m_premultipliedAlpha = true;
            switch( dxgiFormat )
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
                if( !SetDxgiFormat( dxgiFormat ) ) return;
                break;
            }
            m_offset = 148;
            break;
        }
        default:
            return;
        }
    }
    else if( pfFlags & DDPF_LUMINANCE )
    {
        if( rMask == 0 ) return;
        if( !SetMaskedFormat( bitCount, rMask, rMask, rMask, ( pfFlags & DDPF_ALPHAPIXELS ) ? aMask : 0 ) ) return;
        m_offset = 128;
    }
    else if( pfFlags & DDPF_RGB )
    {
        if( rMask == 0 || gMask == 0 || bMask == 0 ) return;
        if( !SetMaskedFormat( bitCount, rMask, gMask, bMask, ( pfFlags & DDPF_ALPHAPIXELS ) ? aMask : 0 ) ) return;
        m_offset = 128;
    }
    else if( pfFlags & DDPF_ALPHA )
    {
        uint32_t alphaMask = aMask;
        if( alphaMask == 0 )
        {
            if( bitCount == 0 || bitCount > 32 ) return;
            alphaMask = bitCount == 32 ? 0xFFFFFFFFu : ( ( 1u << bitCount ) - 1 );
        }
        if( !SetMaskedFormat( bitCount, 0, 0, 0, alphaMask ) ) return;
        m_offset = 128;
    }
    else
    {
        return;
    }

    m_valid = true;
}

bool DdsLoader::SetMaskedFormat( uint32_t bitsPerPixel, uint32_t rMask, uint32_t gMask, uint32_t bMask, uint32_t aMask )
{
    if( bitsPerPixel != 8 && bitsPerPixel != 16 && bitsPerPixel != 24 && bitsPerPixel != 32 ) return false;
    const uint32_t masks[4] = { rMask, gMask, bMask, aMask };
    if( masks[0] == 0 && masks[1] == 0 && masks[2] == 0 && masks[3] == 0 ) return false;

    DdsRawFormatDesc desc {};
    desc.bytesPerPixel = uint8_t( bitsPerPixel / 8 );
    desc.hdr = false;
    desc.sharedExpBitOffset = 0;
    for( int i = 0; i < 4; ++i )
    {
        if( masks[i] == 0 )
        {
            desc.channels[i] = RawNone();
            continue;
        }
        uint32_t shift, width;
        if( !MaskBounds( masks[i], bitsPerPixel, shift, width ) ) return false;
        desc.channels[i] = RawU( uint16_t( shift ), uint16_t( width ) );
    }

    m_rawDesc = desc;
    return true;
}

bool DdsLoader::SetDxgiFormat( uint32_t dxgiFormat )
{
    for( const auto& entry : g_dxgiRawFormats )
    {
        if( entry.dxgiFormat == dxgiFormat )
        {
            m_rawDesc = entry.desc;
            return true;
        }
    }
    return false;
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
    if( !m_valid ) return false;
    if( m_rawDesc.bytesPerPixel != 0 ) return m_rawDesc.hdr;
    return Describe( m_format ).pixelFormat == PixelFormat::RGBA16F;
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

    if( m_rawDesc.bytesPerPixel != 0 )
    {
        uint32_t width, height;
        size_t rowPitch;
        if( !RawSurfaceInfo( buf, m_offset, m_rawDesc.bytesPerPixel, width, height, rowPitch ) ) return nullptr;
        if( width > UINT32_MAX / 4 ) return nullptr;

        auto bmp = std::make_unique<Bitmap>( width, height );
        uint8_t* dst = bmp->Data();
        const uint8_t* src = (const uint8_t*)buf.data() + m_offset;
        const uint32_t bpp = m_rawDesc.bytesPerPixel;
        const auto& ch = m_rawDesc.channels;

        if( IsByteAlignedSdr( m_rawDesc ) )
        {
            const bool rPresent = ch[0].bitWidth != 0;
            const bool gPresent = ch[1].bitWidth != 0;
            const bool bPresent = ch[2].bitWidth != 0;
            const bool aPresent = ch[3].bitWidth != 0;
            const uint32_t rOff = ch[0].bitOffset >> 3;
            const uint32_t gOff = ch[1].bitOffset >> 3;
            const uint32_t bOff = ch[2].bitOffset >> 3;
            const uint32_t aOff = ch[3].bitOffset >> 3;

            for( uint32_t y = 0; y < height; ++y )
            {
                const uint8_t* rowSrc = src + size_t( y ) * rowPitch;
                uint8_t* rowDst = dst + size_t( y ) * width * 4;
                for( uint32_t x = 0; x < width; ++x )
                {
                    const uint8_t* px = rowSrc + size_t( x ) * bpp;
                    const size_t off = size_t( x ) * 4;
                    rowDst[off + 0] = rPresent ? px[rOff] : 0;
                    rowDst[off + 1] = gPresent ? px[gOff] : 0;
                    rowDst[off + 2] = bPresent ? px[bOff] : 0;
                    rowDst[off + 3] = aPresent ? px[aOff] : 255;
                }
            }
        }
        else
        {
            for( uint32_t y = 0; y < height; ++y )
            {
                const uint8_t* rowSrc = src + size_t( y ) * rowPitch;
                uint8_t* rowDst = dst + size_t( y ) * width * 4;
                for( uint32_t x = 0; x < width; ++x )
                {
                    const uint8_t* px = rowSrc + size_t( x ) * bpp;
                    const size_t off = size_t( x ) * 4;
                    rowDst[off + 0] = DecodeSdrChannel( px, ch[0], 0 );
                    rowDst[off + 1] = DecodeSdrChannel( px, ch[1], 0 );
                    rowDst[off + 2] = DecodeSdrChannel( px, ch[2], 0 );
                    rowDst[off + 3] = DecodeSdrChannel( px, ch[3], 255 );
                }
            }
        }
        if( m_premultipliedAlpha ) UnpremultiplyAlpha( bmp->Data(), width, height );
        return bmp;
    }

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
    if( m_premultipliedAlpha ) UnpremultiplyAlpha( bmp->Data(), width, height );
    return bmp;
}

std::unique_ptr<BitmapHdr> DdsLoader::LoadHdr( Colorspace colorspace )
{
    CheckPanic( m_valid, "Invalid DDS file" );
    if( !IsHdr() ) return nullptr;

    FileBuffer buf( m_file );
    if( buf.size() < m_offset ) return nullptr;

    if( m_rawDesc.bytesPerPixel != 0 )
    {
        if( !m_rawDesc.hdr ) return nullptr;

        uint32_t width, height;
        size_t rowPitch;
        if( !RawSurfaceInfo( buf, m_offset, m_rawDesc.bytesPerPixel, width, height, rowPitch ) ) return nullptr;
        if( width > UINT32_MAX / 8 ) return nullptr;
        if( size_t( width ) > SIZE_MAX / size_t( height ) / 8 ) return nullptr;

        auto hdr = std::make_unique<BitmapHdr>( width, height, colorspace );
        half_float::half* dst = hdr->Data();
        const uint8_t* src = (const uint8_t*)buf.data() + m_offset;
        const uint32_t bpp = m_rawDesc.bytesPerPixel;
        const auto& ch = m_rawDesc.channels;

        for( uint32_t y = 0; y < height; ++y )
        {
            const uint8_t* rowSrc = src + size_t( y ) * rowPitch;
            half_float::half* rowDst = dst + size_t( y ) * width * 4;
            for( uint32_t x = 0; x < width; ++x )
            {
                const uint8_t* px = rowSrc + size_t( x ) * bpp;
                half_float::half* out = rowDst + size_t( x ) * 4;
                StoreHalfBits( out + 0, DecodeHdrChannel( px, ch[0], m_rawDesc, 0x0000 ) );
                StoreHalfBits( out + 1, DecodeHdrChannel( px, ch[1], m_rawDesc, 0x0000 ) );
                StoreHalfBits( out + 2, DecodeHdrChannel( px, ch[2], m_rawDesc, 0x0000 ) );
                StoreHalfBits( out + 3, DecodeHdrChannel( px, ch[3], m_rawDesc, 0x3C00 ) );
            }
        }
        return hdr;
    }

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
