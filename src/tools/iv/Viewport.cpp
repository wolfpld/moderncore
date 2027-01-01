#include <algorithm>
#include <array>
#include <cmath>
#include <dirent.h>
#include <format>
#include <linux/input-event-codes.h>
#include <nfd.h>
#include <numbers>
#include <signal.h>
#include <stdlib.h>
#include <string_view>
#include <sys/stat.h>
#include <time.h>
#include <tracy/Tracy.hpp>
#include <vulkan/vulkan.h>
#include <vulkan/vk_enum_string_helper.h>

#include "Background.hpp"
#include "BusyIndicator.hpp"
#include "ImageView.hpp"
#include "Orientation.hpp"
#include "vulkan/ext/Texture.hpp"
#include "Selection.hpp"
#include "TextureFormats.hpp"
#include "Viewport.hpp"
#include "image/ImageLoader.hpp"
#include "image/vector/SvgImage.hpp"
#include "util/Bitmap.hpp"
#include "util/BitmapAnim.hpp"
#include "util/BitmapHdr.hpp"
#include "util/Config.hpp"
#include "util/EmbedData.hpp"
#include "util/Filesystem.hpp"
#include "util/Home.hpp"
#include "util/Invoke.hpp"
#include "util/MemoryBuffer.hpp"
#include "util/NaturalSort.hpp"
#include "util/Panic.hpp"
#include "util/TaskDispatch.hpp"
#include "util/Url.hpp"
#include "vulkan/VlkCommandBuffer.hpp"
#include "vulkan/VlkDevice.hpp"
#include "vulkan/VlkInstance.hpp"
#include "vulkan/VlkPhysicalDevice.hpp"
#include "vulkan/ext/DeviceInfo.hpp"
#include "vulkan/ext/ImageModel.hpp"
#include "vulkan/ext/PhysDevSel.hpp"
#include "vulkan/ext/Tracy.hpp"
#include "wayland/WaylandCursor.hpp"
#include "wayland/WaylandDisplay.hpp"
#include "wayland/WaylandKeys.hpp"
#include "wayland/WaylandScroll.hpp"
#include "wayland/WaylandWindow.hpp"

#include "data/IconSvg.hpp"

enum class ImageType
{
    Png,
    Exr
};

static uint64_t Now()
{
    timespec ts;
    clock_gettime( CLOCK_MONOTONIC, &ts );
    return uint64_t( ts.tv_sec ) * 1000000000 + ts.tv_nsec;
}

Viewport::Viewport( WaylandDisplay& display, VlkInstance& vkInstance, int gpu, bool hdr )
    : m_display( display )
    , m_vkInstance( vkInstance )
    , m_td( std::make_unique<TaskDispatch>( std::thread::hardware_concurrency() - 1, "Worker", 2 ) )
    , m_window( std::make_shared<WaylandWindow>( display, vkInstance ) )
    , m_provider( std::make_shared<ImageProvider>( *m_td ) )
    , m_hdr( hdr )
{
    ZoneScoped;

    m_nfdInit = NFD_Init() == NFD_OKAY;
    if( m_nfdInit ) NFD_SetWaylandDisplay( display.Display() );

    static constexpr WaylandWindow::Listener listener = {
        .OnClose = Method( Close ),
        .OnRender = Method( Render ),
        .OnScale = Method( Scale ),
        .OnResize = Method( Resize ),
        .OnFormatChange = Method( FormatChange ),
        .OnClipboard = Method( Clipboard ),
        .OnDrag = Method( Drag ),
        .OnDrop = Method( Drop ),
        .OnKeyEvent = Method( KeyEvent ),
        .OnMouseEnter = Method( MouseEnter ),
        .OnMouseLeave = Method( MouseLeave ),
        .OnMouseMove = Method( MouseMove ),
        .OnMouseButton = Method( MouseButton ),
        .OnScroll = Method( Scroll )
    };

    Unembed( IconSvg );

    m_window->SetListener( &listener, this );
    m_window->SetAppId( "iv" );
    m_window->SetTitle( "IV" );
    m_window->SetIcon( SvgImage { IconSvg } );
    m_window->Commit();
    m_display.Roundtrip();

    const auto& devices = m_vkInstance.QueryPhysicalDevices();
    CheckPanic( !devices.empty(), "No Vulkan physical devices found" );
    mclog( LogLevel::Info, "Found %d Vulkan physical devices", devices.size() );

    std::shared_ptr<VlkPhysicalDevice> physDevice;
    if( gpu >= 0 )
    {
        CheckPanic( gpu < devices.size(), "Invalid GPU id, must be in range 0 - %d", devices.size() - 1 );
        physDevice = devices[gpu];
    }
    else
    {
        physDevice = PhysDevSel::PickBest( devices, m_window->VkSurface(), PhysDevSel::RequireGraphic | PhysDevSel::RequireCompute );
        CheckPanic( physDevice, "Failed to find suitable Vulkan physical device" );
    }
    mclog( LogLevel::Info, "Selected GPU: %s", physDevice->Properties().deviceName );

    Config cfg( "iv.ini" );
    const auto width = cfg.Get( "Window", "Width", 1280 );
    const auto height = cfg.Get( "Window", "Height", 720 );
    const auto maximized = cfg.Get( "Window", "Maximized", 0 );

    m_device = std::make_shared<VlkDevice>( m_vkInstance, physDevice, VlkDevice::RequireGraphic | VlkDevice::RequireCompute | VlkDevice::RequirePresent, m_window->VkSurface() );
    PrintQueueConfig( *m_device );
    m_window->SetDevice( m_device );
    m_window->ResizeNoScale( width, height );
    m_window->Maximize( maximized );

    if( m_window->HdrCapable() ) mclog( LogLevel::Info, "HDR capable" );

    const auto format = m_window->GetFormat();
    const auto scale = m_window->GetScale() / 120.f;
    m_background = std::make_shared<Background>( *m_window, m_device, format );
    m_busyIndicator = std::make_shared<BusyIndicator>( *m_window, m_device, format, scale );
    m_selection = std::make_shared<Selection>( m_window, m_device, format, scale );
    m_view = std::make_shared<ImageView>( *m_window, m_device, format, m_window->GetSize(), scale, *m_selection );

    const char* token = getenv( "XDG_ACTIVATION_TOKEN" );
    if( token )
    {
        m_window->Activate( token );
        unsetenv( "XDG_ACTIVATION_TOKEN" );
    }

    m_lastTime = Now();
    m_window->InvokeRender();
}

