#include <algorithm>
#include <array>
#include <cmath>
#include <string.h>
#include <vector>

#include "PyramidBuilder.hpp"

#include "vulkan/ext/ImageSync.hpp"
#include "vulkan/ext/MipGen.hpp"
#include "shader/MipChain2xComp.hpp"
#include "util/EmbedData.hpp"
#include "util/Logs.hpp"
#include "vulkan/VlkCommandBuffer.hpp"
#include "vulkan/VlkDescriptorSetLayout.hpp"
#include "vulkan/VlkDevice.hpp"
#include "vulkan/VlkFence.hpp"
#include "vulkan/VlkHostImportBuffer.hpp"
#include "vulkan/VlkImage.hpp"
#include "vulkan/VlkImageView.hpp"
#include "vulkan/VlkPipeline.hpp"
#include "vulkan/VlkPipelineLayout.hpp"
#include "vulkan/VlkSampler.hpp"
#include "vulkan/VlkSemaphore.hpp"
#include "vulkan/VlkShaderModule.hpp"
#include "vulkan/shader/MipGenWeights.h"

namespace
{
constexpr uint32_t coreSide = 4096;
constexpr int64_t uploadMargin = 40;
constexpr uint32_t chainImageSide = 4224;
constexpr uint32_t chainLevels = 2;

struct ChainPush
{
    uint32_t srcPlaneW;
    uint32_t srcPlaneH;
    uint32_t dstPlaneW;
    uint32_t dstPlaneH;
    uint32_t srcX;
    uint32_t srcY;
    uint32_t srcW;
    uint32_t srcH;
    uint32_t dstX;
    uint32_t dstY;
    uint32_t dstW;
    uint32_t dstH;
    uint32_t encodeSrgb;
};

struct Span
{
    int64_t lo, hi;
    [[nodiscard]] int64_t Size() const { return hi - lo; }
};

[[nodiscard]] Span ValidSpan( Span src, int64_t srcSide, int64_t dstSide )
{
    if( srcSide <= dstSide ) return src;
    const double r = double( dstSide ) / double( srcSide );
    if( src.lo > 0 )
    {
        src.lo = (int64_t)std::ceil( ( double( src.lo ) + MIPGEN_TAP_MARGIN + 2.5 ) * r - 0.5 );
    }
    if( src.hi < srcSide )
    {
        src.hi = (int64_t)std::floor( ( double( src.hi ) - MIPGEN_TAP_MARGIN - 1.5 ) * r - 0.5 ) + 1;
    }
    src.lo = std::clamp( src.lo, (int64_t)0, dstSide );
    src.hi = std::clamp( src.hi, src.lo, dstSide );
    return src;
}

[[nodiscard]] uint32_t DivCeil( uint32_t value, uint32_t divisor )
{
    return ( value + divisor - 1 ) / divisor;
}

struct ArenaLayout
{
    uint64_t uploadBytes;
    std::array<uint64_t, chainLevels + 1> dlOffset;
    std::array<uint64_t, chainLevels + 1> dlBytes;
    [[nodiscard]] uint64_t Total() const { return dlOffset[chainLevels] + dlBytes[chainLevels]; }
};

[[nodiscard]] ArenaLayout MakeArenaLayout( uint32_t bpp )
{
    ArenaLayout layout;
    layout.uploadBytes = uint64_t( chainImageSide ) * chainImageSide * bpp;
    uint64_t off = layout.uploadBytes;
    for( uint32_t l = 1; l <= chainLevels; l++ )
    {
        layout.dlBytes[l] = uint64_t( coreSide >> l ) * ( coreSide >> l ) * bpp;
        layout.dlOffset[l] = off;
        off += layout.dlBytes[l];
    }
    return layout;
}

struct BlockGeom
{
    Span r0[2];
    Span v[chainLevels + 1][2];
    Span c[chainLevels + 1][2];
};
}

