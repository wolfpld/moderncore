#include <algorithm>
#include <cmath>
#include <string.h>
#include <vulkan/vulkan.h>
#include <tracy/Tracy.hpp>
#include <tracy/TracyVulkan.hpp>

#include "Texture.hpp"
#include "ImageSync.hpp"
#include "MipGen.hpp"
#include "vulkan/VlkSemaphore.hpp"
#include "vulkan/VlkStagingRing.hpp"
#include "util/Bitmap.hpp"
#include "util/BitmapHdr.hpp"
#include "util/Logs.hpp"
#include "util/Panic.hpp"
#include "vulkan/VlkBuffer.hpp"
#include "vulkan/VlkCommandBuffer.hpp"
#include "vulkan/VlkDevice.hpp"
#include "vulkan/VlkFence.hpp"
#include "vulkan/VlkGarbage.hpp"
#include "vulkan/ext/Tracy.hpp"

struct MipData
{
    uint32_t width;
    uint32_t height;
    uint64_t size;
};

static std::vector<MipData> CalcMipLevels( uint32_t width, uint32_t height, uint32_t bpp )
{
    const auto mipLevels = (uint32_t)std::floor( std::log2( std::max( width, height ) ) ) + 1;
    std::vector<MipData> levels( mipLevels );
    for( uint32_t i=0; i<mipLevels; i++ )
    {
        levels[i] = {
            .width = width,
            .height = height,
            .size = uint64_t( width ) * height * bpp
        };
        width = std::max( 1u, width / 2 );
        height = std::max( 1u, height / 2 );
    }
    return levels;
}

static std::vector<MipData> GetMipChain( bool mips, uint32_t width, uint32_t height, uint32_t bpp )
{
    std::vector<MipData> mipChain;
    if( mips )
    {
        mipChain = CalcMipLevels( width, height, bpp );
    }
    else
    {
        mipChain.push_back( {
            .width = width,
            .height = height,
            .size = uint64_t( width ) * height * bpp
        } );
    }
    return mipChain;
}

static MipGen* CullMipGen( VlkDevice& device, MipGen* mipGen, VkFormat format, uint32_t width, uint32_t height, uint32_t mipLevels, bool hostImageCopy )
{
    if( !mipGen || mipLevels < 2 ) return nullptr;
    if( !mipGen->Supports( format, width, height ) ) return nullptr;
    if( hostImageCopy && !device.GetPhysicalDevice()->HasHostImageCopyStorage( MipGen::StorageViewFormat( format ), format ) ) return nullptr;
    return mipGen;
}

static inline VkImageCreateInfo GetImageCreateInfo( VkFormat format, uint32_t width, uint32_t height, uint32_t mipLevels, bool hostImageCopy, bool mipStorage )
{
    const auto transferUsage = hostImageCopy ?
        VK_IMAGE_USAGE_HOST_TRANSFER_BIT :
        VkImageUsageFlags( VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT );

    return {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .flags = mipStorage ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : VkImageCreateFlags( 0 ),
        .imageType = VK_IMAGE_TYPE_2D,
        .format = mipStorage ? MipGen::StorageViewFormat( format ) : format,
        .extent = { width, height, 1 },
        .mipLevels = mipLevels,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VkImageUsageFlags( VK_IMAGE_USAGE_SAMPLED_BIT | transferUsage |
            ( mipStorage ? VK_IMAGE_USAGE_STORAGE_BIT : 0u ) ),
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED
    };
}

static inline VkImageViewCreateInfo GetImageViewCreateInfo( VkImage image, VkFormat format, uint32_t mipLevels, bool restrictStorage, bool hostImageCopy )
{
    static constexpr VkImageViewUsageCreateInfo usageStaging = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT
    };
    static constexpr VkImageViewUsageCreateInfo usageHost = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_HOST_TRANSFER_BIT
    };
    const void* restriction = nullptr;
    if( restrictStorage )
    {
        if( hostImageCopy )
        {
            restriction = &usageHost;
        }
        else
        {
            restriction = &usageStaging;
        }
    }
    return {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .pNext = restriction,
        .image = image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = format,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, mipLevels, 0, 1 }
    };
}