Viewport::~Viewport()
{
    {
        std::lock_guard lock( m_lock );
        StopAnimationTimer();
    }

    const auto winSize = m_window->GetSizeFloating();
    const auto maximized = m_window->IsMaximized();

    m_window->Close();
    m_provider->CancelAll();
    m_provider.reset();

    const auto configPath = Config::GetPath();
    if( CreateDirectories( configPath ) )
    {
        FILE* f = fopen( ( configPath + "iv.ini" ).c_str(), "w" );
        if( f )
        {
            fprintf( f, "[Window]\n" );
            fprintf( f, "Width = %u\n", winSize.width );
            fprintf( f, "Height = %u\n", winSize.height );
            fprintf( f, "Maximized = %d\n", maximized );
            fclose( f );
        }
    }

    if( m_nfdInit ) NFD_Quit();
}

void Viewport::LoadImage( const char* path, bool scanDirectory, bool preserveView )
{
    ZoneScoped;
    VkExtent2D target;
    if( preserveView )
    {
        std::lock_guard viewLock( *m_view );
        target = m_view->HasBitmap() ? m_view->GetBitmapExtent() : m_window->GetSize();
    }
    else
    {
        target = m_window->GetSize();
    }
    std::lock_guard lock( m_lock );
    StopAnimationTimer();
    const auto id = m_provider->LoadImage( path, m_hdr && m_window->HdrCapable(), Method( ImageHandler ), this, { .preserveView = preserveView, .targetWidth = target.width, .targetHeight = target.height }, m_view->ChunkSinkFactory() );
    ZoneTextF( "id %ld", id );

    const auto oldJob = m_currentJob;
    m_currentJob = id;
    if( oldJob != -1 ) m_provider->Cancel( oldJob );

    SetBusy();

    if( scanDirectory )
    {
        std::string dir, origin;

        auto pos = std::string_view( path ).find_last_of( '/' );
        if( pos == std::string_view::npos )
        {
            dir = ".";
            origin = dir + '/' + path;
        }
        else
        {
            dir = std::string( path, 0, pos );
            origin = path;
        }

        mclog( LogLevel::Info, "Scanning directory %s", dir.c_str() );
        auto files = FindLoadableImages( ListDirectory( dir ) );
        if( files.empty() ) return;
        mclog( LogLevel::Info, "Found %zu files", files.size() );
        SetFileList( std::move( files ), std::move( origin ) );
    }
}

void Viewport::LoadImage( int fd, const char* origin, int dndFd )
{
    ZoneScoped;
    std::lock_guard lock( m_lock );
    StopAnimationTimer();
    m_currentJob = -1;
    m_provider->CancelAll();
    const auto target = m_window->GetSize();
    m_currentJob = m_provider->LoadImage( fd, m_hdr && m_window->HdrCapable(), Method( ImageHandler ), this, origin, { .dndFd = dndFd, .targetWidth = target.width, .targetHeight = target.height }, m_view->ChunkSinkFactory() );
    ZoneTextF( "id %ld", m_currentJob );
    SetBusy();
}

void Viewport::LoadImage( const std::vector<std::string>& paths )
{
    ZoneScoped;
    CheckPanic( !paths.empty(), "No files to load" );

    auto files = FindLoadableImages( paths );
    if( files.empty() )
    {
        mclog( LogLevel::Error, "No valid files to load" );
        return;
    }

    if( files.size() == 1 )
    {
        LoadImage( files[0].c_str(), true );
    }
    else
    {
        m_fileList = std::move( files );
        m_fileIndex = 0;
        m_origin = m_fileList[0];
        LoadImage( m_fileList[0].c_str(), false );
    }
}

void Viewport::SetBusy()
{
    if( !m_isBusy )
    {
        m_isBusy = true;
        m_busyIndicator->ResetTime();
        m_window->SetCursor( WaylandCursor::Wait );
        WantRender();
    }
}

void Viewport::Update( float delta )
{
    std::lock_guard lock( m_lock );
    if( m_isBusy )
    {
        m_busyIndicator->Update( delta );
        m_render = true;
    }

    if( m_view->HasBitmap() )
    {
        const auto imgScale = m_view->GetImgScale();
        if( imgScale != m_viewScale )
        {
            m_viewScale = imgScale;
            m_updateTitle = true;
        }

        if( m_selection->IsActive() )
        {
            m_selection->Update( delta );
            WantRender();
        }
    }
    if( m_updateTitle )
    {
        m_updateTitle = false;
        bool hdr = m_hdr && m_window->HdrCapable();
        auto& extent = m_view->GetBitmapExtent();
        const auto origin = m_origin.empty() ? "Untitled" : m_origin.c_str();
        if( m_fileList.size() > 1 )
        {
            m_window->SetTitle( std::format( "{} [{}/{}] - {}×{} - {:.2f}% <{}> — IV", origin, m_fileIndex + 1, m_fileList.size(), extent.width, extent.height, m_viewScale * 100, hdr ? "h" : "s"  ).c_str() );
        }
        else
        {
            m_window->SetTitle( std::format( "{} - {}×{} - {:.2f}% <{}> — IV", origin, extent.width, extent.height, m_viewScale * 100, hdr ? "h" : "s"  ).c_str() );
        }
    }
}

void Viewport::StartAnimationTimer( uint32_t delayMs )
{
    m_animTimer.reset();
    const uint64_t token = ++m_animToken;
    m_animTimer = m_display.AddTimer( delayMs, [this, token] { AnimationTimerFired( token ); } );
}

void Viewport::StopAnimationTimer()
{
    ++m_animToken;
    m_animTimer.reset();
}

void Viewport::AnimationTimerFired( uint64_t token )
{
    std::scoped_lock lock( *m_view, m_lock );
    if( token != m_animToken || !m_animTimer ) return;

    if( !m_view->AdvanceAnimation() )
    {
        StopAnimationTimer();
        return;
    }

    m_animTimer->Reset( m_view->AnimationDelayMs() );
    WantRender();
}

void Viewport::WantRender()
{
    if( m_render ) return;
    m_lastTime = Now();
    m_render = true;
    m_window->ResumeIfIdle();
}

void Viewport::Close()
{
    m_display.Stop();
}

bool Viewport::Render()
{
    ZoneScoped;

    m_lock.lock();
    const auto now = Now();
    const auto delta = std::min( now - m_lastTime, uint64_t( 1000000000 ) ) / 1000000000.f;
    m_lastTime = now;
    m_lock.unlock();

    m_window->Update();

    std::lock_guard lock( *m_view );
    Update( delta );

    if( !m_render ) return false;
    m_render = false;

    FrameMark;
    m_view->PrepareRender( m_window->GetSize() );
    auto& cmdbuf = m_window->BeginFrame();

    const VkRenderingAttachmentInfo attachmentInfo = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = m_window->GetImageView(),
        .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE
    };
    const VkRenderingInfo renderingInfo = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = { { 0, 0 }, m_window->GetSize() },
        .layerCount = 1,
        .colorAttachmentCount = 1,
        .pColorAttachments = &attachmentInfo
    };

    vkCmdBeginRendering( cmdbuf, &renderingInfo );
    {
        std::lock_guard lock( m_lock );
        ZoneVk( *m_device, cmdbuf, "Viewport", true );
        m_background->Render( cmdbuf, m_window->GetSize() );
        if( m_view->HasBitmap() )
        {
            m_view->Render( cmdbuf, m_window->GetSize() );
            if( m_selection->IsActive() )
            {
                m_selection->Render( cmdbuf, m_window->GetSize() );
            }
        }
        if( m_isBusy )
        {
            m_busyIndicator->Render( cmdbuf, m_window->GetSize() );
        }
    }
    vkCmdEndRendering( cmdbuf );
    m_window->EndFrame();

    return true;
}