std::unique_ptr<PyramidBuilder> PyramidBuilder::Create( VlkDevice& device, VkFormat format )
{
    if( device.HostPointerImportAlignment() == 0 )
    {
        mclog( LogLevel::Info, "PyramidBuilder: no host-pointer import" );
        return nullptr;
    }
    if( device.GetQueueInfo( QueueType::Compute ).idx < 0 )
    {
        mclog( LogLevel::Info, "PyramidBuilder: no compute queue" );
        return nullptr;
    }
    uint32_t bpp = 0;
    switch( format )
    {
        case VK_FORMAT_R8G8B8A8_SRGB:
        case VK_FORMAT_R8G8B8A8_UNORM:
            bpp = 4;
            break;
        case VK_FORMAT_R16G16B16A16_SFLOAT:
            bpp = 8;
            break;
        default:
            return nullptr;
    }

    const auto& limits = device.GetPhysicalDevice()->Properties().limits;
    if( limits.maxImageDimension2D < chainImageSide )
    {
        mclog( LogLevel::Info, "PyramidBuilder: maxImageDimension2D %u < %u", limits.maxImageDimension2D, chainImageSide );
        return nullptr;
    }

    VkFormatProperties fp = {};
    vkGetPhysicalDeviceFormatProperties( *device.GetPhysicalDevice(), format, &fp );
    if( ( fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT ) == 0 ) return nullptr;
    const VkFormat storageFormat = MipGen::StorageViewFormat( format );
    if( storageFormat != format )
    {
        vkGetPhysicalDeviceFormatProperties( *device.GetPhysicalDevice(), storageFormat, &fp );
    }
    if( ( fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT ) == 0 )
    {
        mclog( LogLevel::Info, "PyramidBuilder: no storage image for format" );
        return nullptr;
    }

    const uint64_t arenaBytes = MakeArenaLayout( bpp ).Total();
    std::unique_ptr<VlkHostImportBuffer> arena[2];
    for( auto& a : arena )
    {
        a = VlkHostImportBuffer::Create( device, arenaBytes, VkBufferUsageFlags( VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT ) );
        if( !a )
        {
            mclog( LogLevel::Info, "PyramidBuilder: host arena unavailable" );
            return nullptr;
        }
    }

    return std::unique_ptr<PyramidBuilder>( new PyramidBuilder( device, format, bpp, std::move( arena[0] ), std::move( arena[1] ) ) );
}

