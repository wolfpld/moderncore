#pragma once

#include <functional>

#include <array>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>
#include <vulkan/vulkan.h>

#include "util/Vector2.hpp"

class Bitmap;
class BitmapAnim;
class BitmapHdr;
class GarbageChute;
class ImageModel;
class MipGen;
class Selection;
class TaskDispatch;
class Texture;
class TiledImage;
class VlkBuffer;
class VlkCommandBuffer;
class VlkDescriptorSetLayout;
class VlkDevice;
class VlkFence;
class TextureChunkSink;
class VlkPipeline;
class VlkPipelineLayout;
class VlkSampler;
class VlkShader;

// Must be externally synchronized.
class ImageView
{
    struct Vertex;

    enum class FitMode
    {
        None,
        TooSmall,
        Always
    };

public:
    ImageView( GarbageChute& garbage, std::shared_ptr<VlkDevice> device, VkFormat format, const VkExtent2D& extent, float scale, Selection& selection );
    ~ImageView();

    void Render( VlkCommandBuffer& cmdbuf, const VkExtent2D& extent );
    void PrepareRender( const VkExtent2D& extent );
    void Resize( const VkExtent2D& extent );

    std::shared_ptr<ImageModel> SetBitmap( const std::shared_ptr<Bitmap>& bitmap, TaskDispatch& td, bool newBitmap, uint64_t expectedGeneration = anyGeneration );      // call with no lock
    std::shared_ptr<ImageModel> SetBitmap( const std::shared_ptr<BitmapHdr>& bitmap, TaskDispatch& td, bool newBitmap, uint64_t expectedGeneration = anyGeneration );   // call with no lock
    std::shared_ptr<ImageModel> SetAnimation( std::shared_ptr<BitmapAnim> anim, TaskDispatch& td, bool newBitmap = true );                      // call with no lock
    std::shared_ptr<ImageModel> ReplaceAnimation( std::shared_ptr<BitmapAnim> anim, TaskDispatch& td, uint64_t expectedGeneration = anyGeneration ); // call with no lock
    bool AdvanceAnimation();                                                                                            // call with lock
    [[nodiscard]] uint32_t AnimationDelayMs() const;                                                                    // call with lock
    void SetTexture( std::shared_ptr<Texture> texture, uint32_t width, uint32_t height, int orientation, bool newBitmap ); // call with no lock
    std::shared_ptr<ImageModel> SetChunked( std::shared_ptr<Texture> texture, std::vector<std::shared_ptr<VlkFence>> fences, uint32_t width, uint32_t height, int orientation, bool newBitmap = true );

    [[nodiscard]] std::function<std::unique_ptr<TextureChunkSink>()> ChunkSinkFactory();
    std::shared_ptr<ImageModel> GetImage();
    [[nodiscard]] bool IsAnimated() { std::lock_guard lock( m_lock ); return m_anim != nullptr; }
    std::shared_ptr<BitmapAnim> SnapshotAnimation();
    std::pair<std::shared_ptr<ImageModel>, uint64_t> SnapshotModel();
    [[nodiscard]] VkFormat RenderFormat() { std::lock_guard lock( m_lock ); return m_renderFormat; }

    static constexpr uint64_t anyGeneration = ~0ull;
    [[nodiscard]] uint64_t ModelGeneration() { std::lock_guard lock( m_lock ); return m_generation; }

    void SetScale( float scale, const VkExtent2D& extent );
    void FormatChange( VkFormat format );

    void FitToExtent( const VkExtent2D& extent );
    void FitToWindow( const VkExtent2D& extent );
    void FitPixelPerfect( const VkExtent2D& extent, uint32_t zoom, const Vector2<float>* focus = nullptr );

    void Pan( const Vector2<float>& delta );
    void Zoom( const Vector2<float>& focus, float factor );

    [[nodiscard]] bool HasBitmap() const { return m_texture != nullptr || m_tiled != nullptr || m_anim != nullptr; };
    [[nodiscard]] const VkExtent2D& GetBitmapExtent() const { return m_bitmapExtent; }
    [[nodiscard]] float GetImgScale() const { return m_imgScale; }
    [[nodiscard]] const Vector2<float>& GetImgOrigin() const { return m_imgOrigin; }

    void lock() { m_lock.lock(); }
    void unlock() { m_lock.unlock(); }
    [[nodiscard]] bool try_lock() { return m_lock.try_lock(); }

private:
    void CreatePipeline( VkFormat format );

    void Cleanup();
    [[nodiscard]] std::array<Vertex, 4> SetupVertexBuffer() const;
    void UpdateVertexBuffer();

    void ClampImagePosition();
    void SetImgScale( float scale );

    [[nodiscard]] uint64_t TileBudget() const;

    struct AnimationFrame
    {
        std::shared_ptr<Texture> texture;
        uint32_t delayUs;
    };

    struct AnimationState
    {
        std::vector<AnimationFrame> frames;
        uint32_t current = 0;
    };

    std::shared_ptr<AnimationState> BuildAnimation( const BitmapAnim& anim, TaskDispatch& td, uint32_t width, uint32_t height );

    GarbageChute& m_garbage;
    std::shared_ptr<VlkDevice> m_device;
    std::unique_ptr<MipGen> m_mipGen;
    bool m_forceTiled;
    VkFormat m_renderFormat;

    std::shared_ptr<VlkShader> m_shaderMin[2];
    std::shared_ptr<VlkShader> m_shaderExact[2];
    std::shared_ptr<VlkShader> m_shaderNearest[2];
    std::shared_ptr<VlkDescriptorSetLayout> m_setLayout;
    std::shared_ptr<VlkPipelineLayout> m_pipelineLayout;
    std::shared_ptr<VlkPipeline> m_pipelineMin;
    std::shared_ptr<VlkPipeline> m_pipelineExact;
    std::shared_ptr<VlkPipeline> m_pipelineNearest;
    std::shared_ptr<VlkBuffer> m_vertexBuffer;
    std::shared_ptr<VlkBuffer> m_indexBuffer;
    std::shared_ptr<Texture> m_texture;
    std::shared_ptr<TiledImage> m_tiled;
    std::shared_ptr<AnimationState> m_anim;
    std::shared_ptr<VlkSampler> m_samplerLinear;
    std::shared_ptr<VlkSampler> m_samplerNearest;

    VkExtent2D m_extent;
    VkExtent2D m_bitmapExtent;
    int m_orientation = 1;

    Vector2<float> m_imgOrigin;
    float m_imgScale;
    bool m_filteredNearest;

    Selection& m_selection;

    VkDescriptorImageInfo m_imageInfo;
    VkWriteDescriptorSet m_descWrite;

    float m_div;
    float m_scale;
    FitMode m_fitMode;

    std::mutex m_lock;
    uint64_t m_generation = 0;
};