void Viewport::Scale( uint32_t width, uint32_t height, uint32_t scale )
{
    ZoneScoped;
    ZoneTextF( "scale %u, width %u, height %u", scale, width, height );

    const auto normScale = scale / 120.f;
    mclog( LogLevel::Info, "Preferred window scale: %g, size: %ux%u", normScale, width, height );

    m_busyIndicator->SetScale( normScale );
    m_selection->SetScale( normScale );

    m_view->lock();
    m_view->SetScale( normScale, m_window->GetSize() );
    m_view->unlock();

    std::lock_guard lock( m_lock );
    m_render = true;
}

void Viewport::Resize( uint32_t width, uint32_t height )
{
    ZoneScoped;
    ZoneTextF( "width %u, height %u", width, height );

    m_view->lock();
    m_view->Resize( m_window->GetSize() );
    m_view->unlock();

    std::lock_guard lock( m_lock );
    m_render = true;
}

void Viewport::FormatChange( VkFormat format )
{
    ZoneScoped;
    ZoneTextF( "%s", string_VkFormat( format ) );

    m_background->FormatChange( format );
    m_busyIndicator->FormatChange( format );
    m_selection->FormatChange( format );

    m_view->lock();
    m_view->FormatChange( format );
    m_view->unlock();

    std::lock_guard lock( m_lock );
    m_render = true;
}

void Viewport::Clipboard( const unordered_flat_set<std::string>& mimeTypes )
{
    m_clipboardOffer = mimeTypes;
}

void Viewport::Drag( const unordered_flat_set<std::string>& mimeTypes )
{
    if( mimeTypes.empty() ) return;

    auto it = mimeTypes.find( "text/uri-list" );
    if( it != mimeTypes.end() )
    {
        const auto uriList = ProcessUriList( MemoryBuffer( m_window->GetDnd( "text/uri-list" ) ).AsString() );
        const auto files = FindLoadableImages( FindValidFiles( uriList ) );
        if( !files.empty() )
        {
            m_window->AcceptDndMime( "text/uri-list" );
            return;
        }
        else if( !uriList.empty() )
        {
            m_loadOrigin = uriList[0];
        }
    }

    it = mimeTypes.find( "image/apng" );
    if( it != mimeTypes.end() )
    {
        m_window->AcceptDndMime( "image/apng" );
        return;
    }

    it = mimeTypes.find( "image/png" );
    if( it != mimeTypes.end() )
    {
        m_window->AcceptDndMime( "image/png" );
        return;
    }

    m_window->AcceptDndMime( nullptr );
}

void Viewport::Drop( int fd, const char* mime )
{
    if( strcmp( mime, "text/uri-list" ) == 0 )
    {
        auto fn = MemoryBuffer( fd, MemoryBuffer::Borrow ).AsString();
        m_window->FinishDnd( fd );
        const auto uriList = ProcessUriList( std::move( fn ) );
        auto files = FindLoadableImages( FindValidFiles( uriList ) );
        if( !files.empty() )
        {
            if( files.size() == 1 )
            {
                LoadImage( files[0].c_str(), true );
            }
            else
            {
                SetFileList( std::move( files ), files[0] );
                LoadImage( m_fileList[m_fileIndex].c_str(), false );
            }
        }
    }
    else if( strcmp( mime, "image/png" ) == 0 || strcmp( mime, "image/apng" ) == 0 )
    {
        m_fileList.clear();
        LoadImage( fd, m_loadOrigin.c_str(), fd + 1 );
    }
    else
    {
        Panic( "Unsupported MIME type: %s", mime );
    }

    m_loadOrigin.clear();
}

static void SaveImage( const char* path, ImageType type, const std::shared_ptr<ImageModel>& tex, VlkDevice& device, TaskDispatch* td )
{
    const auto format = tex->Format();

    if( type == ImageType::Exr )
    {
        CheckPanic( format == HdrFormat, "Saving EXR, but texture is not HDR!" );
        auto bmp = tex->ReadbackHdr( device );
        bmp->NormalizeOrientation();
        bmp->SetColorspace( Colorspace::BT709, td );
        bmp->SaveExr( path );
        return;
    }

    std::shared_ptr<Bitmap> bmp;
    if( format == SdrFormat )
    {
        bmp = tex->ReadbackSdr( device );
        bmp->NormalizeOrientation();
    }
    else
    {
        auto hdr = tex->ReadbackHdr( device );
        hdr->NormalizeOrientation();
        hdr->SetColorspace( Colorspace::BT709, td );
        bmp = hdr->Tonemap( ToneMap::Operator::PbrNeutral );
    }

    bmp->SavePng( path );
}

void Viewport::KeyEvent( uint32_t key, int mods, WaylandKeyState state )
{
    switch( state )
    {
    case WaylandKeyState::Release:
        KeyUp( key, mods );
        break;
    case WaylandKeyState::Press:
        KeyDown( key, mods );
        break;
    case WaylandKeyState::Repeat:
        KeyRepeat( key, mods );
        break;
    }
}