PyramidBuilder::PyramidBuilder( VlkDevice& device, VkFormat format, uint32_t bpp,
                                std::unique_ptr<VlkHostImportBuffer> arena0, std::unique_ptr<VlkHostImportBuffer> arena1 )
    : m_device( device )
    , m_format( format )
    , m_bpp( bpp )
    , m_levelsPerPass( chainLevels )
    , m_imageSide( chainImageSide )
{
    Unembed( MipChain2xComp );
    m_module = std::make_unique<VlkShaderModule>( device, *MipChain2xComp );
    const VkFormat storageFormat = MipGen::StorageViewFormat( format );

    const VkSamplerCreateInfo samplerInfo = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_NEAREST,
        .minFilter = VK_FILTER_NEAREST,
        .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .maxLod = 0.0f,
    };
    m_sampler = std::make_unique<VlkSampler>( device, samplerInfo );

    const std::array<VkDescriptorSetLayoutBinding, 2> bindings = { {
        { .binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT },
        { .binding = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT }
    } };
    const VkDescriptorSetLayoutCreateInfo setLayoutInfo = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
        .bindingCount = uint32_t( bindings.size() ),
        .pBindings = bindings.data(),
    };
    m_setLayout = std::make_unique<VlkDescriptorSetLayout>( device, setLayoutInfo );

    const std::array<VkDescriptorSetLayout, 1> sets = { *m_setLayout };
    const VkPushConstantRange pushRange = {
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        .offset = 0,
        .size = sizeof( ChainPush ),
    };
    const VkPipelineLayoutCreateInfo layoutInfo = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = uint32_t( sets.size() ),
        .pSetLayouts = sets.data(),
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &pushRange,
    };
    m_pipelineLayout = std::make_unique<VlkPipelineLayout>( device, layoutInfo );

    const VkComputePipelineCreateInfo pipelineInfo = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT,
            .module = *m_module,
            .pName = "main", },
        .layout = *m_pipelineLayout,
    };
    m_pipeline = std::make_unique<VlkPipeline>( device, pipelineInfo );

    const VkImageCreateInfo imageInfo = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = storageFormat,
        .extent = { m_imageSide, m_imageSide, 1 },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VkImageUsageFlags( VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT ),
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    const VkImageViewUsageCreateInfo sampleUsage = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT,
    };
    const VkImageViewUsageCreateInfo storageUsage = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO,
        .usage = VK_IMAGE_USAGE_STORAGE_BIT,
    };
    for( int i = 0; i < 2; i++ )
    {
        m_image[i] = std::make_unique<VlkImage>( device, imageInfo );
        const VkImageViewCreateInfo sampleInfo = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .pNext = &sampleUsage,
            .image = *m_image[i],
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = format,
            .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
        };
        const VkImageViewCreateInfo storageInfo = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .pNext = &storageUsage,
            .image = *m_image[i],
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = storageFormat,
            .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
        };
        m_sampleView[i] = std::make_unique<VlkImageView>( device, sampleInfo );
        m_storageView[i] = std::make_unique<VlkImageView>( device, storageInfo );
    }

    const ArenaLayout layout = MakeArenaLayout( bpp );
    for( uint32_t l = 1; l <= chainLevels; l++ )
    {
        m_dlOffset[l] = layout.dlOffset[l];
    }

    m_slots[0].arena = std::move( arena0 );
    m_slots[1].arena = std::move( arena1 );
    for( int i = 0; i < 2; i++ )
    {
        m_slots[i].cmd = std::make_unique<VlkCommandBuffer>( *device.GetCommandPool( QueueType::Compute ) );
        m_slots[i].done = std::make_unique<VlkSemaphore>( device );
    }
    m_slots[0].fence = std::make_unique<VlkFence>( device );

    m_slots[0].cmd->Begin( VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT );
    m_slots[0].cmdStarted = true;
    for( int i = 0; i < 2; i++ )
    {
        ImageSync::Barrier( *m_slots[0].cmd, *m_image[i], VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, VK_ACCESS_2_NONE, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, VK_ACCESS_2_NONE, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, 0, 1 );
    }
    m_slots[0].cmd->End();
    device.Submit( *m_slots[0].cmd, *m_slots[0].fence );
    m_slots[0].fence->Wait();
}

PyramidBuilder::~PyramidBuilder() = default;