static inline VkBufferCreateInfo GetStagingBufferInfo( uint64_t size, VkBufferUsageFlags usage )
{
    return {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = size,
        .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE
    };
}

static void HostCopyLevel( VlkDevice& device, VkImage image, uint32_t level, uint32_t width, uint32_t height, const void* data )
{
    VkHostImageLayoutTransitionInfo transition = {
        .sType = VK_STRUCTURE_TYPE_HOST_IMAGE_LAYOUT_TRANSITION_INFO,
        .image = image,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, level, 1, 0, 1 }
    };
    vkTransitionImageLayout( device, 1, &transition );

    VkMemoryToImageCopy region = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_TO_IMAGE_COPY,
        .pHostPointer = data,
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1 },
        .imageExtent = { width, height, 1 },
    };
    VkCopyMemoryToImageInfo copy = {
        .sType = VK_STRUCTURE_TYPE_COPY_MEMORY_TO_IMAGE_INFO,
        .dstImage = image,
        .dstImageLayout = VK_IMAGE_LAYOUT_GENERAL,
        .regionCount = 1,
        .pRegions = &region
    };
    vkCopyMemoryToImage( device, &copy );

    transition.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    transition.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    vkTransitionImageLayout( device, 1, &transition );
}

template<typename T>
static void HostCopy( VlkDevice& device, VlkImage& image, const std::vector<MipData>& mipChain, std::unique_ptr<T>&& tmp, const T* bmpptr, TaskDispatch* td )
{
    const auto mipLevels = (uint32_t)mipChain.size();
    for( uint32_t level = 0; level < mipLevels; level++ )
    {
        const MipData& mipdata = mipChain[level];
        HostCopyLevel( device, image, level, mipdata.width, mipdata.height, bmpptr->Data() );

        if( level < mipLevels-1 )
        {
            ZoneScopedN( "Mip downscale" );
            ZoneTextF( "Level %u, %u x %u, %llu bytes", level, mipChain[level+1].width, mipChain[level+1].height, (unsigned long long)mipChain[level+1].size );

            tmp = bmpptr->ResizeNew( mipChain[level+1].width, mipChain[level+1].height, td );
            bmpptr = tmp.get();
        }
    }
}

static void ReadbackBuffer( VlkDevice& device, uint32_t width, uint32_t height, VkBuffer buffer, VkImage image )
{
    auto cmd = std::make_unique<VlkCommandBuffer>( *device.GetCommandPool( QueueType::Graphic ) );
    cmd->Begin( VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT );

    // readback barrier
    {
        const VkImageMemoryBarrier2 barrier = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
            .srcAccessMask = VK_ACCESS_2_SHADER_READ_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
            .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 }
        };
        const VkDependencyInfo deps = {
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .imageMemoryBarrierCount = 1,
            .pImageMemoryBarriers = &barrier
        };
        vkCmdPipelineBarrier2( *cmd, &deps );
    }

    const VkBufferImageCopy region = {
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageExtent = { width, height, 1 }
    };
    vkCmdCopyImageToBuffer( *cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &region );

    // read barrier
    {
        const VkImageMemoryBarrier2 barrier = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
            .srcAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
            .dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .newLayout = VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 }
        };
        const VkDependencyInfo deps = {
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .imageMemoryBarrierCount = 1,
            .pImageMemoryBarriers = &barrier
        };
        vkCmdPipelineBarrier2( *cmd, &deps );
    }
    cmd->End();

    auto fence = device.AcquireFence();
    device.Submit( *cmd, *fence );
    fence->Wait();
}

