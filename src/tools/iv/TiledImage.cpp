#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <cstdlib>
#include <thread>
#include <string.h>

#include "TiledImage.hpp"

#include "Orientation.hpp"
#include "vulkan/ext/ImageSync.hpp"
#include "PyramidBuilder.hpp"
#include "TilePack.hpp"
#include "shader/TiledFrag.hpp"
#include "shader/TiledPqFrag.hpp"
#include "shader/TiledVert.hpp"
#include "util/Bitmap.hpp"
#include "util/BitmapHdr.hpp"
#include "util/EmbedData.hpp"
#include "util/TaskDispatch.hpp"
#include "util/Logs.hpp"
#include "util/Panic.hpp"
#include "util/Vector2.hpp"
#include "vulkan/VlkBuffer.hpp"
#include "vulkan/VlkCommandBuffer.hpp"
#include "vulkan/VlkDescriptorSetLayout.hpp"
#include "vulkan/VlkDevice.hpp"
#include "vulkan/VlkFence.hpp"
#include "vulkan/VlkGarbage.hpp"
#include "vulkan/VlkImage.hpp"
#include "vulkan/VlkImageView.hpp"
#include "vulkan/VlkPipeline.hpp"
#include "vulkan/VlkPipelineLayout.hpp"
#include "vulkan/VlkSampler.hpp"
#include "vulkan/VlkSemaphore.hpp"
#include "vulkan/VlkStagingRing.hpp"
#include "vulkan/VlkShaderModule.hpp"
#include "vulkan/ext/GarbageChute.hpp"

namespace
{
// Push constant layouts mirror the offsets in Tiled.vert and Tiled.frag/TiledPq.frag.
// VsPush is padded to 48 bytes so FsPush stays 8-byte aligned.
struct VsPush
{
    float screenX;
    float screenY;
    float sx0;
    float sy0;
    float sx1;
    float sy1;
    float uv0x;
    float uv0y;
    float uv1x;
    float uv1y;
    uint32_t orientation;
    uint32_t pad;
};

struct FsPush
{
    float div;
    float mixF;
    uint32_t mode;
    float pad;
    float ratioX;
    float ratioY;
    float baseTileX;
    float baseTileY;
    float l0X;
    float l0Y;
    float lThX;
    float lThY;
};

[[nodiscard]] uint32_t DivCeil( uint32_t value, uint32_t divisor )
{
    return ( value + divisor - 1 ) / divisor;
}

[[nodiscard]] float MixEdge( float a, float b, float n )
{
    return float( double( a ) + ( double( b ) - double( a ) ) * double( n ) );
}
}

TiledImage::TiledImage( VlkDevice& device, GarbageChute& garbage, const std::shared_ptr<Bitmap>& bitmap, VkFormat format, uint64_t budgetBytes, VkFormat targetFormat, TaskDispatch* td )
    : m_device( device )
    , m_garbage( garbage )
    , m_sdr( bitmap )
    , m_format( format )
    , m_bppTexture( 4 )
    , m_orientation( Orientation::Normalize( bitmap->Orientation() ) )
    , m_budget( budgetBytes )
{
    CheckPanic( format == VK_FORMAT_R8G8B8A8_SRGB || format == VK_FORMAT_R8G8B8A8_UNORM, "Unexpected SDR tiled format" );
    BuildLevels( bitmap->Width(), bitmap->Height() );
    BuildPyramid( td );
    InitPacking( td );
    CreatePipelines( targetFormat );
    mclog( LogLevel::Debug, "TiledImage SDR: %ux%u, %u levels", m_w[0], m_h[0], m_levels );
}

TiledImage::TiledImage( VlkDevice& device, GarbageChute& garbage, const std::shared_ptr<BitmapHdr>& bitmap, VkFormat format, uint64_t budgetBytes, VkFormat targetFormat, TaskDispatch* td )
    : m_device( device )
    , m_garbage( garbage )
    , m_hdr( bitmap )
    , m_format( format )
    , m_bppTexture( 8 )
    , m_orientation( Orientation::Normalize( bitmap->Orientation() ) )
    , m_budget( budgetBytes )
{
    CheckPanic( format == VK_FORMAT_R16G16B16A16_SFLOAT, "Unexpected HDR tiled format" );
    BuildLevels( bitmap->Width(), bitmap->Height() );
    BuildPyramid( td );
    InitPacking( td );
    CreatePipelines( targetFormat );
    mclog( LogLevel::Debug, "TiledImage HDR: %ux%u, %u levels", m_w[0], m_h[0], m_levels );
}