void Viewport::KeyDown( uint32_t key, int mods )
{
    ZoneScoped;
    ZoneValue( key );

    if( mods & CtrlBit && key == KEY_V )
    {
        PasteClipboard();
    }
    else if( mods & CtrlBit && key == KEY_C )
    {
        CopyToClipboard();
    }
    else if( mods & CtrlBit && key == KEY_X )
    {
        CutSelection();
    }
    else if( mods & CtrlBit && key == KEY_S )
    {
        if( !m_nfdInit ) return;

        auto tex = m_view->GetImage();
        if( !tex ) return;

        std::shared_ptr<BitmapAnim> anim;
        if( m_view->IsAnimated() ) anim = m_view->SnapshotAnimation();
        const bool animated = anim && anim->FrameCount() > 0;
        if( animated )
        {
            for( size_t i = 0; i < anim->FrameCount(); i++ )
            {
                anim->GetFrame( i ).bmp->NormalizeOrientation();
            }
        }
        const auto isHdr = tex->Format() == HdrFormat;

        std::vector<nfdu8filteritem_t> filters;
        if( animated ) filters.emplace_back( nfdu8filteritem_t { "APNG image", "*.apng" } );
        filters.emplace_back( nfdu8filteritem_t { "PNG image", "*.png" } );
        if( !animated && isHdr ) filters.emplace_back( nfdu8filteritem_t { "EXR image", "*.exr" } );
        nfdsavedialogu8args_t args = {
            .filterList = filters.data(),
            .filterCount = (nfdfiltersize_t)filters.size(),
            .parentWindow = {
                .type = NFD_WINDOW_HANDLE_TYPE_WAYLAND,
                .handle = m_window->Surface()
            }
        };

        nfdu8char_t* path;
        if( NFD_SaveDialogU8_With( &path, &args ) == NFD_OKAY )
        {
            auto str = std::string( path );
            NFD_FreePathU8( path );

            if( animated )
            {
                if( str.ends_with( ".png" ) )
                {
                    anim->GetFrame( 0 ).bmp->SavePng( str.c_str(), 1 );
                }
                else
                {
                    if( !str.ends_with( ".apng" ) ) str += ".apng";
                    anim->SaveApng( str.c_str(), 1 );
                }
            }
            else
            {
                ImageType type;
                if( str.ends_with( ".png" ) )
                {
                    type = ImageType::Png;
                }
                else if( isHdr && str.ends_with( ".exr" ) )
                {
                    type = ImageType::Exr;
                }
                else
                {
                    str += ".png";
                    type = ImageType::Png;
                }

                SaveImage( str.c_str(), type, tex, *m_device, m_td.get() );
            }

            std::lock_guard lock( m_lock );
            m_origin = str.substr( str.find_last_of( '/' ) + 1 );
            m_updateTitle = true;
            WantRender();
        }
    }
    else if( key == KEY_F )
    {
        std::lock_guard lock( *m_view );
        if( !m_view->HasBitmap() ) return;
        if( mods == 0 )
        {
            m_view->FitToExtent( m_window->GetSize() );
            std::lock_guard lock( m_lock );
            WantRender();
        }
        else if( mods == CtrlBit )
        {
            m_view->FitToWindow( m_window->GetSize() );
            std::lock_guard lock( m_lock );
            WantRender();
        }
        else if( mods == ShiftBit )
        {
            std::lock_guard lock( *m_window );
            if( m_window->IsMaximized() || m_window->IsFullscreen() )
            {
                m_view->FitToExtent( m_window->GetSize() );
                std::lock_guard lock( m_lock );
                WantRender();
            }
            else
            {
                auto& size = m_view->GetBitmapExtent();
                const auto bounds = m_window->GetBounds();
                if( bounds.width != 0 && bounds.height != 0 )
                {
                    uint32_t w, h;
                    if( bounds.width >= size.width && bounds.height >= size.height )
                    {
                        w = size.width;
                        h = size.height;
                    }
                    else
                    {
                        const auto scale = std::min( float( bounds.width ) / size.width, float( bounds.height ) / size.height );
                        w = size.width * scale;
                        h = size.height * scale;
                    }

                    // Don't let the window get too small. 150 px is the minimum window size KDE allows.
                    const auto dpi = m_window->GetScale();
                    const auto minSize = 150 * dpi / 120;
                    w = std::max( w, minSize );
                    h = std::max( h, minSize );
    
                    m_window->Resize( w, h, true );
                    m_view->FitToExtent( VkExtent2D( w, h ) );
                }
                else
                {
                    m_view->FitToExtent( m_window->GetSize() );
                    std::lock_guard lock( m_lock );
                    WantRender();
                }
            }
        }
    }
    else if( mods == 0 && key >= KEY_1 && key <= KEY_4 )
    {
        std::unique_lock viewLock( *m_view );
        if( !m_view->HasBitmap() ) return;
        m_view->FitPixelPerfect( m_window->GetSize(), 1 << ( key - KEY_1 ), m_mouseFocus ? &m_mousePos : nullptr );
        viewLock.unlock();

        std::lock_guard lock( m_lock );
        WantRender();
    }
    else if( mods == 0 && ( key == KEY_F11 || ( key == KEY_ESC && m_window->IsFullscreen() ) ) )
    {
        m_window->Fullscreen( !m_window->IsFullscreen() );
        std::lock_guard lock( m_lock );
        WantRender();
    }
    else if( mods == 0 && key == KEY_ESC )
    {
        Close();
    }
    else if( mods == 0 && key == KEY_RIGHT )
    {
        NextImage();
    }
    else if( mods == 0 && key == KEY_LEFT )
    {
        PrevImage();
    }
    else if( mods == 0 && key == KEY_H )
    {
        if( m_window->HdrCapable() )
        {
            bool hasBitmap;
            {
                std::lock_guard viewLock( *m_view );
                hasBitmap = m_view->HasBitmap();
            }

            std::string path;
            bool preserveView = false;
            {
                std::lock_guard lock( m_lock );
                m_hdr = !m_hdr;
                if( !m_fileList.empty() )
                {
                    path = m_fileList[m_fileIndex];
                    preserveView = hasBitmap && m_displayedOrigin == path;
                }
            }

            if( !path.empty() ) LoadImage( path.c_str(), false, preserveView );
            m_updateTitle = true;
            WantRender();
        }
    }
}

void Viewport::KeyUp( uint32_t key, int mods )
{
}

void Viewport::KeyRepeat( uint32_t key, int mods )
{
    if( mods == 0 && key == KEY_RIGHT )
    {
        NextImage();
    }
    else if( mods == 0 && key == KEY_LEFT )
    {
        PrevImage();
    }
}

void Viewport::NextImage()
{
    if( m_fileList.size() > 1 )
    {
        m_fileIndex = ( m_fileIndex + 1 ) % m_fileList.size();
        LoadImage( m_fileList[m_fileIndex].c_str(), false );
    }
}

void Viewport::PrevImage()
{
    if( m_fileList.size() > 1 )
    {
        m_fileIndex = ( m_fileIndex + m_fileList.size() - 1 ) % m_fileList.size();
        LoadImage( m_fileList[m_fileIndex].c_str(), false );
    }
}

void Viewport::MouseEnter( float x, float y )
{
    m_mousePos = { x, y };
    m_mouseFocus = true;
}

void Viewport::MouseLeave()
{
    m_mouseFocus = false;
}

void Viewport::MouseMove( float x, float y )
{
    if( m_imageDrag )
    {
        m_view->lock();
        m_view->Pan( { x - m_mousePos.x, y - m_mousePos.y } );
        m_view->unlock();

        std::lock_guard lock( m_lock );
        WantRender();
    }

    m_mousePos = { x, y };

    if( m_selectionDrag )
    {
        m_view->lock();
        if( !m_selection->MouseMove( m_mousePos ) ) m_selectionDrag = false;
        m_view->unlock();

        std::lock_guard lock( m_lock );
        WantRender();
    }
    else if( !m_imageDrag && m_selection->IsActive() )
    {
        std::lock_guard lock( *m_view );
        SetMousePointer();
    }
}