template<typename T>
static void ReadbackHost( VlkDevice& device, std::shared_ptr<T>& bitmap, VkImage image )
{
    VkHostImageLayoutTransitionInfo transition = {
        .sType = VK_STRUCTURE_TYPE_HOST_IMAGE_LAYOUT_TRANSITION_INFO,
        .image = image,
        .oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 }
    };
    vkTransitionImageLayout( device, 1, &transition );

    VkImageToMemoryCopy region = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_TO_MEMORY_COPY,
        .pHostPointer = bitmap->Data(),
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageExtent = { bitmap->Width(), bitmap->Height(), 1 }
    };
    VkCopyImageToMemoryInfo copy = {
        .sType = VK_STRUCTURE_TYPE_COPY_IMAGE_TO_MEMORY_INFO,
        .srcImage = image,
        .srcImageLayout = VK_IMAGE_LAYOUT_GENERAL,
        .regionCount = 1,
        .pRegions = &region
    };
    vkCopyImageToMemory( device, &copy );

    transition.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    transition.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    vkTransitionImageLayout( device, 1, &transition );
}

template<typename T>
void Texture::Upload( VlkDevice& device, const std::vector<MipData>& mipChain, uint32_t bpp,
                      const T* bmpptr, std::unique_ptr<T>&& tmp, TaskDispatch* td,
                      std::vector<std::shared_ptr<VlkFence>>& fencesOut, MipGen* mipGen )
{
    const auto mipLevels = (uint32_t)mipChain.size();
    auto& ring = device.GetStagingRing();

    if( mipGen )
    {
        const MipData& mipdata = mipChain[0];
        ring.Level( *m_image, 0, mipdata.width, mipdata.height, bpp, bmpptr->Data(),
            [this]( VkCommandBuffer cmdbuf ) { WriteBarrier( cmdbuf, 0 ); } );

        FinishUploadGpu( device, *mipGen, mipLevels, fencesOut, false );
        return;
    }

    for( uint32_t level = 0; level < mipLevels; level++ )
    {
        const MipData& mipdata = mipChain[level];
        ring.Level( *m_image, level, mipdata.width, mipdata.height, bpp, bmpptr->Data(),
            [this, level]( VkCommandBuffer cmdbuf ) { WriteBarrier( cmdbuf, level ); } );

        if( level < mipLevels-1 )
        {
            ZoneScopedN( "Mip downscale" );
            ZoneTextF( "Level %u, %u x %u, %llu bytes", level+1, mipChain[level+1].width, mipChain[level+1].height, (unsigned long long)mipChain[level+1].size );

            tmp = bmpptr->ResizeNew( mipChain[level+1].width, mipChain[level+1].height, td );
            bmpptr = tmp.get();
        }
    }

    FinishUpload( device, mipLevels, fencesOut );
}

Texture::Texture( VlkDevice& device, const Bitmap& bitmap, VkFormat format, bool mips, std::vector<std::shared_ptr<VlkFence>>& fencesOut, TaskDispatch* td, MipGen* mipGen )
    : m_format( format )
    , m_width( bitmap.Width() )
    , m_height( bitmap.Height() )
    , m_hostImageCopy( device.UseHostImageCopy() )
    , m_orientation( bitmap.Orientation() )
{
    ZoneScoped;

    const auto mipChain = GetMipChain( mips, bitmap.Width(), bitmap.Height(), 4 );
    const auto mipLevels = (uint32_t)mipChain.size();
    const auto hostImageCopy = device.UseHostImageCopy();
    mipGen = CullMipGen( device, mipGen, format, bitmap.Width(), bitmap.Height(), mipLevels, hostImageCopy );

    m_image = std::make_shared<VlkImage>( device, GetImageCreateInfo( format, bitmap.Width(), bitmap.Height(), mipLevels, hostImageCopy, mipGen != nullptr ) );
    m_imageView = std::make_unique<VlkImageView>( device, GetImageViewCreateInfo( *m_image, format, mipLevels, mipGen != nullptr, hostImageCopy ) );

    if( hostImageCopy )
    {
        if( mipGen )
        {
            HostCopyLevel( device, *m_image, 0, bitmap.Width(), bitmap.Height(), bitmap.Data() );
            FinishUploadGpu( device, *mipGen, mipLevels, fencesOut, true );
        }
        else
        {
            HostCopy( device, *m_image, mipChain, std::unique_ptr<Bitmap>(), &bitmap, td );
        }
    }
    else
    {
        Upload( device, mipChain, 4, &bitmap, std::unique_ptr<Bitmap>(), td, fencesOut, mipGen );
    }
}