TiledImage::~TiledImage()
{
    while( m_packPending.load( std::memory_order_acquire ) != 0 ) std::this_thread::yield();

    for( auto& [key, tile] : m_tiles )
    {
        m_garbage.Recycle( { std::move( tile.view ), std::move( tile.image ) } );
    }
    m_tiles.clear();

    m_garbage.Recycle( {
        std::move( m_drawPipeline ),
        std::move( m_drawPipelineLayout ),
        std::move( m_drawSetLayout ),
        std::move( m_vsModule ),
        std::move( m_fsModule ),
        std::move( m_vertexBuffer ),
        std::move( m_indexBuffer ),
    } );
}

void TiledImage::BuildLevels( uint32_t width, uint32_t height )
{
    while( true )
    {
        m_w.push_back( width );
        m_h.push_back( height );
        m_tilesX.push_back( DivCeil( width, tileSize ) );
        m_tilesY.push_back( DivCeil( height, tileSize ) );
        if( width == 1 && height == 1 ) break;
        width = std::max( 1u, width / 2 );
        height = std::max( 1u, height / 2 );
    }
    m_levels = uint32_t( m_w.size() );
}

void TiledImage::BuildPyramid( TaskDispatch* td )
{
    if( m_sdr ) m_sdrPyr.resize( m_levels );
    else m_hdrPyr.resize( m_levels );

    const uint32_t first = BuildPyramidGpu();

    if( m_sdr )
    {
        const Bitmap* prev = first == 1 ? m_sdr.get() : m_sdrPyr[first - 1].get();
        for( uint32_t l = first; l < m_levels; l++ )
        {
            m_sdrPyr[l] = prev->ResizeNew( m_w[l], m_h[l], td );
            prev = m_sdrPyr[l].get();
        }
    }
    else
    {
        const BitmapHdr* prev = first == 1 ? m_hdr.get() : m_hdrPyr[first - 1].get();
        for( uint32_t l = first; l < m_levels; l++ )
        {
            m_hdrPyr[l] = prev->ResizeNew( m_w[l], m_h[l], td );
            prev = m_hdrPyr[l].get();
        }
    }
}

uint32_t TiledImage::BuildPyramidGpu()
{
    const char* mode = getenv( "IV_PYRAMID" );
    if( mode && strcmp( mode, "cpu" ) == 0 ) return 1;
    const bool force = mode && strcmp( mode, "gpu" ) == 0;
    if( !force && m_device.GetPhysicalDevice()->Properties().deviceType != VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU )
    {
        return 1;
    }

    auto builder = PyramidBuilder::Create( m_device, m_format );
    if( !builder ) return 1;

    auto planePtr = [this]( uint32_t level ) -> uint8_t*
    {
        if( level == 0 ) return m_sdr ? m_sdr->Data() : reinterpret_cast<uint8_t*>( m_hdr->Data() );
        return m_sdr ? m_sdrPyr[level]->Data() : reinterpret_cast<uint8_t*>( m_hdrPyr[level]->Data() );
    };

    uint32_t t = 0;
    while( t + 1 < m_levels )
    {
        const uint32_t n = std::min( { builder->LevelsPerPass(), m_levels - t - 1, uint32_t( 2 ) } );
        uint8_t* dstPlanes[2];
        uint32_t dstW[2];
        uint32_t dstH[2];
        for( uint32_t l = 1; l <= n; l++ )
        {
            if( m_sdr ) m_sdrPyr[t + l] = std::make_unique<Bitmap>( m_w[t + l], m_h[t + l] );
            else m_hdrPyr[t + l] = std::make_unique<BitmapHdr>( m_w[t + l], m_h[t + l], m_hdr->GetColorspace() );
            dstPlanes[l - 1] = planePtr( t + l );
            dstW[l - 1] = m_w[t + l];
            dstH[l - 1] = m_h[t + l];
        }
        if( !builder->BuildChain( planePtr( t ), m_w[t], m_h[t], dstPlanes, dstW, dstH, n ) )
        {
            return t + 1;
        }
        t += n;
    }
    mclog( LogLevel::Info, "TiledImage pyramid: GPU chain, %u levels", m_levels - 1 );
    return m_levels;
}

void TiledImage::InitPacking( TaskDispatch* td )
{
    const char* env = getenv( "IV_LZ4_TILES" );
    if( ( env && strcmp( env, "0" ) == 0 ) || m_levels < 2 ) return;

    m_packed.resize( m_levels );
    for( uint32_t l = 1; l < m_levels; l++ )
    {
        auto pl = std::make_unique<PackedLevel>();
        pl->entries.resize( m_tilesX[l] * m_tilesY[l] );
        m_packed[l] = std::move( pl );
    }

    if( !td || td->NumWorkers() == 0 )
    {
        for( uint32_t l = 1; l < m_levels; l++ )
        {
            for( uint32_t i = 0; i < m_packed[l]->entries.size(); i++ )
            {
                m_packPending.fetch_add( 1, std::memory_order_relaxed );
                PackOneTile( l, i );
            }
        }
        return;
    }
    for( uint32_t l = 1; l < m_levels; l++ )
    {
        for( uint32_t i = 0; i < m_packed[l]->entries.size(); i++ )
        {
            m_packPending.fetch_add( 1, std::memory_order_relaxed );
            td->Queue( [this,l,i] { PackOneTile( l, i ); } );
        }
    }
}