bool PyramidBuilder::BuildChain( const uint8_t* srcPlane, uint32_t sw, uint32_t sh, uint8_t* const* dstPlanes, const uint32_t* dstW, const uint32_t* dstH, uint32_t levels )
{
    if( levels == 0 || levels > m_levelsPerPass ) return false;

    const uint32_t cols = DivCeil( sw, coreSide );
    const uint32_t rows = DivCeil( sh, coreSide );

    uint32_t planeW[chainLevels + 1] = { sw };
    uint32_t planeH[chainLevels + 1] = { sh };
    for( uint32_t l = 1; l <= levels; l++ )
    {
        planeW[l] = dstW[l - 1];
        planeH[l] = dstH[l - 1];
    }

    std::vector<BlockGeom> blocks;
    blocks.reserve( size_t( cols ) * rows );
    for( uint32_t by = 0; by < rows; by++ )
    {
        for( uint32_t bx = 0; bx < cols; bx++ )
        {
            BlockGeom g = {
                .r0 = {
                    Span{ .lo = std::max( int64_t( bx ) * coreSide - uploadMargin, (int64_t)0 ), .hi = std::min( ( int64_t( bx ) + 1 ) * coreSide + uploadMargin, int64_t( sw ) ) },
                    Span{ .lo = std::max( int64_t( by ) * coreSide - uploadMargin, (int64_t)0 ), .hi = std::min( ( int64_t( by ) + 1 ) * coreSide + uploadMargin, int64_t( sh ) ) },
                },
            };

            for( uint32_t l = 1; l <= levels; l++ )
            {
                g.v[l][0] = ValidSpan( l == 1 ? g.r0[0] : g.v[l - 1][0], planeW[l - 1], planeW[l] );
                g.v[l][1] = ValidSpan( l == 1 ? g.r0[1] : g.v[l - 1][1], planeH[l - 1], planeH[l] );
                g.c[l][0] = Span{ .lo = ( int64_t( bx ) * coreSide ) >> l, .hi = std::min( ( int64_t( bx ) + 1 ) * coreSide >> l, int64_t( planeW[l] ) ) };
                g.c[l][1] = Span{ .lo = ( int64_t( by ) * coreSide ) >> l, .hi = std::min( ( int64_t( by ) + 1 ) * coreSide >> l, int64_t( planeH[l] ) ) };
                if( g.v[l][0].Size() <= 0 || g.v[l][1].Size() <= 0 ) return false;
                if( g.c[l][0].lo < g.v[l][0].lo || g.c[l][0].hi > g.v[l][0].hi || g.c[l][1].lo < g.v[l][1].lo || g.c[l][1].hi > g.v[l][1].hi )
                {
                    return false;
                }
            }
            blocks.push_back( g );
        }
    }

    const uint32_t encodeSrgb = m_format == VK_FORMAT_R8G8B8A8_SRGB ? 1u : 0u;

    auto record = [&]( Slot& slot, const BlockGeom& g )
    {
        const VkCommandBuffer cmd = *slot.cmd;
        vkCmdBindPipeline( cmd, VK_PIPELINE_BIND_POINT_COMPUTE, *m_pipeline );

        const VkBufferImageCopy upload = {
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .imageOffset = { 0, 0, 0 },
            .imageExtent = { uint32_t( g.r0[0].Size() ), uint32_t( g.r0[1].Size() ), 1 },
        };
        vkCmdCopyBufferToImage( cmd, VkBuffer( *slot.arena ), *m_image[0], VK_IMAGE_LAYOUT_GENERAL, 1, &upload );

        ImageSync::Barrier( cmd, *m_image[0], VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, 0, 1 );

        int inIdx = 0;
        for( uint32_t l = 1; l <= levels; l++ )
        {
            const int outIdx = inIdx ^ 1;
            if( l >= 2 )
            {
                ImageSync::Barrier( cmd, *m_image[outIdx], VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, 0, 1 );
            }

            const VkDescriptorImageInfo srcInfo = {
                .sampler = *m_sampler,
                .imageView = *m_sampleView[inIdx],
                .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
            };
            const VkDescriptorImageInfo dstInfo = {
                .imageView = *m_storageView[outIdx],
                .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
            };
            const std::array<VkWriteDescriptorSet, 2> writes = { {
                {
                    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                    .dstBinding = 0,
                    .descriptorCount = 1,
                    .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                    .pImageInfo = &srcInfo,
                },
                {
                    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                    .dstBinding = 1,
                    .descriptorCount = 1,
                    .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                    .pImageInfo = &dstInfo,
                },
            } };
            vkCmdPushDescriptorSet( cmd, VK_PIPELINE_BIND_POINT_COMPUTE, *m_pipelineLayout, 0, uint32_t( writes.size() ), writes.data() );

            const Span* srcRect = l == 1 ? g.r0 : g.v[l - 1];
            const ChainPush push = {
                .srcPlaneW = planeW[l - 1], .srcPlaneH = planeH[l - 1],
                .dstPlaneW = planeW[l], .dstPlaneH = planeH[l],
                .srcX = uint32_t( srcRect[0].lo ), .srcY = uint32_t( srcRect[1].lo ),
                .srcW = uint32_t( srcRect[0].Size() ), .srcH = uint32_t( srcRect[1].Size() ),
                .dstX = uint32_t( g.v[l][0].lo ), .dstY = uint32_t( g.v[l][1].lo ),
                .dstW = uint32_t( g.v[l][0].Size() ), .dstH = uint32_t( g.v[l][1].Size() ),
                .encodeSrgb = encodeSrgb,
            };
            vkCmdPushConstants( cmd, *m_pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof( push ), &push );
            vkCmdDispatch( cmd, DivCeil( push.dstW, 8 ), DivCeil( push.dstH, 8 ), 1 );

            ImageSync::Barrier( cmd, *m_image[outIdx], VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, 0, 1 );

            const VkBufferImageCopy download = {
                .bufferOffset = m_dlOffset[l],
                .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                .imageOffset = { int32_t( g.c[l][0].lo - g.v[l][0].lo ), int32_t( g.c[l][1].lo - g.v[l][1].lo ), 0 },
                .imageExtent = { uint32_t( std::max( g.c[l][0].Size(), (int64_t)0 ) ), uint32_t( std::max( g.c[l][1].Size(), (int64_t)0 ) ), 1 },
            };
            if( download.imageExtent.width > 0 && download.imageExtent.height > 0 )
            {
                vkCmdCopyImageToBuffer( cmd, *m_image[outIdx], VK_IMAGE_LAYOUT_GENERAL, VkBuffer( *slot.arena ), 1, &download );
            }

            inIdx = outIdx;
        }
    };

    auto fill = [&]( Slot& slot, const BlockGeom& g )
    {
        uint8_t* base = (uint8_t*)slot.arena->Host();
        const int64_t rw = g.r0[0].Size();
        for( int64_t y = 0; y < g.r0[1].Size(); y++ )
        {
            memcpy( base + uint64_t( y ) * rw * m_bpp, srcPlane + ( uint64_t( g.r0[1].lo + y ) * sw + uint64_t( g.r0[0].lo ) ) * m_bpp, uint64_t( rw ) * m_bpp );
        }
    };

    auto drain = [&]( Slot& slot, const BlockGeom& g )
    {
        const uint8_t* base = (const uint8_t*)slot.arena->Host();
        for( uint32_t l = 1; l <= levels; l++ )
        {
            const uint8_t* src = base + m_dlOffset[l];
            uint8_t* plane = dstPlanes[l - 1];
            const int64_t cw = g.c[l][0].Size(), ch = g.c[l][1].Size();
            if( cw <= 0 || ch <= 0 ) continue;
            for( int64_t y = 0; y < ch; y++ )
            {
                memcpy( plane + ( uint64_t( g.c[l][1].lo + y ) * planeW[l] + uint64_t( g.c[l][0].lo ) ) * m_bpp, src + uint64_t( y ) * cw * m_bpp, uint64_t( cw ) * m_bpp );
            }
        }
    };

    for( size_t i = 0; i < blocks.size(); i++ )
    {
        Slot& slot = m_slots[i & 1];
        if( slot.block >= 0 )
        {
            slot.fence->Wait();
            drain( slot, blocks[size_t( slot.block )] );
        }
        fill( slot, blocks[i] );
        if( slot.cmdStarted ) slot.cmd->Reset();
        slot.cmd->Begin( VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT );
        slot.cmdStarted = true;
        record( slot, blocks[i] );
        slot.cmd->End();
        if( !slot.fence ) slot.fence = std::make_unique<VlkFence>( m_device );
        slot.fence->Reset();
        m_device.Submit( *slot.cmd, QueueType::Compute, *slot.fence,
                         m_lastDone, VkPipelineStageFlags2( VK_PIPELINE_STAGE_2_TRANSFER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT ),
                         *slot.done, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT );
        m_lastDone = *slot.done;
        slot.block = int( i );
    }
    for( Slot& slot : m_slots )
    {
        if( slot.block < 0 ) continue;
        slot.fence->Wait();
        drain( slot, blocks[size_t( slot.block )] );
        slot.block = -1;
    }
    return true;
}
