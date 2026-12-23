#include <array>
#include <gif_lib.h>
#include <limits>
#include <string.h>
#include <vector>

#include "GifLoader.hpp"
#include "util/Bitmap.hpp"
#include "util/BitmapAnim.hpp"
#include "util/FileWrapper.hpp"

namespace
{

int ReadGif( GifFileType* gif, GifByteType* data, int length )
{
    auto file = (FILE*)gif->UserData;
    return (int)fread( data, 1, length, file );
}

void GetGraphicsControl( GifFileType* gif, int index, GraphicsControlBlock& gcb )
{
    gcb.DisposalMode = DISPOSAL_UNSPECIFIED;
    gcb.UserInputFlag = false;
    gcb.DelayTime = 0;
    gcb.TransparentColor = NO_TRANSPARENT_COLOR;

    if( DGifSavedExtensionToGCB( gif, index, &gcb ) == GIF_ERROR )
    {
        gcb.DisposalMode = DISPOSAL_UNSPECIFIED;
        gcb.UserInputFlag = false;
        gcb.DelayTime = 0;
        gcb.TransparentColor = NO_TRANSPARENT_COLOR;
    }
}

bool HasTransparency( GifFileType* gif )
{
    for( int i = 0; i < gif->ImageCount; i++ )
    {
        GraphicsControlBlock gcb;
        GetGraphicsControl( gif, i, gcb );
        if( gcb.TransparentColor != NO_TRANSPARENT_COLOR && gcb.TransparentColor >= 0 ) return true;
    }
    return false;
}

bool GetBackgroundColor( const GifFileType* gif, std::array<uint8_t, 4>& bg )
{
    if( !gif->SColorMap || !gif->SColorMap->Colors ) return false;
    if( gif->SBackGroundColor < 0 || gif->SBackGroundColor >= gif->SColorMap->ColorCount ) return false;
    const auto& color = gif->SColorMap->Colors[gif->SBackGroundColor];
    bg = { color.Red, color.Green, color.Blue, 255 };
    return true;
}

const uint8_t* CanvasBackground( GifFileType* gif, std::array<uint8_t, 4>& bg )
{
    return !HasTransparency( gif ) && GetBackgroundColor( gif, bg ) ? bg.data() : nullptr;
}

bool ValidateFrameRect( const GifFileType* gif, const GifImageDesc& desc )
{
    if( desc.Left < 0 || desc.Top < 0 || desc.Width <= 0 || desc.Height <= 0 ) return false;
    if( uint64_t( desc.Left ) + desc.Width > uint64_t( gif->SWidth ) ||
        uint64_t( desc.Top ) + desc.Height > uint64_t( gif->SHeight ) ) return false;
    return true;
}

bool DrawFrame( GifFileType* gif, int index, std::vector<uint8_t>& canvas, const GraphicsControlBlock& gcb )
{
    const auto& image = gif->SavedImages[index];
    const auto& desc = image.ImageDesc;
    if( !ValidateFrameRect( gif, desc ) ) return false;
    if( !image.RasterBits ) return false;

    const auto* cmap = desc.ColorMap ? desc.ColorMap : gif->SColorMap;
    if( !cmap || !cmap->Colors || cmap->ColorCount <= 0 ) return false;

    const bool transparent = gcb.TransparentColor != NO_TRANSPARENT_COLOR && gcb.TransparentColor >= 0;

    for( int y = 0; y < desc.Height; y++ )
    {
        const GifByteType* row = image.RasterBits + size_t( y ) * desc.Width;
        uint8_t* dst = canvas.data() + ( size_t( desc.Top + y ) * gif->SWidth + desc.Left ) * 4;

        for( int x = 0; x < desc.Width; x++ )
        {
            const int colorIndex = row[x];
            if( transparent && colorIndex == gcb.TransparentColor )
            {
                dst += 4;
                continue;
            }
            if( colorIndex < 0 || colorIndex >= cmap->ColorCount ) return false;

            const auto& color = cmap->Colors[colorIndex];
            dst[0] = color.Red;
            dst[1] = color.Green;
            dst[2] = color.Blue;
            dst[3] = 255;
            dst += 4;
        }
    }
    return true;
}

void CopyRect( const std::vector<uint8_t>& src, std::vector<uint8_t>& dst, const GifFileType* gif, const GifImageDesc& desc )
{
    const size_t rectBytes = size_t( desc.Width ) * 4;
    for( int y = 0; y < desc.Height; y++ )
    {
        const size_t offset = ( size_t( desc.Top + y ) * gif->SWidth + desc.Left ) * 4;
        memcpy( dst.data() + size_t( y ) * rectBytes, src.data() + offset, rectBytes );
    }
}

void ClearRect( std::vector<uint8_t>& canvas, const GifFileType* gif, const GifImageDesc& desc, const uint8_t* bg )
{
    const size_t rectBytes = size_t( desc.Width ) * 4;
    for( int y = 0; y < desc.Height; y++ )
    {
        const size_t offset = ( size_t( desc.Top + y ) * gif->SWidth + desc.Left ) * 4;
        uint8_t* dst = canvas.data() + offset;
        if( !bg )
        {
            memset( dst, 0, rectBytes );
        }
        else
        {
            for( int x = 0; x < desc.Width; x++ ) memcpy( dst + size_t( x ) * 4, bg, 4 );
        }
    }
}

bool AllocateCanvas( const GifFileType* gif, std::vector<uint8_t>& canvas, const uint8_t* bg )
{
    if( gif->SWidth <= 0 || gif->SHeight <= 0 ) return false;
    const uint64_t pixels = uint64_t( gif->SWidth ) * gif->SHeight;
    if( pixels > std::numeric_limits<size_t>::max() / 4 ) return false;
    canvas.assign( size_t( pixels ) * 4, 0 );
    if( bg )
    {
        for( size_t i = 0; i < pixels; i++ ) memcpy( canvas.data() + i * 4, bg, 4 );
    }
    return true;
}

} // namespace