void TiledImage::PackOneTile( uint32_t level, uint32_t idx )
{
    const uint32_t tileBytes = tilePitch * tilePitch * m_bppTexture;
    auto tmp = std::make_unique_for_overwrite<uint8_t[]>( tileBytes );
    GatherTile( tmp.get(), level, idx % m_tilesX[level], idx / m_tilesX[level] );

    const uint32_t cap = TilePack::PackBound( tilePitch, m_bppTexture );
    auto scratch = std::make_unique_for_overwrite<uint8_t[]>( cap );
    const uint32_t size = TilePack::Pack( tmp.get(), tilePitch, m_bppTexture, scratch.get(), cap );

    auto buf = std::make_unique_for_overwrite<uint8_t[]>( size );
    memcpy( buf.get(), scratch.get(), size );

    PackedLevel& pl = *m_packed[level];
    pl.entries[idx].blob = std::move( buf );
    pl.entries[idx].size = size;

    const uint32_t doneNow = pl.done.fetch_add( 1, std::memory_order_seq_cst ) + 1;
    if( doneNow == m_tilesX[level] * m_tilesY[level] )
    {
        while( m_gatherGuard.load( std::memory_order_seq_cst ) != 0 ) std::this_thread::yield();
        if( m_sdr ) m_sdrPyr[level].reset();
        else m_hdrPyr[level].reset();

        if( m_levelsPacked.fetch_add( 1, std::memory_order_acq_rel ) == m_levels - 2 )
        {
            uint64_t planeBytes = 0, blobBytes = 0;
            for( uint32_t l = 1; l < m_levels; l++ )
            {
                planeBytes += uint64_t( m_w[l] ) * m_h[l] * m_bppTexture;
                for( const auto& e : m_packed[l]->entries ) blobBytes += e.size;
            }
            mclog( LogLevel::Info, "TiledImage packed: %zu MB -> %zu MB", size_t( planeBytes >> 20 ), size_t( blobBytes >> 20 ) );
        }
    }
    m_packPending.fetch_sub( 1, std::memory_order_release );
}

