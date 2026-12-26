#pragma once

#include <memory>
#include <mutex>
#include <stdint.h>
#include <string>
#include <vector>
#include <vulkan/vulkan.h>

#include "ImageProvider.hpp"
#include "util/RobinHood.hpp"
#include "util/Vector2.hpp"

class Background;
class BitmapAnim;
class BusyIndicator;
class DataBuffer;
class ImageView;
class Selection;
class TaskDispatch;
class ImageModel;
class VlkDevice;
class VlkInstance;
class WaylandDisplay;
class WaylandTimer;
enum class WaylandKeyState;
struct WaylandScroll;
class WaylandWindow;

class Viewport
{
public:
    Viewport( WaylandDisplay& display, VlkInstance& vkInstance, int gpu, bool hdr );
    ~Viewport();

    void LoadImage( const char* path, bool scanDirectory, bool preserveView = false );
    void LoadImage( int fd, const char* origin, int dndFd = 0 );

    void LoadImage( const std::vector<std::string>& paths );

private:
    void SetBusy();
    void Update( float delta );

    void StartAnimationTimer( uint32_t delayMs );
    void StopAnimationTimer();
    void AnimationTimerFired( uint64_t token );

    void WantRender();

    void Close();
    bool Render();
    void Scale( uint32_t width, uint32_t height, uint32_t scale );
    void Resize( uint32_t width, uint32_t height );
    void FormatChange( VkFormat format );
    void Clipboard( const unordered_flat_set<std::string>& mimeTypes );
    void Drag( const unordered_flat_set<std::string>& mimeTypes );
    void Drop( int fd, const char* mime );
    void KeyEvent( uint32_t key, int mods, WaylandKeyState state );
    void MouseEnter( float x, float y );
    void MouseLeave();
    void MouseMove( float x, float y );
    void MouseButton( uint32_t button, bool pressed );
    void Scroll( const WaylandScroll& scroll );

    void KeyDown( uint32_t key, int mods );
    void KeyUp( uint32_t key, int mods );
    void KeyRepeat( uint32_t key, int mods );

    void NextImage();
    void PrevImage();

    void SetMousePointer();

    bool SendClipboard( const char* mimeType, int32_t fd );
    void CancelClipboard();

    bool CopyToClipboard( std::shared_ptr<ImageModel> image = nullptr );
    bool CopyToClipboard( std::shared_ptr<BitmapAnim> anim );
    void CutSelection();

    void ImageHandler( int64_t id, ImageProvider::Result result, const ImageProvider::ReturnData& data );
    void CutHandler( int64_t id, ImageProvider::Result result, const ImageProvider::ReturnData& data );

    void PasteClipboard();
    [[nodiscard]] std::vector<std::string> ProcessUriList( std::string uriList );
    [[nodiscard]] std::vector<std::string> FindValidFiles( const std::vector<std::string>& uriList );
    [[nodiscard]] std::vector<std::string> FindLoadableImages( const std::vector<std::string>& fileList );
    [[nodiscard]] std::vector<std::string> ListDirectory( const std::string& path );

    void SetFileList( std::vector<std::string>&& fileList, std::string origin );

    WaylandDisplay& m_display;
    VlkInstance& m_vkInstance;

    std::unique_ptr<TaskDispatch> m_td;

    std::shared_ptr<WaylandWindow> m_window;
    std::shared_ptr<VlkDevice> m_device;

    std::shared_ptr<Background> m_background;
    std::shared_ptr<BusyIndicator> m_busyIndicator;
    std::shared_ptr<Selection> m_selection;

    std::shared_ptr<ImageProvider> m_provider;
    std::shared_ptr<ImageView> m_view;
    std::unique_ptr<WaylandTimer> m_animTimer;
    uint64_t m_animToken = 0;

    std::shared_ptr<ImageModel> m_clipboard;
    std::shared_ptr<BitmapAnim> m_clipboardAnim;
    std::string m_clipboardOrigin;
    VkRect2D m_clipboardClip;

    uint64_t m_lastTime = 0;
    bool m_render = true;

    unordered_flat_set<std::string> m_clipboardOffer;

    std::vector<std::string> m_fileList;
    size_t m_fileIndex = 0;

    std::recursive_mutex m_lock;
    bool m_isBusy = false;
    int m_currentJob = -1;

    Vector2<float> m_mousePos;
    bool m_mouseFocus = false;
    bool m_imageDrag = false;
    bool m_selectionDrag = false;

    bool m_updateTitle = false;
    std::string m_origin;
    std::string m_displayedOrigin;
    std::string m_loadOrigin;
    float m_viewScale;

    bool m_hdr;
    bool m_nfdInit;
};