void Viewport::MouseButton( uint32_t button, bool pressed )
{
    if( button == BTN_LEFT && ( !m_imageDrag || ( m_selectionDrag && !pressed ) ) )
    {
        std::lock_guard lock( *m_view );
        if( m_view->HasBitmap() )
        {
            m_selectionDrag = pressed;
            m_selection->MouseButton( m_mousePos, pressed );
            SetMousePointer();
            WantRender();
        }
    }
    if( button == BTN_RIGHT )
    {
        std::lock_guard lock( *m_view );
        if( m_view->HasBitmap() )
        {
            m_imageDrag = pressed;
            SetMousePointer();
            m_window->ResumeIfIdle();
        }
    }
}

void Viewport::Scroll( const WaylandScroll& scroll )
{
    if( scroll.delta.y != 0 )
    {
        std::unique_lock viewLock( *m_view );
        if( m_view->HasBitmap() )
        {
            float factor;
            const auto delta = -scroll.delta.y;
            if( scroll.source == WaylandScroll::Source::Wheel )
            {
                factor = delta / 15.f * std::numbers::sqrt2_v<float>;
                if( delta < 0 ) factor = -1.f / factor;
            }
            else
            {
                factor = 1 + delta * 0.01f;
            }
            m_view->Zoom( m_mousePos, factor );

            if( !m_imageDrag && m_selection->IsActive() ) SetMousePointer();
            viewLock.unlock();

            std::lock_guard lock( m_lock );
            WantRender();
        }
    }
}

static WaylandCursor ResizeAreaToWaylandCursor( Selection::ResizeArea area )
{
    switch( area )
    {
    case Selection::ResizeArea::UpLeft: return WaylandCursor::ResizeNW;
    case Selection::ResizeArea::UpRight: return WaylandCursor::ResizeNE;
    case Selection::ResizeArea::DownLeft: return WaylandCursor::ResizeSW;
    case Selection::ResizeArea::DownRight: return WaylandCursor::ResizeSE;
    case Selection::ResizeArea::Up: return WaylandCursor::ResizeN;
    case Selection::ResizeArea::Down: return WaylandCursor::ResizeS;
    case Selection::ResizeArea::Left: return WaylandCursor::ResizeW;
    case Selection::ResizeArea::Right: return WaylandCursor::ResizeE;
    case Selection::ResizeArea::None: return WaylandCursor::Default;
    }
}

void Viewport::SetMousePointer()
{
    if( m_imageDrag )
    {
        m_window->SetCursor( WaylandCursor::Grabbing );
    }
    else if( m_selectionDrag )
    {
        const auto area = m_selection->ActiveResizeArea();
        if( area == Selection::ResizeArea::None )
        {
            m_window->SetCursor( WaylandCursor::Crosshair );
        }
        else
        {
            m_window->SetCursor( ResizeAreaToWaylandCursor( area ) );
        }
    }
    else if( m_selection->IsActive() )
    {
        m_window->SetCursor( ResizeAreaToWaylandCursor( m_selection->GetResizeArea( m_mousePos ) ) );
    }
    else
    {
        m_window->SetCursor( WaylandCursor::Default );
    }
}

static VkRect2D DisplayRectToStored( const VkRect2D& rect, int orientation, uint32_t storedW, uint32_t storedH )
{
    const int o = Orientation::Normalize( orientation );
    if( o == 1 ) return rect;

    const uint32_t displayW = Orientation::DisplayWidth( storedW, storedH, o );
    const uint32_t displayH = Orientation::DisplayHeight( storedW, storedH, o );
    float sx0, sy0, sx1, sy1;
    Orientation::MapRect( Orientation::Inverse( o ), float( displayW ), float( displayH ),
        float( rect.offset.x ), float( rect.offset.y ),
        float( rect.offset.x + int32_t( rect.extent.width ) ), float( rect.offset.y + int32_t( rect.extent.height ) ),
        sx0, sy0, sx1, sy1 );

    const int32_t x0 = int32_t( std::lround( sx0 ) );
    const int32_t y0 = int32_t( std::lround( sy0 ) );
    const int32_t x1 = int32_t( std::lround( sx1 ) );
    const int32_t y1 = int32_t( std::lround( sy1 ) );
    return VkRect2D {
        .offset = { x0, y0 },
        .extent = { uint32_t( x1 - x0 ), uint32_t( y1 - y0 ) }
    };
}

static bool IsFullClip( const VkRect2D& clip, int orientation, uint32_t storedW, uint32_t storedH )
{
    const int o = Orientation::Normalize( orientation );
    const uint32_t displayW = Orientation::DisplayWidth( storedW, storedH, o );
    const uint32_t displayH = Orientation::DisplayHeight( storedW, storedH, o );
    return clip.offset.x == 0 && clip.offset.y == 0 &&
           clip.extent.width == displayW && clip.extent.height == displayH;
}

static std::shared_ptr<BitmapAnim> CropAnimation( const std::shared_ptr<BitmapAnim>& anim, const VkRect2D& clip )
{
    if( !anim || anim->FrameCount() == 0 ) return {};

    const auto& first = anim->GetFrame( 0 );
    if( !first.bmp ) return {};
    const uint32_t width = first.bmp->Width();
    const uint32_t height = first.bmp->Height();
    const int orientation = Orientation::Normalize( first.bmp->Orientation() );

    if( IsFullClip( clip, orientation, width, height ) ) return anim;

    const uint32_t displayW = Orientation::DisplayWidth( width, height, orientation );
    const uint32_t displayH = Orientation::DisplayHeight( width, height, orientation );
    if( clip.offset.x < 0 || clip.offset.y < 0 || clip.extent.width == 0 || clip.extent.height == 0 ) return {};
    if( uint64_t( clip.offset.x ) + clip.extent.width > displayW ||
        uint64_t( clip.offset.y ) + clip.extent.height > displayH ) return {};

    const auto stored = DisplayRectToStored( clip, orientation, width, height );

    auto cropped = std::make_shared<BitmapAnim>( uint32_t( anim->FrameCount() ) );
    for( size_t i = 0; i < anim->FrameCount(); i++ )
    {
        const auto& frame = anim->GetFrame( i );
        if( !frame.bmp || frame.bmp->Width() != width || frame.bmp->Height() != height ) return {};

        auto bmp = std::make_shared<Bitmap>( stored.extent.width, stored.extent.height, orientation );
        for( uint32_t y = 0; y < stored.extent.height; y++ )
        {
            memcpy( bmp->Data() + size_t( y ) * stored.extent.width * 4,
                    frame.bmp->Data() + ( size_t( y + stored.offset.y ) * width + stored.offset.x ) * 4,
                    size_t( stored.extent.width ) * 4 );
        }
        cropped->AddFrame( std::move( bmp ), frame.delay_us );
    }
    return cropped;
}