void TiledImage::CreatePipelines( VkFormat format )
{
    Unembed( TiledVert );

    const bool pq = format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 || format == VK_FORMAT_A2R10G10B10_UNORM_PACK32;
    Unembed( TiledFrag );
    Unembed( TiledPqFrag );
    m_vsModule = std::make_unique<VlkShaderModule>( m_device, *TiledVert );
    m_fsModule = std::make_unique<VlkShaderModule>( m_device, pq ? *TiledPqFrag : *TiledFrag );

    const std::array<VkDescriptorSetLayoutBinding, 2> drawBindings = { {
        { .binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT },
        { .binding = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 4, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT },
    } };
    const VkDescriptorSetLayoutCreateInfo drawSetInfo = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
        .bindingCount = uint32_t( drawBindings.size() ),
        .pBindings = drawBindings.data()
    };
    m_drawSetLayout = std::make_unique<VlkDescriptorSetLayout>( m_device, drawSetInfo );

    const std::array<VkDescriptorSetLayout, 1> drawSets = { *m_drawSetLayout };
    const std::array<VkPushConstantRange, 2> drawPushRanges = { {
        { .stageFlags = VK_SHADER_STAGE_VERTEX_BIT, .offset = 0, .size = sizeof( VsPush ) },
        { .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT, .offset = sizeof( VsPush ), .size = sizeof( FsPush ) },
    } };
    const VkPipelineLayoutCreateInfo drawLayoutInfo = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = uint32_t( drawSets.size() ),
        .pSetLayouts = drawSets.data(),
        .pushConstantRangeCount = uint32_t( drawPushRanges.size() ),
        .pPushConstantRanges = drawPushRanges.data()
    };
    m_drawPipelineLayout = std::make_unique<VlkPipelineLayout>( m_device, drawLayoutInfo );

    static constexpr VkVertexInputBindingDescription vertexBinding = {
        .binding = 0,
        .stride = 8,
        .inputRate = VK_VERTEX_INPUT_RATE_VERTEX
    };
    static constexpr std::array vertexAttributes = {
        VkVertexInputAttributeDescription { 0, 0, VK_FORMAT_R32G32_SFLOAT, 0 },
    };
    constexpr VkPipelineVertexInputStateCreateInfo vertexInputInfo = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 1,
        .pVertexBindingDescriptions = &vertexBinding,
        .vertexAttributeDescriptionCount = uint32_t( vertexAttributes.size() ),
        .pVertexAttributeDescriptions = vertexAttributes.data()
    };
    constexpr VkPipelineInputAssemblyStateCreateInfo inputAssembly = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST
    };
    constexpr VkPipelineViewportStateCreateInfo viewportState = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1,
        .scissorCount = 1
    };
    constexpr VkPipelineRasterizationStateCreateInfo rasterizer = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL,
        .lineWidth = 1.0f
    };
    constexpr VkPipelineMultisampleStateCreateInfo multisampling = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT
    };
    static constexpr VkPipelineColorBlendAttachmentState colorBlendAttachment = {
        .blendEnable = VK_TRUE,
        .srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA,
        .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .colorBlendOp = VK_BLEND_OP_ADD,
        .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
        .dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO,
        .alphaBlendOp = VK_BLEND_OP_ADD,
        .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT
    };
    constexpr VkPipelineColorBlendStateCreateInfo colorBlending = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1,
        .pAttachments = &colorBlendAttachment
    };
    const std::array colorAttachmentFormats = { format };
    const VkPipelineRenderingCreateInfo rendering = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
        .colorAttachmentCount = colorAttachmentFormats.size(),
        .pColorAttachmentFormats = colorAttachmentFormats.data()
    };
    static constexpr std::array dynamicStateList = {
        VK_DYNAMIC_STATE_VIEWPORT,
        VK_DYNAMIC_STATE_SCISSOR
    };
    constexpr VkPipelineDynamicStateCreateInfo dynamicState = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = uint32_t( dynamicStateList.size() ),
        .pDynamicStates = dynamicStateList.data()
    };

    const std::array stages = {
        VkPipelineShaderStageCreateInfo {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_VERTEX_BIT,
            .module = *m_vsModule,
            .pName = "main"
        },
        VkPipelineShaderStageCreateInfo {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
            .module = *m_fsModule,
            .pName = "main"
        },
    };

    if( !m_vertexBuffer )
    {
        static constexpr float quadData[] = {
            0, 0,
            1, 0,
            1, 1,
            0, 1,
        };
        constexpr VkBufferCreateInfo vinfo = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .size = sizeof( quadData ),
            .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE
        };
        m_vertexBuffer = std::make_shared<VlkBuffer>( m_device, vinfo, VlkBuffer::PreferDevice | VlkBuffer::WillWrite );
        memcpy( m_vertexBuffer->Ptr(), quadData, sizeof( quadData ) );
        m_vertexBuffer->Flush();

        constexpr uint16_t idata[] = { 0, 1, 2, 2, 3, 0 };
        constexpr VkBufferCreateInfo iinfo = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .size = sizeof( idata ),
            .usage = VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE
        };
        m_indexBuffer = std::make_shared<VlkBuffer>( m_device, iinfo, VlkBuffer::PreferDevice | VlkBuffer::WillWrite );
        memcpy( m_indexBuffer->Ptr(), idata, sizeof( idata ) );
        m_indexBuffer->Flush();
    }

    const VkGraphicsPipelineCreateInfo pipelineInfo = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = &rendering,
        .stageCount = uint32_t( stages.size() ),
        .pStages = stages.data(),
        .pVertexInputState = &vertexInputInfo,
        .pInputAssemblyState = &inputAssembly,
        .pViewportState = &viewportState,
        .pRasterizationState = &rasterizer,
        .pMultisampleState = &multisampling,
        .pColorBlendState = &colorBlending,
        .pDynamicState = &dynamicState,
        .layout = *m_drawPipelineLayout,
    };
    m_drawPipeline = std::make_unique<VlkPipeline>( m_device, pipelineInfo );
}

void TiledImage::FormatChange( VkFormat targetFormat )
{
    m_garbage.Recycle( {
        std::move( m_drawPipeline ),
        std::move( m_drawPipelineLayout ),
        std::move( m_drawSetLayout ),
        std::move( m_vsModule ),
        std::move( m_fsModule ),
    } );
    CreatePipelines( targetFormat );
}

