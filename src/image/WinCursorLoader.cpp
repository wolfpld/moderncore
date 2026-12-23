#include <algorithm>
#include <bit>
#include <limits>
#include <memory>
#include <string.h>
#include <vector>

#include "PngLoader.hpp"
#include "WinCursorLoader.hpp"
#include "util/Bitmap.hpp"
#include "util/BitmapAnim.hpp"
#include "util/DataBuffer.hpp"
#include "util/FileWrapper.hpp"
#include "util/Panic.hpp"

namespace
{

inline uint16_t ReadU16( const uint8_t* ptr )
{
    uint16_t v;
    memcpy( &v, ptr, 2 );
    return v;
}

inline uint32_t ReadU32( const uint8_t* ptr )
{
    uint32_t v;
    memcpy( &v, ptr, 4 );
    return v;
}

inline int32_t ReadI32( const uint8_t* ptr )
{
    int32_t v;
    memcpy( &v, ptr, 4 );
    return v;
}

inline uint32_t ReadBE32( const uint8_t* ptr )
{
    return ( static_cast<uint32_t>( ptr[0] ) << 24 ) | ( static_cast<uint32_t>( ptr[1] ) << 16 ) | ( static_cast<uint32_t>( ptr[2] ) << 8 ) | ptr[3];
}

uint8_t ExtractChannel( uint32_t value, uint32_t mask )
{
    if( mask == 0 ) return 0;

    const auto shift = std::countr_zero( mask );
    const auto bits = std::popcount( mask );
    const auto v = ( value & mask ) >> shift;

    if( bits >= 8 ) return uint8_t( v >> ( bits - 8 ) );

    const auto max = ( 1u << bits ) - 1;
    return uint8_t( ( v * 255 + max / 2 ) / max );
}

struct IconEntry
{
    uint32_t width;
    uint32_t height;
    uint32_t bpp;
    uint32_t dataSize;
    uint32_t dataOffset;
    bool png;
};

bool ProbeEntry( const uint8_t* data, size_t size, const uint8_t* entry, IconEntry& out )
{
    out.dataOffset = ReadU32( entry + 12 );
    out.dataSize = ReadU32( entry + 8 );
    if( out.dataOffset > size || out.dataSize > size - out.dataOffset ) return false;

    const auto payload = data + out.dataOffset;

    if( out.dataSize >= 24 && memcmp( payload, "\x89PNG\r\n\x1a\n", 8 ) == 0 )
    {
        out.width = ReadBE32( payload + 16 );
        out.height = ReadBE32( payload + 20 );
        out.bpp = 32;
        out.png = true;
        return out.width > 0 && out.height > 0;
    }

    if( out.dataSize < 40 ) return false;

    const auto hdrSize = ReadU32( payload );
    if( hdrSize < 40 || hdrSize > out.dataSize ) return false;

    const auto width = ReadI32( payload + 4 );
    const auto rawHeight = int64_t( ReadI32( payload + 8 ) );
    const auto absHeight = rawHeight < 0 ? -rawHeight : rawHeight;
    const auto bpp = ReadU16( payload + 14 );
    const auto compression = ReadU32( payload + 16 );

    if( width <= 0 || absHeight < 2 ) return false;
    if( bpp != 1 && bpp != 4 && bpp != 8 && bpp != 16 && bpp != 24 && bpp != 32 ) return false;
    if( compression != 0 && compression != 3 && compression != 6 ) return false;
    if( compression != 0 && ( bpp == 1 || bpp == 4 || bpp == 8 || bpp == 24 ) ) return false;

    out.width = uint32_t( width );
    out.height = uint32_t( absHeight / 2 );
    out.bpp = bpp;
    out.png = false;
    return out.height > 0;
}

std::unique_ptr<Bitmap> DecodeEntry( const uint8_t* data, size_t size, const IconEntry& entry )
{
    if( entry.dataOffset > size || entry.dataSize > size - entry.dataOffset ) return nullptr;

    const auto payload = data + entry.dataOffset;

    if( entry.png )
    {
        auto buf = std::make_shared<DataBuffer>( (const char*)payload, entry.dataSize );
        PngLoader png( buf );
        if( !png.IsValid() ) return nullptr;
        return png.Load();
    }

    if( entry.dataSize < 40 ) return nullptr;

    const auto hdrSize = ReadU32( payload );
    if( hdrSize < 40 || hdrSize > entry.dataSize ) return nullptr;

    const auto width = uint32_t( ReadI32( payload + 4 ) );
    const auto rawHeight = ReadI32( payload + 8 );
    const auto height = uint32_t( ( rawHeight < 0 ? -int64_t( rawHeight ) : int64_t( rawHeight ) ) / 2 );
    const auto bitCount = ReadU16( payload + 14 );
    const auto compression = ReadU32( payload + 16 );
    const auto clrUsed = ReadU32( payload + 32 );

    if( width == 0 || height == 0 ) return nullptr;

    uint32_t rMask = 0, gMask = 0, bMask = 0, aMask = 0;
    const bool bitfields = compression == 3 || compression == 6;
    size_t offset = hdrSize;

    if( bitfields )
    {
        if( hdrSize == 40 )
        {
            const size_t maskBytes = compression == 6 ? 16 : 12;
            if( maskBytes > entry.dataSize - offset ) return nullptr;
            rMask = ReadU32( payload + offset );
            gMask = ReadU32( payload + offset + 4 );
            bMask = ReadU32( payload + offset + 8 );
            if( compression == 6 ) aMask = ReadU32( payload + offset + 12 );
            offset += maskBytes;
        }
        else
        {
            if( hdrSize < 52 ) return nullptr;
            rMask = ReadU32( payload + 40 );
            gMask = ReadU32( payload + 44 );
            bMask = ReadU32( payload + 48 );
            if( compression == 6 && hdrSize >= 56 ) aMask = ReadU32( payload + 52 );
        }
    }
    else if( bitCount == 16 )
    {
        rMask = 0x7C00;
        gMask = 0x03E0;
        bMask = 0x001F;
    }

    uint32_t paletteCount = 0;
    if( bitCount <= 8 )
    {
        const auto maxColors = 1u << bitCount;
        paletteCount = clrUsed ? clrUsed : maxColors;
        if( paletteCount > maxColors ) return nullptr;
    }

    if( paletteCount > ( entry.dataSize - offset ) / 4 ) return nullptr;
    const auto paletteOffset = offset;
    offset += paletteCount * 4;

    const auto xorStride = ( size_t( width ) * bitCount + 31 ) / 32 * 4;
    const auto maskStride = ( size_t( width ) + 31 ) / 32 * 4;
    if( height > SIZE_MAX / xorStride || height > SIZE_MAX / maskStride ) return nullptr;

    const auto xorSize = xorStride * height;
    const auto maskSize = maskStride * height;
    if( xorSize > entry.dataSize - offset ) return nullptr;
    if( maskSize > entry.dataSize - offset - xorSize ) return nullptr;

    const auto xorData = payload + offset;
    const auto maskData = xorData + xorSize;
    const auto palette = payload + paletteOffset;

    bool useAlpha = false;
    if( bitfields )
    {
        useAlpha = aMask != 0;
    }
    else if( bitCount == 32 )
    {
        for( size_t i = 3; i < xorSize; i += 4 )
        {
            if( xorData[i] != 0 )
            {
                useAlpha = true;
                break;
            }
        }
    }

    auto paletteColor = [&]( uint32_t idx, uint8_t& r, uint8_t& g, uint8_t& b ) {
        if( idx < paletteCount )
        {
            const auto p = palette + idx * 4;
            r = p[2];
            g = p[1];
            b = p[0];
        }
        else
        {
            r = g = b = 0;
        }
    };

    auto bmp = std::make_unique<Bitmap>( width, height );
    const bool bottomUp = rawHeight > 0;

    for( uint32_t sy = 0; sy < height; sy++ )
    {
        const auto dy = bottomUp ? height - 1 - sy : sy;
        const auto row = xorData + size_t( sy ) * xorStride;
        const auto maskRow = maskData + size_t( sy ) * maskStride;
        auto dst = bmp->Data() + size_t( dy ) * width * 4;

        for( uint32_t x = 0; x < width; x++ )
        {
            const bool transparent = ( maskRow[x >> 3] & ( 0x80 >> ( x & 7 ) ) ) != 0;

            uint8_t r = 0, g = 0, b = 0, a = 0xFF;

            if( bitCount == 1 )
            {
                const uint32_t idx = ( row[x >> 3] >> ( 7 - ( x & 7 ) ) ) & 1;
                paletteColor( idx, r, g, b );
            }
            else if( bitCount == 4 )
            {
                const uint8_t byte = row[x >> 1];
                const uint32_t idx = ( x & 1 ) ? ( byte & 0xF ) : ( byte >> 4 );
                paletteColor( idx, r, g, b );
            }
            else if( bitCount == 8 )
            {
                paletteColor( row[x], r, g, b );
            }
            else if( bitCount == 16 )
            {
                const uint32_t v = ReadU16( row + x * 2 );
                r = ExtractChannel( v, rMask );
                g = ExtractChannel( v, gMask );
                b = ExtractChannel( v, bMask );
                if( useAlpha ) a = ExtractChannel( v, aMask );
            }
            else if( bitCount == 24 )
            {
                const auto p = row + x * 3;
                r = p[2];
                g = p[1];
                b = p[0];
            }
            else if( bitCount == 32 )
            {
                if( bitfields )
                {
                    const uint32_t v = ReadU32( row + x * 4 );
                    r = ExtractChannel( v, rMask );
                    g = ExtractChannel( v, gMask );
                    b = ExtractChannel( v, bMask );
                    if( useAlpha ) a = ExtractChannel( v, aMask );
                }
                else
                {
                    const auto p = row + x * 4;
                    r = p[2];
                    g = p[1];
                    b = p[0];
                    if( useAlpha ) a = p[3];
                }
            }

            if( transparent )
            {
                memset( dst, 0, 4 );
            }
            else
            {
                dst[0] = r;
                dst[1] = g;
                dst[2] = b;
                dst[3] = useAlpha ? a : 0xFF;
            }

            dst += 4;
        }
    }

    return bmp;
}

std::unique_ptr<Bitmap> DecodeCursor( const uint8_t* data, size_t size )
{
    if( size < 6 ) return nullptr;

    const auto reserved = ReadU16( data );
    const auto type = ReadU16( data + 2 );
    const auto count = ReadU16( data + 4 );
    if( reserved != 0 || type != 2 || count == 0 ) return nullptr;
    if( size_t( count ) * 16 > size - 6 ) return nullptr;

    std::vector<IconEntry> entries;
    entries.reserve( count );
    for( uint32_t i = 0; i < count; i++ )
    {
        IconEntry entry;
        if( ProbeEntry( data, size, data + 6 + i * 16, entry ) ) entries.emplace_back( entry );
    }
    if( entries.empty() ) return nullptr;

    std::sort( entries.begin(), entries.end(), []( const IconEntry& a, const IconEntry& b ) {
        const auto areaA = uint64_t( a.width ) * a.height;
        const auto areaB = uint64_t( b.width ) * b.height;
        if( areaA != areaB ) return areaA > areaB;
        if( a.bpp != b.bpp ) return a.bpp > b.bpp;
        return a.png > b.png;
    } );

    for( auto& entry : entries )
    {
        auto bmp = DecodeEntry( data, size, entry );
        if( bmp ) return bmp;
    }

    return nullptr;
}

struct AniInfo
{
    uint32_t numFrames = 0;
    uint32_t numSteps = 0;
    uint32_t displayRate = 0;
    std::vector<uint32_t> rate;
    std::vector<uint32_t> seq;
    std::vector<const uint8_t*> frames;
    std::vector<size_t> frameSizes;
    bool gotHeader = false;
};

constexpr uint32_t MaxAniSteps = 1u << 16;

bool ParseAni( const uint8_t* data, size_t size, AniInfo& info )
{
    if( size < 12 ) return false;
    if( memcmp( data, "RIFF", 4 ) != 0 ) return false;
    if( memcmp( data + 8, "ACON", 4 ) != 0 ) return false;

    size_t pos = 12;
    while( pos + 8 <= size )
    {
        const auto chunk = data + pos;
        const auto chunkSize = ReadU32( chunk + 4 );
        if( chunkSize > size - pos - 8 ) return false;

        const auto payload = chunk + 8;

        if( memcmp( chunk, "anih", 4 ) == 0 )
        {
            if( chunkSize < 36 ) return false;
            info.numFrames = ReadU32( payload + 4 );
            info.numSteps = ReadU32( payload + 8 );
            info.displayRate = ReadU32( payload + 28 );
            const auto flags = ReadU32( payload + 32 );
            if( ( flags & 1 ) == 0 ) return false;
            info.gotHeader = true;
        }
        else if( memcmp( chunk, "rate", 4 ) == 0 )
        {
            if( chunkSize % 4 != 0 ) return false;
            const auto count = chunkSize / 4;
            info.rate.resize( count );
            for( uint32_t i = 0; i < count; i++ ) info.rate[i] = ReadU32( payload + i * 4 );
        }
        else if( memcmp( chunk, "seq ", 4 ) == 0 )
        {
            if( chunkSize % 4 != 0 ) return false;
            const auto count = chunkSize / 4;
            info.seq.resize( count );
            for( uint32_t i = 0; i < count; i++ ) info.seq[i] = ReadU32( payload + i * 4 );
        }
        else if( memcmp( chunk, "LIST", 4 ) == 0 && chunkSize >= 4 && memcmp( payload, "fram", 4 ) == 0 )
        {
            const auto end = pos + 8 + chunkSize;
            size_t sub = pos + 12;
            while( sub + 8 <= end )
            {
                const auto subChunk = data + sub;
                const auto subSize = ReadU32( subChunk + 4 );
                if( subSize > end - sub - 8 ) return false;

                if( memcmp( subChunk, "icon", 4 ) == 0 )
                {
                    info.frames.push_back( subChunk + 8 );
                    info.frameSizes.push_back( subSize );
                }

                const auto next = sub + 8 + subSize + ( subSize & 1 );
                if( next > end )
                {
                    if( sub + 8 + subSize == end ) break;
                    return false;
                }
                sub = next;
            }
        }

        const auto next = pos + 8 + chunkSize + ( chunkSize & 1 );
        if( next > size )
        {
            if( pos + 8 + chunkSize == size ) break;
            return false;
        }
        pos = next;
    }

    if( !info.gotHeader || info.numFrames == 0 ) return false;
    if( info.frames.size() < info.numFrames ) return false;
    if( info.numSteps == 0 ) info.numSteps = info.numFrames;
    if( info.seq.empty() && info.rate.empty() && info.numSteps > info.numFrames ) info.numSteps = info.numFrames;
    if( info.numSteps > MaxAniSteps ) return false;
    if( !info.rate.empty() && info.rate.size() != info.numSteps ) return false;
    if( !info.seq.empty() && info.seq.size() != info.numSteps ) return false;
    if( !std::ranges::all_of( info.seq, [&]( uint32_t frame ) { return frame < info.frames.size(); } ) ) return false;

    return true;
}

std::vector<uint8_t> ReadFile( const std::shared_ptr<FileWrapper>& file )
{
    if( !file || !*file ) return {};

    if( fseek( *file, 0, SEEK_END ) != 0 ) return {};
    const auto size = ftell( *file );
    if( size <= 0 ) return {};
    if( fseek( *file, 0, SEEK_SET ) != 0 ) return {};

    std::vector<uint8_t> data( size );
    if( fread( data.data(), 1, data.size(), *file ) != data.size() ) return {};

    return data;
}

}

