#include <algorithm>
#include <limits>
#include <memory>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <vector>

#include "XCursorLoader.hpp"
#include "util/Bitmap.hpp"
#include "util/BitmapAnim.hpp"
#include "util/FileWrapper.hpp"

namespace
{

inline uint32_t ReadU32( const uint8_t* ptr )
{
    return uint32_t( ptr[0] ) | ( uint32_t( ptr[1] ) << 8 ) | ( uint32_t( ptr[2] ) << 16 ) | ( uint32_t( ptr[3] ) << 24 );
}

constexpr uint32_t XcursorFileHeaderSize = 16;
constexpr uint32_t XcursorFileVersion = 0x00010000;
constexpr uint32_t XcursorFileTocSize = 12;
constexpr uint32_t XcursorChunkHeaderSize = 16;
constexpr uint32_t XcursorImageHeaderSize = 36;
constexpr uint32_t XcursorTypeImage = 0xfffd0002;

struct ImageInfo
{
    uint32_t subtype;
    uint32_t width;
    uint32_t height;
    uint32_t delay;     // milliseconds
    size_t pixelsOffset;
};

bool ReadFile( const std::shared_ptr<FileWrapper>& file, std::vector<uint8_t>& data )
{
    if( !file || !*file ) return false;

    if( fseek( *file, 0, SEEK_END ) != 0 ) return false;
    const auto size = ftell( *file );
    if( size <= 0 ) return false;
    if( fseek( *file, 0, SEEK_SET ) != 0 ) return false;

    data.resize( size_t( size ) );
    return fread( data.data(), 1, data.size(), *file ) == data.size();
}

bool ParseXCursor( const std::vector<uint8_t>& data, std::vector<ImageInfo>& images )
{
    if( data.size() < XcursorFileHeaderSize ) return false;
    if( memcmp( data.data(), "Xcur", 4 ) != 0 ) return false;

    const uint32_t headerSize = ReadU32( data.data() + 4 );
    const uint32_t version = ReadU32( data.data() + 8 );
    const uint32_t ntoc = ReadU32( data.data() + 12 );
    if( headerSize < XcursorFileHeaderSize || headerSize > data.size() ) return false;
    if( version != XcursorFileVersion ) return false;
    if( ntoc > ( data.size() - headerSize ) / XcursorFileTocSize ) return false;

    for( uint32_t i = 0; i < ntoc; i++ )
    {
        const auto* toc = data.data() + headerSize + size_t( i ) * XcursorFileTocSize;
        if( ReadU32( toc ) != XcursorTypeImage ) continue;

        const uint32_t pos = ReadU32( toc + 8 );
        if( pos > data.size() || data.size() - pos < XcursorImageHeaderSize ) return false;

        const auto* chunk = data.data() + pos;
        const uint32_t chunkHeaderSize = ReadU32( chunk );
        const uint32_t chunkType = ReadU32( chunk + 4 );
        const uint32_t chunkSubtype = ReadU32( chunk + 8 );
        if( chunkType != XcursorTypeImage ) return false;
        if( chunkHeaderSize < XcursorImageHeaderSize || chunkHeaderSize > data.size() - pos ) return false;

        const auto* img = chunk + XcursorChunkHeaderSize;
        const uint32_t width = ReadU32( img );
        const uint32_t height = ReadU32( img + 4 );
        const uint32_t delay = ReadU32( img + 16 );
        if( width == 0 || height == 0 ) return false;

        const uint64_t pixels = uint64_t( width ) * height;
        if( pixels > std::numeric_limits<size_t>::max() / 4 ) return false;
        if( pixels * 4 > data.size() - pos - chunkHeaderSize ) return false;

        images.push_back( { chunkSubtype, width, height, delay, size_t( pos ) + chunkHeaderSize } );
    }

    return true;
}

bool ReadXCursor( const std::shared_ptr<FileWrapper>& file, std::vector<uint8_t>& data, std::vector<ImageInfo>& images )
{
    if( !ReadFile( file, data ) ) return false;
    images.clear();
    return ParseXCursor( data, images );
}

size_t SelectBestImage( const std::vector<ImageInfo>& images )
{
    size_t best = images.size();
    uint64_t bestScore = 0;
    for( size_t i = 0; i < images.size(); i++ )
    {
        const uint64_t score = uint64_t( images[i].width ) * images[i].height;
        if( score > bestScore )
        {
            bestScore = score;
            best = i;
        }
    }
    return best;
}

size_t CountFrames( const std::vector<ImageInfo>& images, uint32_t subtype )
{
    return std::count_if( images.begin(), images.end(), [subtype]( const ImageInfo& image ) { return image.subtype == subtype; } );
}

std::unique_ptr<Bitmap> DecodeImage( const std::vector<uint8_t>& data, const ImageInfo& info )
{
    const auto pixels = uint64_t( info.width ) * info.height;
    if( pixels > std::numeric_limits<size_t>::max() / 4 ) return nullptr;
    const size_t size = size_t( pixels ) * 4;
    if( info.pixelsOffset > data.size() || size > data.size() - info.pixelsOffset ) return nullptr;

    auto bitmap = std::make_unique<Bitmap>( info.width, info.height );
    memcpy( bitmap->Data(), data.data() + info.pixelsOffset, size );
    bitmap->BgrToRgb();
    return bitmap;
}

uint32_t DelayUs( uint32_t delayMs )
{
    const uint64_t delayUs = uint64_t( delayMs ) * 1000;
    return delayUs > std::numeric_limits<uint32_t>::max() ? std::numeric_limits<uint32_t>::max() : uint32_t( delayUs );
}

}