TiledImage::Tile& TiledImage::EnsureTile( uint32_t level, uint32_t x, uint32_t y )
{
    const uint64_t key = TileKey( level, x, y );
    auto it = m_tiles.find( key );
    if( it != m_tiles.end() ) return it->second;

    const uint64_t tileBytes = uint64_t( tilePitch ) * tilePitch * m_bppTexture;
    EvictTo( m_budget > tileBytes ? m_budget - tileBytes : 0 );

    Tile tile = { .lastUse = m_frame - 1 };
    m_resident += tileBytes;

    std::vector<uint32_t> tileFamilies;
    for( QueueType qt : { QueueType::Transfer, QueueType::Graphic } )
    {
        const uint32_t idx = uint32_t( m_device.GetQueueInfo( qt ).idx );
        if( std::find( tileFamilies.begin(), tileFamilies.end(), idx ) == tileFamilies.end() )
        {
            tileFamilies.push_back( idx );
        }
    }

    const VkImageCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = m_format,
        .extent = { tilePitch, tilePitch, 1 },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VkImageUsageFlags( VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT ),
        .sharingMode = tileFamilies.size() > 1 ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = tileFamilies.size() > 1 ? uint32_t( tileFamilies.size() ) : 0,
        .pQueueFamilyIndices = tileFamilies.size() > 1 ? tileFamilies.data() : nullptr,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED
    };

    tile.image = std::make_shared<VlkImage>( m_device, info );
    UploadTile( tile, level, x, y );

    const VkImageViewCreateInfo viewInfo = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = *tile.image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = m_format,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 }
    };
    tile.view = std::make_unique<VlkImageView>( m_device, viewInfo );

    return m_tiles.insert( { key, std::move( tile ) } ).first->second;
}

void TiledImage::GatherTile( uint8_t* dst, uint32_t level, uint32_t x, uint32_t y ) const
{
    const uint32_t lw = m_w[level];
    const uint32_t lh = m_h[level];
    const uint32_t x0 = x * tileSize;
    const uint32_t y0 = y * tileSize;
    const uint32_t cw = std::min( tileSize, lw - x0 );

    const uint32_t rowBytes = tilePitch * m_bppTexture;
    const uint8_t* srcBase;
    if( level == 0 )
    {
        srcBase = m_sdr ? m_sdr->Data() : reinterpret_cast<const uint8_t*>( m_hdr->Data() );
    }
    else
    {
        srcBase = m_sdr ? m_sdrPyr[level]->Data() : reinterpret_cast<const uint8_t*>( m_hdrPyr[level]->Data() );
    }
    const uint64_t srcStride = uint64_t( lw ) * m_bppTexture;

    const uint32_t srcStartX = std::min( x0, tileHalo ) == tileHalo ? x0 - tileHalo : 0;
    const uint32_t srcEndX = std::min( x0 + cw + tileHalo, lw );
    const uint32_t srcW = srcEndX - srcStartX;
    const uint32_t padL = tileHalo - ( x0 - srcStartX );
    const uint32_t padR = tilePitch - padL - srcW;

    for( uint32_t tv = 0; tv < tilePitch; tv++ )
    {
        const uint32_t sy = std::min( std::max( int32_t( y0 ) + int32_t( tv ) - int32_t( tileHalo ), 0 ), int32_t( lh ) - 1 );
        const uint8_t* srcRow = srcBase + size_t( sy ) * srcStride + size_t( srcStartX ) * m_bppTexture;
        uint8_t* row = dst + size_t( tv ) * rowBytes;
        for( uint32_t i = 0; i < padL; i++ ) memcpy( row + size_t( i ) * m_bppTexture, srcRow, m_bppTexture );
        memcpy( row + size_t( padL ) * m_bppTexture, srcRow, size_t( srcW ) * m_bppTexture );
        for( uint32_t i = 0; i < padR; i++ )
        {
            memcpy( row + size_t( padL + srcW + i ) * m_bppTexture, srcRow + size_t( srcW - 1 ) * m_bppTexture, m_bppTexture );
        }
    }
}