static std::shared_ptr<BitmapAnim> CutAnimation( const std::shared_ptr<BitmapAnim>& anim, const VkRect2D& clip )
{
    if( !anim || anim->FrameCount() == 0 ) return {};

    const auto& first = anim->GetFrame( 0 );
    if( !first.bmp ) return {};
    const uint32_t width = first.bmp->Width();
    const uint32_t height = first.bmp->Height();
    const int orientation = Orientation::Normalize( first.bmp->Orientation() );

    const uint32_t displayW = Orientation::DisplayWidth( width, height, orientation );
    const uint32_t displayH = Orientation::DisplayHeight( width, height, orientation );
    if( clip.offset.x < 0 || clip.offset.y < 0 || clip.extent.width == 0 || clip.extent.height == 0 ) return {};
    if( uint64_t( clip.offset.x ) + clip.extent.width > displayW ||
        uint64_t( clip.offset.y ) + clip.extent.height > displayH ) return {};

    const auto stored = DisplayRectToStored( clip, orientation, width, height );

    auto cut = std::make_shared<BitmapAnim>( uint32_t( anim->FrameCount() ) );
    for( size_t i = 0; i < anim->FrameCount(); i++ )
    {
        const auto& frame = anim->GetFrame( i );
        if( !frame.bmp || frame.bmp->Width() != width || frame.bmp->Height() != height ) return {};

        auto bmp = std::make_shared<Bitmap>( width, height, orientation );
        memcpy( bmp->Data(), frame.bmp->Data(), size_t( width ) * height * 4 );
        bmp->FillBlack( stored.offset.x, stored.offset.y, stored.extent.width, stored.extent.height );
        cut->AddFrame( std::move( bmp ), frame.delay_us );
    }
    return cut;
}

bool Viewport::SendClipboard( const char* mimeType, int32_t fd )
{
    if( !m_clipboard && !m_clipboardAnim ) return false;
    ZoneScoped;

    if( strcmp( mimeType, "image/apng" ) == 0 )
    {
        if( !m_clipboardAnim ) return false;
        auto anim = m_clipboardAnim;
        std::thread thread( [anim = std::move( anim ), fd]() {
            ZoneScoped;
            signal( SIGPIPE, SIG_IGN );
            anim->SaveApng( fd, 1 );
            close( fd );
        } );
        thread.detach();
    }
    else if( strcmp( mimeType, "image/png" ) == 0 )
    {
        std::shared_ptr<Bitmap> bmp;
        if( m_clipboardAnim )
        {
            bmp = m_clipboardAnim->GetFrame( 0 ).bmp;
        }
        else if( m_clipboard )
        {
            if( m_clipboard->Format() == SdrFormat )
            {
                bmp = m_clipboard->ReadbackSdr( *m_device );
            }
            else
            {
                auto hdr = m_clipboard->ReadbackHdr( *m_device );
                hdr->SetColorspace( Colorspace::BT709, m_td.get() );
                bmp = hdr->Tonemap( ToneMap::Operator::PbrNeutral );
            }

            if( !IsFullClip( m_clipboardClip, bmp->Orientation(), bmp->Width(), bmp->Height() ) )
            {
                const auto stored = DisplayRectToStored( m_clipboardClip, bmp->Orientation(), bmp->Width(), bmp->Height() );
                bmp->Crop( stored.offset.x, stored.offset.y, stored.extent.width, stored.extent.height );
            }
        }
        if( !bmp ) return false;

        std::thread thread( [bmp = std::move( bmp ), fd]() {
            ZoneScoped;
            signal( SIGPIPE, SIG_IGN );
            bmp->SavePng( fd, 1 );
            close( fd );
        } );
        thread.detach();
    }
    else if( strcmp( mimeType, "image/x-exr" ) == 0 )
    {
        if( !m_clipboard || m_clipboard->Format() != HdrFormat )
        {
            mclog( LogLevel::Error, "Format %s requested but clipboard contains no HDR image.", mimeType );
            return false;
        }

        auto bmp = m_clipboard->ReadbackHdr( *m_device );
        bmp->NormalizeOrientation();
        bmp->SetColorspace( Colorspace::BT709, m_td.get() );

        if( m_clipboardClip.offset.x != 0 || m_clipboardClip.offset.y != 0 ||
            m_clipboardClip.extent.width != bmp->Width() || m_clipboardClip.extent.height != bmp->Height() )
        {
            bmp->Crop( m_clipboardClip.offset.x, m_clipboardClip.offset.y, m_clipboardClip.extent.width, m_clipboardClip.extent.height );
        }

        std::thread thread( [bmp = std::move( bmp ), fd]() {
            ZoneScoped;
            signal( SIGPIPE, SIG_IGN );
            bmp->SaveExr( fd );
            close( fd );
        } );
        thread.detach();
    }
    else if( strcmp( mimeType, "application/x-kde-suggestedfilename" ) == 0 )
    {
        CheckPanic( !m_clipboardOrigin.empty(), "Clipboard origin is empty" );
        std::thread thread( [origin = m_clipboardOrigin, fd]() {
            ZoneScoped;
            signal( SIGPIPE, SIG_IGN );
            write( fd, origin.c_str(), origin.size() );
            close( fd );
        } );
        thread.detach();
    }
    else
    {
        mclog( LogLevel::Error, "Unsupported clipboard format: %s", mimeType );
        return false;
    }

    return true;
}

void Viewport::CancelClipboard()
{
    m_clipboard.reset();
    m_clipboardAnim.reset();
    m_clipboardOrigin.clear();
}

bool Viewport::CopyToClipboard( std::shared_ptr<BitmapAnim> anim )
{
    if( !anim || anim->FrameCount() == 0 ) return false;

    m_view->lock();
    const auto clip = m_selection->GetSelection();
    m_view->unlock();

    auto cropped = CropAnimation( anim, clip );
    if( !cropped ) return false;

    m_clipboard.reset();
    m_clipboardAnim = std::move( cropped );
    const auto& frame = m_clipboardAnim->GetFrame( 0 );
    const int orientation = Orientation::Normalize( frame.bmp->Orientation() );
    m_clipboardClip = { { 0, 0 }, { Orientation::DisplayWidth( frame.bmp->Width(), frame.bmp->Height(), orientation ),
                                    Orientation::DisplayHeight( frame.bmp->Width(), frame.bmp->Height(), orientation ) } };

    static constexpr WaylandDataSource::Listener listener = {
        .OnSend = Method( SendClipboard ),
        .OnCancelled = Method( CancelClipboard )
    };

    std::vector<const char*> mime;
    if( !m_origin.empty() )
    {
        mime.emplace_back( "application/x-kde-suggestedfilename" );
        const auto dot = m_origin.find_last_of( '.' );
        m_clipboardOrigin = dot == std::string::npos ? m_origin + ".apng" : m_origin.substr( 0, dot ) + ".apng";
    }
    mime.emplace_back( "image/apng" );
    mime.emplace_back( "image/png" );
    m_window->SetClipboard( mime.data(), mime.size(), &listener, this );

    return true;
}