Texture::Texture( VlkDevice& device, const BitmapHdr& bitmap, VkFormat format, bool mips, std::vector<std::shared_ptr<VlkFence>>& fencesOut, TaskDispatch* td, MipGen* mipGen )
    : m_format( format )
    , m_width( bitmap.Width() )
    , m_height( bitmap.Height() )
    , m_hostImageCopy( device.UseHostImageCopy() )
    , m_orientation( bitmap.Orientation() )
{
    ZoneScoped;

    CheckPanic( format == VK_FORMAT_R16G16B16A16_SFLOAT, "BitmapHdr uploads require VK_FORMAT_R16G16B16A16_SFLOAT" );
    const auto mipChain = GetMipChain( mips, bitmap.Width(), bitmap.Height(), 8 );
    const auto mipLevels = (uint32_t)mipChain.size();
    const auto hostImageCopy = device.UseHostImageCopy();
    mipGen = CullMipGen( device, mipGen, format, bitmap.Width(), bitmap.Height(), mipLevels, hostImageCopy );

    m_image = std::make_shared<VlkImage>( device, GetImageCreateInfo( format, bitmap.Width(), bitmap.Height(), mipLevels, hostImageCopy, mipGen != nullptr ) );
    m_imageView = std::make_unique<VlkImageView>( device, GetImageViewCreateInfo( *m_image, format, mipLevels, mipGen != nullptr, hostImageCopy ) );

    if( hostImageCopy )
    {
        if( mipGen )
        {
            HostCopyLevel( device, *m_image, 0, bitmap.Width(), bitmap.Height(), bitmap.Data() );
            FinishUploadGpu( device, *mipGen, mipLevels, fencesOut, true );
        }
        else
        {
            HostCopy( device, *m_image, mipChain, std::unique_ptr<BitmapHdr>(), &bitmap, td );
        }
    }
    else
    {
        Upload( device, mipChain, 8, &bitmap, std::unique_ptr<BitmapHdr>(), td, fencesOut, mipGen );
    }
}

Texture::Texture( VlkDevice& device, uint32_t width, uint32_t height, VkFormat format, uint32_t bpp, uint32_t mipLevels, MipGen* mipGen, int orientation )
    : m_format( format )
    , m_width( width )
    , m_height( height )
    , m_bpp( bpp )
    , m_mipLevels( mipLevels )
    , m_chunkMipGen( mipGen )
    , m_orientation( orientation )
{
    m_image = std::make_shared<VlkImage>( device, GetImageCreateInfo( format, width, height, mipLevels, false, mipGen != nullptr ) );
    m_imageView = std::make_unique<VlkImageView>( device, GetImageViewCreateInfo( *m_image, format, mipLevels, mipGen != nullptr, false ) );
}

std::shared_ptr<Texture> Texture::BeginChunks( VlkDevice& device, uint32_t width, uint32_t height, VkFormat format, bool mips, MipGen* mipGen, int orientation )
{
    ZoneScoped;

    uint32_t bpp = 0;
    if( format == VK_FORMAT_R16G16B16A16_SFLOAT ) bpp = 8;
    else if( format == VK_FORMAT_R8G8B8A8_SRGB || format == VK_FORMAT_R8G8B8A8_UNORM ) bpp = 4;
    if( bpp == 0 ) return nullptr;

    const auto& txProps = device.GetPhysicalDevice()->QueueFamilyProperties()[ device.GetQueueInfo( QueueType::Transfer ).idx ];
    if( txProps.minImageTransferGranularity.height > 1 ) return nullptr;

    const auto mipChain = GetMipChain( mips, width, height, bpp );
    const auto mipLevels = (uint32_t)mipChain.size();
    auto* gen = CullMipGen( device, mipGen, format, width, height, mipLevels, false );
    if( !gen ) return nullptr;

    return std::shared_ptr<Texture>( new Texture( device, width, height, format, bpp, mipLevels, gen, orientation ) );
}