XCursorLoader::XCursorLoader( std::shared_ptr<FileWrapper> file )
    : m_valid( false )
    , m_file( std::move( file ) )
{
    if( !m_file || !*m_file ) return;

    fseek( *m_file, 0, SEEK_SET );
    uint8_t hdr[XcursorFileHeaderSize];
    if( fread( hdr, 1, sizeof( hdr ), *m_file ) != sizeof( hdr ) ) return;
    if( memcmp( hdr, "Xcur", 4 ) != 0 ) return;
    if( ReadU32( hdr + 4 ) < XcursorFileHeaderSize ) return;
    if( ReadU32( hdr + 8 ) != XcursorFileVersion ) return;

    m_valid = true;
}

bool XCursorLoader::IsValidSignature( const uint8_t* buf, size_t size )
{
    if( size < 4 ) return false;
    return memcmp( buf, "Xcur", 4 ) == 0;
}

bool XCursorLoader::IsValid() const
{
    return m_valid;
}

bool XCursorLoader::IsAnimated()
{
    std::vector<uint8_t> data;
    std::vector<ImageInfo> images;
    if( !ReadXCursor( m_file, data, images ) ) return false;

    const auto best = SelectBestImage( images );
    if( best >= images.size() ) return false;

    return CountFrames( images, images[best].subtype ) > 1;
}

std::unique_ptr<Bitmap> XCursorLoader::Load()
{
    std::vector<uint8_t> data;
    std::vector<ImageInfo> images;
    if( !ReadXCursor( m_file, data, images ) ) return nullptr;

    const auto best = SelectBestImage( images );
    if( best >= images.size() ) return nullptr;

    return DecodeImage( data, images[best] );
}

std::unique_ptr<BitmapAnim> XCursorLoader::LoadAnim()
{
    std::vector<uint8_t> data;
    std::vector<ImageInfo> images;
    if( !ReadXCursor( m_file, data, images ) ) return nullptr;

    const auto best = SelectBestImage( images );
    if( best >= images.size() ) return nullptr;

    const auto subtype = images[best].subtype;
    const auto frameCount = CountFrames( images, subtype );
    if( frameCount <= 1 ) return nullptr;

    auto anim = std::make_unique<BitmapAnim>( uint32_t( frameCount ) );
    for( const auto& image : images )
    {
        if( image.subtype != subtype ) continue;

        auto bitmap = DecodeImage( data, image );
        if( !bitmap ) return nullptr;

        anim->AddFrame( std::shared_ptr<Bitmap>( std::move( bitmap ) ), DelayUs( image.delay ) );
    }

    return anim;
}