GifLoader::GifLoader( std::shared_ptr<FileWrapper> file )
    : m_valid( false )
    , m_file( std::move( file ) )
{
    if( !m_file || !*m_file ) return;

    fseek( *m_file, 0, SEEK_SET );
    uint8_t header[6];
    m_valid = fread( header, 1, sizeof( header ), *m_file ) == sizeof( header ) && IsValidSignature( header, sizeof( header ) );
    fseek( *m_file, 0, SEEK_SET );
}

GifLoader::~GifLoader()
{
    if( m_gif )
    {
        int error = 0;
        DGifCloseFile( m_gif, &error );
        m_gif = nullptr;
    }
}

bool GifLoader::IsValidSignature( const uint8_t* buf, size_t size )
{
    if( size < 6 ) return false;
    return memcmp( buf, "GIF87a", 6 ) == 0 || memcmp( buf, "GIF89a", 6 ) == 0;
}

bool GifLoader::IsValid() const
{
    return m_valid;
}

bool GifLoader::EnsureLoaded()
{
    if( m_loaded ) return m_gif != nullptr;
    m_loaded = true;
    if( !m_valid ) return false;

    fseek( *m_file, 0, SEEK_SET );
    int error = 0;
    m_gif = DGifOpen( *m_file, ReadGif, &error );
    if( !m_gif ) return false;

    if( DGifSlurp( m_gif ) == GIF_ERROR || m_gif->ImageCount <= 0 || !m_gif->SavedImages )
    {
        int closeError = 0;
        DGifCloseFile( m_gif, &closeError );
        m_gif = nullptr;
        return false;
    }

    return true;
}

bool GifLoader::IsAnimated()
{
    if( !EnsureLoaded() ) return false;
    return m_gif->ImageCount > 1;
}

std::unique_ptr<Bitmap> GifLoader::Load()
{
    if( !EnsureLoaded() ) return nullptr;

    std::array<uint8_t, 4> bgColor;
    const uint8_t* bg = CanvasBackground( m_gif, bgColor );
    std::vector<uint8_t> canvas;
    if( !AllocateCanvas( m_gif, canvas, bg ) ) return nullptr;

    GraphicsControlBlock gcb;
    GetGraphicsControl( m_gif, 0, gcb );
    if( !DrawFrame( m_gif, 0, canvas, gcb ) ) return nullptr;

    auto bmp = std::make_unique<Bitmap>( m_gif->SWidth, m_gif->SHeight );
    memcpy( bmp->Data(), canvas.data(), canvas.size() );
    return bmp;
}

std::unique_ptr<BitmapAnim> GifLoader::LoadAnim()
{
    if( !EnsureLoaded() ) return nullptr;

    std::array<uint8_t, 4> bgColor;
    const uint8_t* bg = CanvasBackground( m_gif, bgColor );
    std::vector<uint8_t> canvas;
    if( !AllocateCanvas( m_gif, canvas, bg ) ) return nullptr;

    auto anim = std::make_unique<BitmapAnim>( uint32_t( m_gif->ImageCount ) );
    std::vector<uint8_t> previous;

    for( int i = 0; i < m_gif->ImageCount; i++ )
    {
        GraphicsControlBlock gcb;
        GetGraphicsControl( m_gif, i, gcb );

        const auto& desc = m_gif->SavedImages[i].ImageDesc;
        if( !ValidateFrameRect( m_gif, desc ) ) return nullptr;

        if( gcb.DisposalMode == DISPOSE_PREVIOUS )
        {
            previous.resize( size_t( desc.Width ) * desc.Height * 4 );
            CopyRect( canvas, previous, m_gif, desc );
        }

        if( !DrawFrame( m_gif, i, canvas, gcb ) ) return nullptr;

        auto bmp = std::make_shared<Bitmap>( m_gif->SWidth, m_gif->SHeight );
        memcpy( bmp->Data(), canvas.data(), canvas.size() );

        const int delayCs = gcb.DelayTime < 2 ? 10 : gcb.DelayTime;
        uint64_t delayUs = uint64_t( delayCs ) * 10000ull;
        if( delayUs > std::numeric_limits<uint32_t>::max() ) delayUs = std::numeric_limits<uint32_t>::max();
        anim->AddFrame( std::move( bmp ), uint32_t( delayUs ) );

        if( gcb.DisposalMode == DISPOSE_BACKGROUND )
        {
            ClearRect( canvas, m_gif, desc, bg );
        }
        else if( gcb.DisposalMode == DISPOSE_PREVIOUS )
        {
            CopyRect( previous, canvas, m_gif, desc );
        }
    }

    return anim;
}