void Texture::PushChunk( VlkDevice& device, const void* rows, uint32_t y, uint32_t count )
{
    ZoneScoped;
    CheckPanic( m_chunkMipGen != nullptr, "PushChunk on a full-frame Texture" );
    CheckPanic( y == m_rowsWritten && uint64_t( y ) + count <= m_height, "Chunks must be contiguous, in order, and fit the image" );

    const bool first = m_rowsWritten == 0;
    auto& ring = device.GetStagingRing();
    ring.Level( *m_image, 0, m_width, count, m_bpp, rows,
        [this, first]( VkCommandBuffer cmdbuf ) { if( first ) WriteBarrier( cmdbuf, 0 ); }, y, m_image );
    m_rowsWritten = y + count;
}

void Texture::FinishChunks( VlkDevice& device, std::vector<std::shared_ptr<VlkFence>>& fencesOut )
{
    ZoneScoped;
    CheckPanic( m_chunkMipGen != nullptr, "FinishChunks on a full-frame Texture" );
    CheckPanic( m_rowsWritten == m_height, "Incomplete chunk upload" );
    FinishUploadGpu( device, *m_chunkMipGen, m_mipLevels, fencesOut, false );
}

std::shared_ptr<Bitmap> Texture::ReadbackSdr( VlkDevice& device ) const
{
    ZoneScoped;
    CheckPanic( m_format == VK_FORMAT_R8G8B8A8_SRGB, "Texture format must be VK_FORMAT_R8G8B8A8_SRGB." );

    const auto bufSize = m_width * m_height * 4;

    auto ret = std::make_shared<Bitmap>( m_width, m_height, m_orientation );
    if( m_hostImageCopy )
    {
        ReadbackHost( device, ret, *m_image );
    }
    else
    {
        auto staging = std::make_shared<VlkBuffer>( device, GetStagingBufferInfo( bufSize, VK_BUFFER_USAGE_TRANSFER_DST_BIT ), VlkBuffer::WillRead | VlkBuffer::PreferHost );
        ReadbackBuffer( device, m_width, m_height, *staging, *m_image );
        memcpy( ret->Data(), staging->Ptr(), bufSize );
    }
    return ret;
}

std::shared_ptr<BitmapHdr> Texture::ReadbackHdr( VlkDevice& device ) const
{
    ZoneScoped;
    CheckPanic( m_format == VK_FORMAT_R16G16B16A16_SFLOAT, "Texture format must be VK_FORMAT_R16G16B16A16_SFLOAT." );

    const auto bufSize = m_width * m_height * 8;

    auto ret = std::make_shared<BitmapHdr>( m_width, m_height, Colorspace::BT2020, m_orientation );
    if( m_hostImageCopy )
    {
        ReadbackHost( device, ret, *m_image );
    }
    else
    {
        auto staging = std::make_shared<VlkBuffer>( device, GetStagingBufferInfo( bufSize, VK_BUFFER_USAGE_TRANSFER_DST_BIT ), VlkBuffer::WillRead | VlkBuffer::PreferHost );
        ReadbackBuffer( device, m_width, m_height, *staging, *m_image );
        memcpy( ret->Data(), staging->Ptr(), bufSize );
    }
    return ret;
}