void TiledImage::UploadTile( Tile& tile, uint32_t level, uint32_t x, uint32_t y )
{
    const uint64_t tileBytes = uint64_t( tilePitch ) * tilePitch * m_bppTexture;
    m_scratch.resize( tileBytes );

    PackedLevel* pl = level > 0 && level < m_packed.size() ? m_packed[level].get() : nullptr;
    m_gatherGuard.fetch_add( 1, std::memory_order_seq_cst );
    if( pl && pl->done.load( std::memory_order_seq_cst ) == m_tilesX[level] * m_tilesY[level] )
    {
        m_gatherGuard.fetch_sub( 1, std::memory_order_seq_cst );
        const PackedLevel::Entry& e = pl->entries[y * m_tilesX[level] + x];
        uint8_t* temp = m_scratch.data();
        if( m_bppTexture == 8 )
        {
            m_scratchX.resize( tileBytes );
            temp = m_scratchX.data();
        }
        TilePack::Unpack( e.blob.get(), e.size, m_scratch.data(), temp, tilePitch, m_bppTexture );
    }
    else
    {
        GatherTile( m_scratch.data(), level, x, y );
        m_gatherGuard.fetch_sub( 1, std::memory_order_seq_cst );
    }

    auto& ring = m_device.GetStagingRing();
    VkImage image = *tile.image;
    ring.Level( image, 0, tilePitch, tilePitch, m_bppTexture, m_scratch.data(),
        [image]( VkCommandBuffer cmdBuf ) {
            ImageSync::Barrier( cmdBuf, image, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, VK_ACCESS_2_NONE, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, 0, 1 );
        } );

    const bool crossFamily = uint32_t( m_device.GetQueueInfo( QueueType::Graphic ).idx ) != uint32_t( m_device.GetQueueInfo( QueueType::Transfer ).idx );

    if( !crossFamily )
    {
        auto cmd = std::make_shared<VlkCommandBuffer>( *m_device.GetCommandPool( QueueType::Transfer ) );
        cmd->Begin( VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT );
        ImageSync::Barrier( *cmd, image, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, 0, 1 );
        cmd->End();
        auto fence = m_device.AcquireFence();
        m_device.Submit( *cmd, QueueType::Transfer, *fence );
        m_device.GetGarbage()->Recycle( fence, std::move( cmd ) );
        return;
    }

    auto cmdTx = std::make_shared<VlkCommandBuffer>( *m_device.GetCommandPool( QueueType::Transfer ) );
    cmdTx->Begin( VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT );
    ImageSync::Barrier( *cmdTx, image, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, VK_ACCESS_2_NONE, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, 0, 1 );
    cmdTx->End();

    auto semTx = std::make_shared<VlkSemaphore>( m_device );
    m_device.Submit( *cmdTx, QueueType::Transfer, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_PIPELINE_STAGE_2_NONE, *semTx, VK_PIPELINE_STAGE_2_TRANSFER_BIT );

    auto cmdGfx = std::make_shared<VlkCommandBuffer>( *m_device.GetCommandPool( QueueType::Graphic ) );
    cmdGfx->Begin( VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT );
    ImageSync::Barrier( *cmdGfx, image, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, 0, 1 );
    cmdGfx->End();

    auto fenceGfx = m_device.AcquireFence();
    m_device.Submit( *cmdGfx, QueueType::Graphic, *fenceGfx, *semTx, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_NULL_HANDLE, VK_PIPELINE_STAGE_2_NONE );
    m_device.GetGarbage()->Recycle( fenceGfx, { std::move( cmdGfx ), std::move( cmdTx ), std::move( semTx ) } );
}

void TiledImage::Prepare( const Vector2<float>& origin, float scale, const VkExtent2D& extent )
{
    m_frame++;

    float lambda = std::log2( 1.0f / scale ) + lodBias;
    lambda = std::clamp( lambda, 0.0f, float( m_levels - 1 ) );
    const uint32_t k = uint32_t( std::floor( lambda ) );
    const float f = lambda - float( k );

    const uint32_t displayW0 = Orientation::DisplayWidth( m_w[0], m_h[0], m_orientation );
    const uint32_t displayH0 = Orientation::DisplayHeight( m_w[0], m_h[0], m_orientation );
    const float vx0 = std::clamp( -origin.x / scale, 0.0f, float( displayW0 ) );
    const float vx1 = std::clamp( ( float( extent.width ) - origin.x ) / scale, 0.0f, float( displayW0 ) );
    const float vy0 = std::clamp( -origin.y / scale, 0.0f, float( displayH0 ) );
    const float vy1 = std::clamp( ( float( extent.height ) - origin.y ) / scale, 0.0f, float( displayH0 ) );

    if( vx0 >= vx1 || vy0 >= vy1 )
    {
        m_baseLevel = k;
        m_mix = 0.0f;
        m_draws.clear();
        EvictTo( m_budget );
        return;
    }

    float sx0, sy0, sx1, sy1;
    Orientation::MapRect( Orientation::Inverse( m_orientation ), float( displayW0 ), float( displayH0 ), vx0, vy0, vx1, vy1, sx0, sy0, sx1, sy1 );

    const float nx0 = sx0 / float( m_w[0] );
    const float nx1 = sx1 / float( m_w[0] );
    const float ny0 = sy0 / float( m_h[0] );
    const float ny1 = sy1 / float( m_h[0] );

    const uint32_t tx0 = uint32_t( nx0 * m_w[k] ) / tileSize;
    const uint32_t tx1 = std::min( uint32_t( nx1 * m_w[k] ) / tileSize + 1, m_tilesX[k] );
    const uint32_t ty0 = uint32_t( ny0 * m_h[k] ) / tileSize;
    const uint32_t ty1 = std::min( uint32_t( ny1 * m_h[k] ) / tileSize + 1, m_tilesY[k] );

    const bool needLower = f > 0.0f && k + 1 < m_levels;
    const float ratioX = needLower ? float( m_w[k + 1] ) / float( m_w[k] ) : 0.0f;
    const float ratioY = needLower ? float( m_h[k + 1] ) / float( m_h[k] ) : 0.0f;

    m_baseLevel = k;
    m_mix = needLower ? f : 0.0f;
    m_draws.clear();

    for( uint32_t ty = ty0; ty < ty1; ty++ )
    {
        for( uint32_t tx = tx0; tx < tx1; tx++ )
        {
            EnsureTile( k, tx, ty ).lastUse = m_frame;

            DrawItem item = {
                .baseKey = TileKey( k, tx, ty ),
                .tx = tx,
                .ty = ty,
            };

            if( needLower )
            {
                const float lxLo = tx * float( tileSize ) * ratioX;
                const float lyLo = ty * float( tileSize ) * ratioY;
                const uint32_t l0 = std::clamp( int32_t( std::floor( lxLo / float( tileSize ) ) ), 0, int32_t( m_tilesX[k + 1] - 1 ) );
                const uint32_t r0 = std::clamp( int32_t( std::floor( lyLo / float( tileSize ) ) ), 0, int32_t( m_tilesY[k + 1] - 1 ) );
                const uint32_t l1 = std::min( l0 + 1, m_tilesX[k + 1] - 1 );
                const uint32_t r1 = std::min( r0 + 1, m_tilesY[k + 1] - 1 );
                item.l0Col = l0;
                item.l0Row = r0;

                const uint32_t lIdx[4] = { l0, l1, l0, l1 };
                const uint32_t rIdx[4] = { r0, r0, r1, r1 };
                for( int i = 0; i < 4; i++ )
                {
                    EnsureTile( k + 1, lIdx[i], rIdx[i] ).lastUse = m_frame;
                    item.lowerKeys[i] = TileKey( k + 1, lIdx[i], rIdx[i] );
                }
            }
            else
            {
                for( int i = 0; i < 4; i++ ) item.lowerKeys[i] = item.baseKey;
            }

            m_draws.push_back( item );
        }
    }

    EvictTo( m_budget );
}

