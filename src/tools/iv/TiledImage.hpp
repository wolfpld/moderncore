#pragma once

#include <atomic>
#include <memory>
#include <stdint.h>
#include <vector>
#include <vulkan/vulkan.h>

#include "util/NoCopy.hpp"
#include "util/RobinHood.hpp"
#include "vulkan/VlkBase.hpp"
#include "vulkan/ext/ImageModel.hpp"
#include "shader/TiledGeometry.h"

class Bitmap;
class BitmapHdr;
class BitmapHdrHalf;
class GarbageChute;
class TaskDispatch;
class VlkBuffer;
class VlkCommandBuffer;
class VlkDescriptorSetLayout;
class VlkDevice;
class VlkImage;
class VlkImageView;
class VlkPipeline;
class VlkPipelineLayout;
class VlkSampler;
class VlkShaderModule;
template<class T> struct Vector2;

class TiledImage : public VlkBase, public ImageModel
{
public:
    static constexpr float lodBias = -1.0f;

    TiledImage( VlkDevice& device, GarbageChute& garbage, const std::shared_ptr<Bitmap>& bitmap, VkFormat format, uint64_t budgetBytes, VkFormat targetFormat, TaskDispatch* td = nullptr );
    TiledImage( VlkDevice& device, GarbageChute& garbage, const std::shared_ptr<BitmapHdr>& bitmap, VkFormat format, uint64_t budgetBytes, VkFormat targetFormat, TaskDispatch* td = nullptr );
    ~TiledImage() override;
    NoCopy( TiledImage );

    [[nodiscard]] VkFormat Format() const override { return m_format; }
    std::shared_ptr<Bitmap> ReadbackSdr( VlkDevice& device ) const override;
    std::shared_ptr<BitmapHdrHalf> ReadbackHdr( VlkDevice& device ) const override;

    void Prepare( const Vector2<float>& origin, float scale, const VkExtent2D& extent );
    void Render( VlkCommandBuffer& cmdbuf, const VkExtent2D& extent, const Vector2<float>& origin, float scale, float div, bool filteredNearest, VlkSampler& samplerLinear, VlkSampler& samplerNearest );
    void FormatChange( VkFormat targetFormat );

    [[nodiscard]] uint32_t Width() const { return m_w[0]; }
    [[nodiscard]] uint32_t Height() const { return m_h[0]; }

    static constexpr uint32_t tileSize = IV_TILE_SIZE;
    static constexpr uint32_t tileHalo = IV_TILE_HALO;
    static constexpr uint32_t tilePitch = IV_TILE_PITCH;

private:
    struct Tile
    {
        std::shared_ptr<VlkImage> image;
        std::shared_ptr<VlkImageView> view;
        uint64_t lastUse = 0;
    };

    struct DrawItem
    {
        uint64_t baseKey;
        uint64_t lowerKeys[4];
        uint32_t tx;
        uint32_t ty;
        uint32_t l0Col;
        uint32_t l0Row;
    };

    [[nodiscard]] uint64_t TileKey( uint32_t level, uint32_t x, uint32_t y ) const
    {
        return ( uint64_t( level ) << 42 ) | ( uint64_t( x ) << 21 ) | uint64_t( y );
    }

    struct PackedLevel
    {
        struct Entry
        {
            std::unique_ptr<uint8_t[]> blob;
            uint32_t size = 0;
        };
        std::vector<Entry> entries;
        std::atomic<uint32_t> done { 0 };
    };

    void BuildLevels( uint32_t width, uint32_t height );
    void BuildPyramid( TaskDispatch* td );
    uint32_t BuildPyramidGpu();
    void InitPacking( TaskDispatch* td );
    void PackOneTile( uint32_t level, uint32_t idx );
    void GatherTile( uint8_t* dst, uint32_t level, uint32_t x, uint32_t y ) const;
    void CreatePipelines( VkFormat format );
    Tile& EnsureTile( uint32_t level, uint32_t x, uint32_t y );
    void UploadTile( Tile& tile, uint32_t level, uint32_t x, uint32_t y );
    void EvictTo( uint64_t target );
    Tile* FindTile( uint64_t key );

    VlkDevice& m_device;
    GarbageChute& m_garbage;

    std::shared_ptr<Bitmap> m_sdr;
    std::shared_ptr<BitmapHdrHalf> m_hdr;
    std::vector<std::unique_ptr<Bitmap>> m_sdrPyr;
    std::vector<std::unique_ptr<BitmapHdrHalf>> m_hdrPyr;

    VkFormat m_format;
    uint32_t m_bppTexture;

    std::vector<uint32_t> m_w;
    std::vector<uint32_t> m_h;
    std::vector<uint32_t> m_tilesX;
    std::vector<uint32_t> m_tilesY;
    std::vector<uint8_t> m_scratch;
    std::vector<uint8_t> m_scratchX;
    uint32_t m_levels = 0;

    std::vector<std::unique_ptr<PackedLevel>> m_packed;
    std::atomic<uint32_t> m_packPending { 0 };
    std::atomic<uint32_t> m_gatherGuard { 0 };
    std::atomic<uint32_t> m_levelsPacked { 0 };

    uint64_t m_budget = 0;
    uint64_t m_resident = 0;
    uint64_t m_frame = 0;

    unordered_flat_map<uint64_t, Tile> m_tiles;
    std::vector<DrawItem> m_draws;
    uint32_t m_baseLevel = 0;
    float m_mix = 0.0f;

    std::unique_ptr<VlkShaderModule> m_vsModule;
    std::unique_ptr<VlkShaderModule> m_fsModule;
    std::unique_ptr<VlkDescriptorSetLayout> m_drawSetLayout;
    std::unique_ptr<VlkPipelineLayout> m_drawPipelineLayout;
    std::unique_ptr<VlkPipeline> m_drawPipeline;

    std::shared_ptr<VlkBuffer> m_vertexBuffer;
    std::shared_ptr<VlkBuffer> m_indexBuffer;
};