void Texture::FinishUpload( VlkDevice& device, uint32_t mipLevels, std::vector<std::shared_ptr<VlkFence>>& fencesOut )
{
    const auto shareQueue = device.GetQueueInfo( QueueType::Graphic ).shareTransfer;
    const auto txQueue = device.GetQueueInfo( QueueType::Transfer ).idx;
    const auto gfxQueue = device.GetQueueInfo( QueueType::Graphic ).idx;
    auto cmdTx = std::make_unique<VlkCommandBuffer>( *device.GetCommandPool( QueueType::Transfer ) );
    cmdTx->Begin( VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT );
    {
        ZoneVk( device, *cmdTx, "Texture upload finalize", true );

        if( shareQueue )
        {
            ReadBarrier( *cmdTx, mipLevels );
        }
        else
        {
            ReadBarrierTx( *cmdTx, mipLevels, txQueue, gfxQueue );
        }
    }
    cmdTx->End();

    auto fenceTrn = device.AcquireFence();
    std::shared_ptr<VlkSemaphore> semTx;
    if( !shareQueue )
    {
        semTx = std::make_shared<VlkSemaphore>( device );
        device.Submit( *cmdTx, QueueType::Transfer, *fenceTrn, VK_NULL_HANDLE, VK_PIPELINE_STAGE_2_NONE, *semTx, VK_PIPELINE_STAGE_2_TRANSFER_BIT );
    }
    else
    {
        device.Submit( *cmdTx, *fenceTrn );
    }
    device.GetGarbage()->Recycle( fenceTrn, {
        std::move( cmdTx ),
        m_image
    } );
    fencesOut.emplace_back( std::move( fenceTrn ) );

    if( !shareQueue )
    {
        auto cmdGfx = std::make_unique<VlkCommandBuffer>( *device.GetCommandPool( QueueType::Graphic ) );
        cmdGfx->Begin( VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT );
        ReadBarrierGfx( *cmdGfx, mipLevels, txQueue, gfxQueue );
        cmdGfx->End();

        auto fenceGfx = device.AcquireFence();
        device.Submit( *cmdGfx, QueueType::Graphic, *fenceGfx, *semTx, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_NULL_HANDLE, VK_PIPELINE_STAGE_2_NONE );
        device.GetGarbage()->Recycle( fenceGfx, {
            std::move( cmdGfx ),
            std::move( semTx ),
            m_image
        } );
        fencesOut.emplace_back( std::move( fenceGfx ) );
    }
}