void TiledImage::EvictTo( uint64_t target )
{
    if( m_frame < 2 ) return;

    while( m_resident > target )
    {
        auto victim = m_tiles.end();
        for( auto it = m_tiles.begin(); it != m_tiles.end(); ++it )
        {
            if( it->second.lastUse == m_frame ) continue;
            if( victim == m_tiles.end() || it->second.lastUse < victim->second.lastUse ) victim = it;
        }
        if( victim == m_tiles.end() ) break;

        m_resident -= uint64_t( tilePitch ) * tilePitch * m_bppTexture;
        m_garbage.Recycle( { std::move( victim->second.view ), std::move( victim->second.image ) } );
        m_tiles.erase( victim );
    }
}

TiledImage::Tile* TiledImage::FindTile( uint64_t key )
{
    auto it = m_tiles.find( key );
    return it == m_tiles.end() ? nullptr : &it->second;
}

void TiledImage::Render( VlkCommandBuffer& cmdbuf, const VkExtent2D& extent, const Vector2<float>& origin, float scale, float div, bool filteredNearest, VlkSampler& samplerLinear, VlkSampler& samplerNearest )
{
    const uint32_t mode = scale >= 1 ? ( filteredNearest ? 2u : 0u ) : 1u;
    VlkSampler& sampler = scale >= 1 && !filteredNearest ? samplerNearest : samplerLinear;

    const VkViewport viewport = {
        .width = float( extent.width ),
        .height = float( extent.height )
    };
    const VkRect2D scissor = { .extent = extent };

    vkCmdBindPipeline( cmdbuf, VK_PIPELINE_BIND_POINT_GRAPHICS, *m_drawPipeline );
    vkCmdSetViewport( cmdbuf, 0, 1, &viewport );
    vkCmdSetScissor( cmdbuf, 0, 1, &scissor );

    const std::array<VkBuffer, 1> vbs = { *m_vertexBuffer };
    constexpr std::array<VkDeviceSize, 1> offsets = { 0 };
    vkCmdBindVertexBuffers( cmdbuf, 0, 1, vbs.data(), offsets.data() );
    vkCmdBindIndexBuffer( cmdbuf, *m_indexBuffer, 0, VK_INDEX_TYPE_UINT16 );

    const uint32_t k = m_baseLevel;
    const uint32_t displayW0 = Orientation::DisplayWidth( m_w[0], m_h[0], m_orientation );
    const uint32_t displayH0 = Orientation::DisplayHeight( m_w[0], m_h[0], m_orientation );
    const uint32_t levelW = m_w[k];
    const uint32_t levelH = m_h[k];
    const uint32_t displayW = Orientation::DisplayWidth( levelW, levelH, m_orientation );
    const uint32_t displayH = Orientation::DisplayHeight( levelW, levelH, m_orientation );
    const float x0g = std::floor( origin.x );
    const float y0g = std::floor( origin.y );
    const float x1g = std::round( x0g + float( displayW0 ) * scale );
    const float y1g = std::round( y0g + float( displayH0 ) * scale );
    const float ratioX = k + 1 < m_levels ? float( m_w[k + 1] ) / float( m_w[k] ) : 0.0f;
    const float ratioY = k + 1 < m_levels ? float( m_h[k + 1] ) / float( m_h[k] ) : 0.0f;

    std::array<VkDescriptorImageInfo, 5> infos {};
    std::array<VkWriteDescriptorSet, 2> writes = { {
        {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstBinding = 0,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .pImageInfo = infos.data()
        },
        {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstBinding = 1,
            .descriptorCount = 4,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .pImageInfo = infos.data() + 1
        },
    } };

    for( const DrawItem& item : m_draws )
    {
        Tile* base = FindTile( item.baseKey );
        if( !base ) continue;

        const uint32_t tx0 = item.tx * tileSize;
        const uint32_t ty0 = item.ty * tileSize;
        const uint32_t tx1 = std::min( tx0 + tileSize, levelW );
        const uint32_t ty1 = std::min( ty0 + tileSize, levelH );

        float dx0, dy0, dx1, dy1;
        Orientation::MapRect( m_orientation, float( levelW ), float( levelH ), float( tx0 ), float( ty0 ), float( tx1 ), float( ty1 ), dx0, dy0, dx1, dy1 );

        VsPush vs = {
            .screenX = float( extent.width ),
            .screenY = float( extent.height ),
            .sx0 = MixEdge( x0g, x1g, dx0 / float( displayW ) ),
            .sy0 = MixEdge( y0g, y1g, dy0 / float( displayH ) ),
            .sx1 = MixEdge( x0g, x1g, dx1 / float( displayW ) ),
            .sy1 = MixEdge( y0g, y1g, dy1 / float( displayH ) ),
            .uv0x = float( tileHalo ) / float( tilePitch ),
            .uv0y = float( tileHalo ) / float( tilePitch ),
            .uv1x = ( float( tx1 - tx0 ) + float( tileHalo ) ) / float( tilePitch ),
            .uv1y = ( float( ty1 - ty0 ) + float( tileHalo ) ) / float( tilePitch ),
            .orientation = uint32_t( m_orientation ),
            .pad = 0u
        };
        vkCmdPushConstants( cmdbuf, *m_drawPipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof( vs ), &vs );

        FsPush fs = {
            .div = div,
            .mixF = m_mix,
            .mode = mode,
            .pad = 0.0f,
            .ratioX = ratioX,
            .ratioY = ratioY,
            .baseTileX = float( tx0 ),
            .baseTileY = float( ty0 ),
            .l0X = float( item.l0Col * tileSize ),
            .l0Y = float( item.l0Row * tileSize ),
            .lThX = m_mix > 0.0f && item.l0Col + 1 < m_tilesX[k + 1] ? float( ( item.l0Col + 1 ) * tileSize ) : std::numeric_limits<float>::max(),
            .lThY = m_mix > 0.0f && item.l0Row + 1 < m_tilesY[k + 1] ? float( ( item.l0Row + 1 ) * tileSize ) : std::numeric_limits<float>::max()
        };
        vkCmdPushConstants( cmdbuf, *m_drawPipelineLayout, VK_SHADER_STAGE_FRAGMENT_BIT, sizeof( VsPush ), sizeof( fs ), &fs );

        infos[0].sampler = sampler;
        infos[0].imageView = *base->view;
        infos[0].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        for( int i = 0; i < 4; i++ )
        {
            Tile* lower = m_mix > 0.0f ? FindTile( item.lowerKeys[i] ) : base;
            if( !lower ) lower = base;
            infos[i + 1].sampler = sampler;
            infos[i + 1].imageView = *lower->view;
            infos[i + 1].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        }
        vkCmdPushDescriptorSet( cmdbuf, VK_PIPELINE_BIND_POINT_GRAPHICS, *m_drawPipelineLayout, 0, uint32_t( writes.size() ), writes.data() );

        vkCmdDrawIndexed( cmdbuf, 6, 1, 0, 0, 0 );
    }
}

std::shared_ptr<Bitmap> TiledImage::ReadbackSdr( VlkDevice& device ) const
{
    CheckPanic( m_sdr, "Tiled image must be SDR." );
    auto bmp = std::make_shared<Bitmap>( m_sdr->Width(), m_sdr->Height(), m_sdr->Orientation() );
    memcpy( bmp->Data(), m_sdr->Data(), size_t( m_w[0] ) * m_h[0] * 4 );
    return bmp;
}

std::shared_ptr<BitmapHdr> TiledImage::ReadbackHdr( VlkDevice& device ) const
{
    CheckPanic( m_hdr, "Tiled image must be HDR." );
    auto out = std::make_shared<BitmapHdr>( m_hdr->Width(), m_hdr->Height(), m_hdr->GetColorspace(), m_hdr->Orientation() );
    memcpy( out->Data(), m_hdr->Data(), size_t( m_w[0] ) * m_h[0] * 8 );
    return out;
}