WinCursorLoader::WinCursorLoader( std::shared_ptr<FileWrapper> file )
    : m_file( std::move( file ) )
    , m_valid( false )
    , m_ani( false )
{
    if( !m_file || !*m_file ) return;

    fseek( *m_file, 0, SEEK_SET );
    uint8_t header[12];
    const auto size = fread( header, 1, sizeof( header ), *m_file );

    if( size >= 6 && header[0] == 0 && header[1] == 0 && header[2] == 2 && header[3] == 0 && ReadU16( header + 4 ) > 0 )
    {
        m_valid = true;
    }
    else if( size >= 12 && memcmp( header, "RIFF", 4 ) == 0 && memcmp( header + 8, "ACON", 4 ) == 0 )
    {
        m_valid = true;
        m_ani = true;
    }
}

bool WinCursorLoader::IsValidSignature( const uint8_t* buf, size_t size )
{
    if( size >= 6 && buf[0] == 0 && buf[1] == 0 && buf[2] == 2 && buf[3] == 0 && ReadU16( buf + 4 ) > 0 ) return true;
    if( size >= 12 && memcmp( buf, "RIFF", 4 ) == 0 && memcmp( buf + 8, "ACON", 4 ) == 0 ) return true;
    return false;
}

bool WinCursorLoader::IsValid() const
{
    return m_valid;
}