void Texture::FinishUploadGpu( VlkDevice& device, MipGen& mipGen, uint32_t mipLevels, std::vector<std::shared_ptr<VlkFence>>& fencesOut, bool hostCopied )
{
    const auto txQueue = device.GetQueueInfo( QueueType::Transfer ).idx;
    const auto gfxQueue = device.GetQueueInfo( QueueType::Graphic ).idx;
    const auto compQueue = device.GetQueueInfo( QueueType::Compute ).idx;
    const bool txToComp = txQueue != compQueue;
    const bool compToGfx = compQueue != gfxQueue;
    mclog( LogLevel::Debug, "GPU mip chain: %u levels, queues tx %i comp %i gfx %i host %i",
        mipLevels, txQueue, compQueue, gfxQueue, int( hostCopied ) );

    std::shared_ptr<VlkSemaphore> semTx;
    if( !hostCopied )
    {
        auto cmdTx = std::make_unique<VlkCommandBuffer>( *device.GetCommandPool( QueueType::Transfer ) );
        cmdTx->Begin( VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT );
        {
            ZoneVk( device, *cmdTx, "Texture mipgen start", true );
            if( txToComp )
            {
                ImageSync::Barrier( *cmdTx, *m_image,
                    VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                    0, 0,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    uint32_t( txQueue ), uint32_t( compQueue ), 0, 1 );
            }
            else
            {
                ImageSync::Barrier( *cmdTx, *m_image,
                    VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL,
                    VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, 0, 1 );
            }
        }
        cmdTx->End();

        auto fenceTrn = device.AcquireFence();
        if( txToComp ) semTx = std::make_shared<VlkSemaphore>( device );
        device.Submit( *cmdTx, QueueType::Transfer, *fenceTrn,
            VK_NULL_HANDLE, VK_PIPELINE_STAGE_2_NONE,
            semTx ? *semTx : VK_NULL_HANDLE, VK_PIPELINE_STAGE_2_TRANSFER_BIT );
        std::shared_ptr<VlkBase> txObj = std::move( cmdTx );
        device.GetGarbage()->Recycle( fenceTrn, std::move( txObj ) );
        fencesOut.emplace_back( std::move( fenceTrn ) );
    }

    auto cmdMip = std::make_unique<VlkCommandBuffer>( *device.GetCommandPool( QueueType::Compute ) );
    cmdMip->Begin( VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT );
    std::vector<std::shared_ptr<VlkBase>> chainViews;
    {
        ZoneVk( device, *cmdMip, "Texture mipgen", true );
        mipGen.GenerateChain( *cmdMip, *m_image, m_format, m_width, m_height, mipLevels,
            ( !hostCopied && txToComp ) ? uint32_t( txQueue ) : uint32_t( VK_QUEUE_FAMILY_IGNORED ),
            compToGfx ? uint32_t( gfxQueue ) : VK_QUEUE_FAMILY_IGNORED,
            chainViews );
    }
    cmdMip->End();

    auto fenceMip = device.AcquireFence();
    std::shared_ptr<VlkSemaphore> semMip;
    if( compToGfx ) semMip = std::make_shared<VlkSemaphore>( device );
    device.Submit( *cmdMip, QueueType::Compute, *fenceMip,
        ( !hostCopied && txToComp ) ? *semTx : VK_NULL_HANDLE, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
        semMip ? *semMip : VK_NULL_HANDLE, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT );

    if( compToGfx )
    {
        auto cmdGfx = std::make_unique<VlkCommandBuffer>( *device.GetCommandPool( QueueType::Graphic ) );
        cmdGfx->Begin( VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT );
        ImageSync::Barrier( *cmdGfx, *m_image,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT,
            VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL,
            uint32_t( compQueue ), uint32_t( gfxQueue ), 0, mipLevels );
        cmdGfx->End();

        auto fenceGfx = device.AcquireFence();
        device.Submit( *cmdGfx, QueueType::Graphic, *fenceGfx,
            *semMip, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
            VK_NULL_HANDLE, VK_PIPELINE_STAGE_2_NONE );

        std::vector<std::shared_ptr<VlkBase>> mipRecycle { std::move( cmdMip ), std::move( semTx ) };
        std::vector<std::shared_ptr<VlkBase>> gfxRecycle { std::move( cmdGfx ), std::move( semMip ) };
        gfxRecycle.insert( gfxRecycle.end(), std::make_move_iterator( chainViews.begin() ), std::make_move_iterator( chainViews.end() ) );
        gfxRecycle.emplace_back( m_image );
        device.GetGarbage()->Recycle( fenceMip, std::move( mipRecycle ) );
        device.GetGarbage()->Recycle( fenceGfx, std::move( gfxRecycle ) );
        fencesOut.emplace_back( std::move( fenceGfx ) );
        fencesOut.emplace_back( std::move( fenceMip ) );
    }
    else
    {
        std::vector<std::shared_ptr<VlkBase>> recycle { std::move( cmdMip ), std::move( semTx ) };
        recycle.insert( recycle.end(), std::make_move_iterator( chainViews.begin() ), std::make_move_iterator( chainViews.end() ) );
        recycle.emplace_back( m_image );
        device.GetGarbage()->Recycle( fenceMip, std::move( recycle ) );
        fencesOut.emplace_back( std::move( fenceMip ) );
    }
}

void Texture::WriteBarrier( VkCommandBuffer cmdbuf, uint32_t mip )
{
    ImageSync::Barrier( cmdbuf, *m_image,
        VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, VK_ACCESS_2_NONE,
        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, mip, 1 );
}

void Texture::ReadBarrier( VkCommandBuffer cmdbuf, uint32_t mipLevels )
{
    ImageSync::Barrier( cmdbuf, *m_image,
        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT,
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL,
        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, 0, mipLevels );
}

void Texture::ReadBarrierTx( VkCommandBuffer cmdbuf, uint32_t mipLevels, uint32_t trnQueue, uint32_t gfxQueue )
{
    ImageSync::Barrier( cmdbuf, *m_image,
        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
        0, 0,
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        trnQueue, gfxQueue, 0, mipLevels );
}

void Texture::ReadBarrierGfx( VkCommandBuffer cmdbuf, uint32_t mipLevels, uint32_t trnQueue, uint32_t gfxQueue )
{
    ImageSync::Barrier( cmdbuf, *m_image,
        VK_PIPELINE_STAGE_2_TRANSFER_BIT, 0,
        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT,
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL,
        trnQueue, gfxQueue, 0, mipLevels );
}