bool Viewport::CopyToClipboard( std::shared_ptr<ImageModel> image )
{
    if( !image )
    {
        if( m_view->IsAnimated() )
        {
            auto anim = m_view->SnapshotAnimation();
            if( anim ) return CopyToClipboard( std::move( anim ) );
        }
        image = m_view->GetImage();
    }
    if( !image ) return false;

    m_clipboardAnim.reset();
    m_clipboard = std::move( image );
    m_view->lock();
    m_clipboardClip = m_selection->GetSelection();
    m_view->unlock();

    static constexpr WaylandDataSource::Listener listener = {
        .OnSend = Method( SendClipboard ),
        .OnCancelled = Method( CancelClipboard )
    };

    std::vector<const char*> mime;
    if( !m_origin.empty() )
    {
        mime.emplace_back( "application/x-kde-suggestedfilename" );
        m_clipboardOrigin = m_origin;
    }
    if( m_clipboard->Format() == SdrFormat )
    {
        mime.emplace_back( "image/png" );
    }
    else
    {
        mime.emplace_back( "image/x-exr" );
        mime.emplace_back( "image/png" );
    }
    m_window->SetClipboard( mime.data(), mime.size(), &listener, this );

    return true;
}

void Viewport::CutSelection()
{
    {
        std::lock_guard lock( m_lock );
        if( m_isBusy ) return;
    }
    auto [image, cutGeneration] = m_view->SnapshotModel();
    if( !image ) return;

    VkRect2D sel;
    std::shared_ptr<BitmapAnim> animation;
    if( m_view->IsAnimated() ) animation = m_view->SnapshotAnimation();
    if( animation )
    {
        if( !CopyToClipboard( animation ) ) return;
        m_view->lock();
        sel = m_selection->GetSelection();
        m_view->unlock();

        auto cutAnimation = CutAnimation( animation, sel );
        if( !cutAnimation ) return;

        std::lock_guard lock( m_lock );
        if( m_isBusy ) return;
        StopAnimationTimer();
        m_currentJob = m_provider->UpdateAnimation( std::move( cutAnimation ), cutGeneration, Method( CutHandler ), this );
        SetBusy();
        WantRender();
        return;
    }
    else
    {
        if( !CopyToClipboard( image ) ) return;
        sel = m_clipboardClip;
    }

    std::shared_ptr<Bitmap> cutSdr;
    std::shared_ptr<BitmapHdr> cutHdr;
    if( image->Format() == SdrFormat )
    {
        cutSdr = image->ReadbackSdr( *m_device );
        const auto stored = DisplayRectToStored( sel, cutSdr->Orientation(), cutSdr->Width(), cutSdr->Height() );
        cutSdr->FillBlack( stored.offset.x, stored.offset.y, stored.extent.width, stored.extent.height );
    }
    else
    {
        cutHdr = image->ReadbackHdr( *m_device );
        const auto stored = DisplayRectToStored( sel, cutHdr->Orientation(), cutHdr->Width(), cutHdr->Height() );
        cutHdr->FillBlack( stored.offset.x, stored.offset.y, stored.extent.width, stored.extent.height );
    }

    std::lock_guard lock( m_lock );
    if( m_isBusy ) return;
    StopAnimationTimer();
    m_currentJob = cutSdr ? m_provider->UpdateBitmap( std::move( cutSdr ), cutGeneration, Method( CutHandler ), this ) : m_provider->UpdateBitmap( std::move( cutHdr ), cutGeneration, Method( CutHandler ), this );
    SetBusy();
    WantRender();
}

void Viewport::CutHandler( int64_t id, ImageProvider::Result result, const ImageProvider::ReturnData& data )
{
    ZoneScoped;
    uint32_t animationDelayMs = 0;
    bool animationStarted = false;
    bool applied = false;

    if( result == ImageProvider::Result::Success )
    {
        if( data.anim )
        {
            if( m_view->ReplaceAnimation( data.anim, *m_td, data.generation ) )
            {
                std::lock_guard viewLock( *m_view );
                animationDelayMs = m_view->AnimationDelayMs();
                animationStarted = true;
                applied = true;
            }
        }
        else if( data.bitmap )
        {
            m_view->SetBitmap( data.bitmap, *m_td, false, data.generation );
            applied = true;
        }
        else if( data.bitmapHdr )
        {
            m_view->SetBitmap( data.bitmapHdr, *m_td, false, data.generation );
            applied = true;
        }
    }

    if( !applied )
    {
        std::lock_guard viewLock( *m_view );
        animationDelayMs = m_view->AnimationDelayMs();
        animationStarted = animationDelayMs != 0;
    }

    m_lock.lock();
    if( m_currentJob == id )
    {
        if( animationStarted ) StartAnimationTimer( animationDelayMs );
        m_currentJob = -1;
        m_isBusy = false;
        m_window->SetCursor( WaylandCursor::Default );
        WantRender();
    }
    m_lock.unlock();
}

void Viewport::ImageHandler( int64_t id, ImageProvider::Result result, const ImageProvider::ReturnData& data )
{
    ZoneScoped;
    ZoneTextF( "id %ld, result %d", id, result );

    if( data.flags.dndFd != 0 ) m_window->FinishDnd( data.flags.dndFd - 1 );

    uint32_t animationDelayMs = 0;
    bool animationStarted = false;

    if( result == ImageProvider::Result::Success )
    {
        bool preserveView;
        {
            std::lock_guard lock( m_lock );
            StopAnimationTimer();
            preserveView = data.flags.preserveView && data.origin == m_displayedOrigin;
        }

        bool hasBitmap;
        {
            std::lock_guard viewLock( *m_view );
            hasBitmap = m_view->HasBitmap();
        }
        const bool newBitmap = !preserveView || !hasBitmap;

        uint32_t width, height;

        if( data.chunked )
        {
            m_view->SetChunked( data.chunked, data.chunkedFences, data.chunkedWidth, data.chunkedHeight, data.chunkedOrientation, newBitmap );
            width = data.chunkedWidth;
            height = data.chunkedHeight;
            m_window->EnableHdr( data.chunked->Format() == HdrFormat );
        }
        else if( data.anim )
        {
            const auto& frame = data.anim->GetFrame( 0 );
            width = frame.bmp->Width();
            height = frame.bmp->Height();

            if( m_view->SetAnimation( data.anim, *m_td, newBitmap ) )
            {
                std::lock_guard viewLock( *m_view );
                animationDelayMs = m_view->AnimationDelayMs();
                animationStarted = true;
            }
            else
            {
                m_view->SetBitmap( frame.bmp, *m_td, newBitmap );
                animationStarted = false;
            }
            m_window->EnableHdr( false );
        }
        else if( data.bitmap )
        {
            // must not lock m_view here
            m_view->SetBitmap( data.bitmap, *m_td, newBitmap );
            width = data.bitmap->Width();
            height = data.bitmap->Height();
            m_window->EnableHdr( false );
        }
        else
        {
            // must not lock m_view here
            m_view->SetBitmap( data.bitmapHdr, *m_td, newBitmap );
            width = data.bitmapHdr->Width();
            height = data.bitmapHdr->Height();
            m_window->EnableHdr( true );
        }

        m_lock.lock();
        m_displayedOrigin = data.origin;
        if( data.origin.empty() )
        {
            m_origin.clear();
        }
        else
        {
            m_origin = data.origin.substr( data.origin.find_last_of( '/' ) + 1 );
        }
        m_updateTitle = true;
        WantRender();
    }
    else
    {
        {
            std::lock_guard viewLock( *m_view );
            animationDelayMs = m_view->AnimationDelayMs();
            animationStarted = animationDelayMs != 0;
        }
        m_lock.lock();
    }

    if( m_currentJob == id )
    {
        if( animationStarted ) StartAnimationTimer( animationDelayMs );
        m_currentJob = -1;
        m_isBusy = false;
        m_window->SetCursor( WaylandCursor::Default );
        WantRender();
    }
    m_lock.unlock();
}