bool WinCursorLoader::IsAnimated()
{
    if( !m_valid || !m_ani ) return false;

    const auto data = ReadFile( m_file );
    if( data.empty() ) return false;

    AniInfo info;
    if( !ParseAni( data.data(), data.size(), info ) ) return false;

    return info.numSteps > 1;
}

std::unique_ptr<Bitmap> WinCursorLoader::Load()
{
    CheckPanic( m_valid, "Invalid Windows cursor file" );

    const auto data = ReadFile( m_file );
    if( data.empty() ) return nullptr;

    if( !m_ani ) return DecodeCursor( data.data(), data.size() );

    AniInfo info;
    if( !ParseAni( data.data(), data.size(), info ) ) return nullptr;

    const auto frameIndex = info.seq.empty() ? 0 : info.seq[0];
    if( frameIndex >= info.frames.size() ) return nullptr;

    return DecodeCursor( info.frames[frameIndex], info.frameSizes[frameIndex] );
}

std::unique_ptr<BitmapAnim> WinCursorLoader::LoadAnim()
{
    CheckPanic( m_valid, "Invalid Windows cursor file" );
    if( !m_ani ) return nullptr;

    const auto data = ReadFile( m_file );
    if( data.empty() ) return nullptr;

    AniInfo info;
    if( !ParseAni( data.data(), data.size(), info ) ) return nullptr;

    auto anim = std::make_unique<BitmapAnim>( info.numSteps );
    std::vector<std::shared_ptr<Bitmap>> cache( info.frames.size() );
    for( uint32_t i = 0; i < info.numSteps; i++ )
    {
        const auto frameIndex = info.seq.empty() ? ( i % info.numFrames ) : info.seq[i];
        if( frameIndex >= info.frames.size() ) return nullptr;

        auto& cached = cache[frameIndex];
        if( !cached )
        {
            auto bmp = DecodeCursor( info.frames[frameIndex], info.frameSizes[frameIndex] );
            if( !bmp ) return nullptr;
            cached = std::shared_ptr<Bitmap>( std::move( bmp ) );
        }

        const auto jiffies = info.rate.empty() ? info.displayRate : info.rate[i];
        const uint64_t delayUs = uint64_t( jiffies ) * 1000000 / 60;
        const auto delay = delayUs > std::numeric_limits<uint32_t>::max() ? std::numeric_limits<uint32_t>::max() : uint32_t( delayUs );
        anim->AddFrame( cached, delay );
    }

    return anim;
}