void Viewport::PasteClipboard()
{
    ZoneScoped;
    mclog( LogLevel::Info, "Clipboard paste" );

    std::string loadOrigin;
    if( m_clipboardOffer.contains( "text/uri-list" ) )
    {
        const auto uriList = ProcessUriList( MemoryBuffer( m_window->GetClipboard( "text/uri-list" ) ).AsString() );
        auto files = FindLoadableImages( FindValidFiles( uriList ) );
        if( !files.empty() )
        {
            if( files.size() == 1 )
            {
                LoadImage( files[0].c_str(), true );
            }
            else
            {
                SetFileList( std::move( files ), files[0] );
                LoadImage( m_fileList[m_fileIndex].c_str(), false );
            }
            return;
        }
        else if( !uriList.empty() )
        {
            loadOrigin = uriList[0];
        }
    }
    else if( m_clipboardOffer.contains( "application/x-kde-suggestedfilename" ) )
    {
        loadOrigin = MemoryBuffer( m_window->GetClipboard( "application/x-kde-suggestedfilename" ) ).AsString();
    }

    constexpr std::array acceptedMimeTypes = {
        "image/apng",
        "image/x-exr",
        "image/png"
    };

    for( auto& mimeType : acceptedMimeTypes )
    {
        if( m_clipboardOffer.contains( mimeType ) )
        {
            m_fileList.clear();
            LoadImage( m_window->GetClipboard( mimeType ), loadOrigin.c_str() );
            return;
        }
    }
}

std::vector<std::string> Viewport::ProcessUriList( std::string uriList )
{
    std::vector<std::string> ret;
    while( !uriList.empty() )
    {
        auto pos = uriList.find_first_of( "\r\n" );
        if( pos == 0 )
        {
            uriList.erase( 0, 1 );
            continue;
        }
        if( pos == std::string::npos ) pos = uriList.size();
        auto uri = uriList.substr( 0, pos );
        uriList.erase( 0, pos + 1 );
        try
        {
            UrlDecode( uri );
            ret.emplace_back( std::move( uri ) );
        }
        catch( std::invalid_argument& e )
        {
            mclog( LogLevel::Warning, "Invalid argument exception: '%s' caught when processing URI: %s", e.what(), uri.c_str() );
        }
    }
    return ret;
}

std::vector<std::string> Viewport::FindValidFiles( const std::vector<std::string>& uriList )
{
    std::vector<std::string> ret;
    for( const auto& uri : uriList )
    {
        if( uri.starts_with( "file://" ) )
        {
            auto path = uri.substr( 7 );
            struct stat st;
            if( stat( path.c_str(), &st ) == 0 && S_ISREG( st.st_mode ) ) 
            {
                if( path[0] == '~' )
                {
                    ret.emplace_back( ExpandHome( path.c_str() ) );
                }
                else
                {
                    ret.emplace_back( std::move( path ) );
                }
            }
        }
    }
    return ret;
}

std::vector<std::string> Viewport::FindLoadableImages( const std::vector<std::string>& fileList )
{
    const auto cpus = std::thread::hardware_concurrency();
    std::vector<std::vector<std::string>> tmp( cpus );
    const auto batchSize = ( fileList.size() + cpus - 1 ) / cpus;
    size_t start = 0;
    int n;
    for( n=0; n<cpus; n++ )
    {
        if( start >= fileList.size() ) break;
        tmp[n].reserve( batchSize );
        m_td->Queue( [&fileList, &tmp, n, batchSize, start]() {
            const auto end = std::min( start + batchSize, fileList.size() );
            for( size_t i = start; i < end; i++ )
            {
                auto loader = GetImageLoader( fileList[i].c_str(), ToneMap::Operator::PbrNeutral );
                if( loader || IsVectorImage( fileList[i].c_str() ) ) tmp[n].emplace_back( fileList[i] );
            }
        } );
        start += batchSize;
    }
    m_td->Sync();

    std::vector<std::string> ret;
    for( int i=0; i<n; i++ )
    {
        auto& v = tmp[i];
        ret.insert( ret.end(), v.begin(), v.end() );
    }
    return ret;
}

void Viewport::SetFileList( std::vector<std::string>&& fileList, std::string origin )
{
    m_fileList = std::move( fileList );
    auto it = std::ranges::find( m_fileList, origin );
    if( it == m_fileList.end() )
    {
        mclog( LogLevel::Warning, "Origin %s not found in file list", origin.c_str() );
        m_fileList.insert( m_fileList.begin(), std::move( origin ) );
        m_fileIndex = 0;
    }
    else
    {
        m_fileIndex = std::distance( m_fileList.begin(), it );
    }
    mclog( LogLevel::Info, "File list: %zu files, current: %zu", m_fileList.size(), m_fileIndex );
}

std::vector<std::string> Viewport::ListDirectory( const std::string& path )
{
    std::vector<std::string> ret;
    DIR* dir = opendir( path.c_str() );
    if( !dir ) return ret;

    struct dirent* entry;
    while( ( entry = readdir( dir ) ) )
    {
        if( entry->d_type == DT_REG )
        {
            ret.emplace_back( path + "/" + entry->d_name );
        }
        else if( entry->d_type == DT_LNK )
        {
            auto srcPath = path + "/" + entry->d_name;
            struct stat st;
            if( stat( srcPath.c_str(), &st ) == 0 && S_ISREG( st.st_mode ) )
            {
                ret.emplace_back( std::move( srcPath ) );
            }
        }
    }
    closedir( dir );
    std::ranges::sort( ret, NaturalLess{} );
    return ret;
}
