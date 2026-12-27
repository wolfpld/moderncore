#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <string.h>
#include <vector>

#include "ImageView.hpp"
#include "ChunkSink.hpp"
#include "Orientation.hpp"
#include "TextureFormats.hpp"
#include "Selection.hpp"
#include "util/Bitmap.hpp"
#include "util/BitmapAnim.hpp"
#include "util/BitmapHdr.hpp"
#include "util/EmbedData.hpp"
#include "util/Logs.hpp"
#include "vulkan/VlkBuffer.hpp"
#include "vulkan/VlkCommandBuffer.hpp"
#include "vulkan/VlkDescriptorSetLayout.hpp"
#include "vulkan/VlkDevice.hpp"
#include "vulkan/VlkFence.hpp"
#include "vulkan/VlkPipeline.hpp"
#include "vulkan/VlkPipelineLayout.hpp"
#include "vulkan/VlkSampler.hpp"
#include "vulkan/VlkShader.hpp"
#include "vulkan/VlkShaderModule.hpp"
#include "vulkan/ext/GarbageChute.hpp"
#include "vulkan/ext/MipGen.hpp"
#include "vulkan/ext/Texture.hpp"
#include "TiledImage.hpp"
#include "vulkan/ext/Tracy.hpp"

#include "shader/NearestFrag.hpp"
#include "shader/NearestPqFrag.hpp"
#include "shader/SupersampleFrag.hpp"
#include "shader/SupersamplePqFrag.hpp"
#include "shader/TexturingAlphaFrag.hpp"
#include "shader/TexturingAlphaPqFrag.hpp"
#include "shader/TexturingVert.hpp"

struct ImageView::Vertex
{
    float x, y;
    float u, v;
};

struct PushConstant
{
    float screenSize[2];
    float div;
};

static bool ForceTiled()
{
    const char* env = getenv( "IV_FORCE_TILED" );
    return env != nullptr && strcmp( env, "0" ) != 0;
}

uint64_t ImageView::TileBudget() const
{
    constexpr uint64_t minBudget = 2ull << 30;
    const char* env = getenv( "IV_TILE_BUDGET" );
    if( env )
    {
        char* end = nullptr;
        const long long mib = strtoll( env, &end, 10 );
        if( end != env && *end == '\0' && mib >= 0 )
        {
            const uint64_t budget = uint64_t( std::min( mib, ( 1LL << 44 ) - 1 ) ) << 20;
            mclog( LogLevel::Info, "Tile budget: %zu MB (env)", size_t( budget >> 20 ) );
            return budget;
        }
    }
    const uint64_t freeBytes = m_device->FreeDeviceLocalBytes();
    const uint64_t budget = std::max( minBudget, freeBytes / 4 );
    mclog( LogLevel::Info, "Tile budget: %zu MB (free device-local %zu MB)", size_t( budget >> 20 ), size_t( freeBytes >> 20 ) );
    return budget;
}

ImageView::ImageView( GarbageChute& garbage, std::shared_ptr<VlkDevice> device, VkFormat format, const VkExtent2D& extent, float scale, Selection& selection )
    : m_garbage( garbage )
    , m_device( std::move( device ) )
    , m_mipGen( std::make_unique<MipGen>( *m_device ) )
    , m_forceTiled( ForceTiled() )
    , m_renderFormat( format )
    , m_extent( extent )
    , m_filteredNearest( false )
    , m_selection( selection )
    , m_scale( scale )
    , m_fitMode( FitMode::TooSmall )
{
    SetScale( scale, extent );

    VkSamplerCreateInfo samplerInfo = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_LINEAR,
        .minFilter = VK_FILTER_LINEAR,
        .mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .mipLodBias = TiledImage::lodBias,
        .maxLod = VK_LOD_CLAMP_NONE
    };
    m_samplerLinear = std::make_unique<VlkSampler>( *m_device, samplerInfo );

    samplerInfo.magFilter = VK_FILTER_NEAREST;
    samplerInfo.minFilter = VK_FILTER_NEAREST;
    m_samplerNearest = std::make_unique<VlkSampler>( *m_device, samplerInfo );

    m_imageInfo = {
        .sampler = *m_samplerLinear,
        .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
    };

    m_descWrite = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstBinding = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .pImageInfo = &m_imageInfo
    };


    Unembed( NearestFrag );
    Unembed( NearestPqFrag );
    Unembed( SupersampleFrag );
    Unembed( SupersamplePqFrag );
    Unembed( TexturingAlphaFrag );
    Unembed( TexturingAlphaPqFrag );
    Unembed( TexturingVert );

    auto NearestFragModule = std::make_shared<VlkShaderModule>( *m_device, *NearestFrag );
    auto NearestPqFragModule = std::make_shared<VlkShaderModule>( *m_device, *NearestPqFrag );
    auto SupersampleFragModule = std::make_shared<VlkShaderModule>( *m_device, *SupersampleFrag );
    auto SupersamplePqFragModule = std::make_shared<VlkShaderModule>( *m_device, *SupersamplePqFrag );
    auto TexturingAlphaFragModule = std::make_shared<VlkShaderModule>( *m_device, *TexturingAlphaFrag );
    auto TexturingAlphaPqFragModule = std::make_shared<VlkShaderModule>( *m_device, *TexturingAlphaPqFrag );
    auto TexturingVertModule = std::make_shared<VlkShaderModule>( *m_device, *TexturingVert );

    m_shaderMin[0] = std::make_shared<VlkShader>( std::array {
        VlkShader::Stage { TexturingVertModule, VK_SHADER_STAGE_VERTEX_BIT },
        VlkShader::Stage { SupersampleFragModule, VK_SHADER_STAGE_FRAGMENT_BIT }
    } );
    m_shaderMin[1] = std::make_shared<VlkShader>( std::array {
        VlkShader::Stage { TexturingVertModule, VK_SHADER_STAGE_VERTEX_BIT },
        VlkShader::Stage { SupersamplePqFragModule, VK_SHADER_STAGE_FRAGMENT_BIT }
    } );

    m_shaderExact[0] = std::make_shared<VlkShader>( std::array {
        VlkShader::Stage { TexturingVertModule, VK_SHADER_STAGE_VERTEX_BIT },
        VlkShader::Stage { TexturingAlphaFragModule, VK_SHADER_STAGE_FRAGMENT_BIT }
    } );
    m_shaderExact[1] = std::make_shared<VlkShader>( std::array {
        VlkShader::Stage { TexturingVertModule, VK_SHADER_STAGE_VERTEX_BIT },
        VlkShader::Stage { TexturingAlphaPqFragModule, VK_SHADER_STAGE_FRAGMENT_BIT }
    } );

    m_shaderNearest[0] = std::make_shared<VlkShader>( std::array {
        VlkShader::Stage { TexturingVertModule, VK_SHADER_STAGE_VERTEX_BIT },
        VlkShader::Stage { NearestFragModule, VK_SHADER_STAGE_FRAGMENT_BIT }
    } );
    m_shaderNearest[1] = std::make_shared<VlkShader>( std::array {
        VlkShader::Stage { TexturingVertModule, VK_SHADER_STAGE_VERTEX_BIT },
        VlkShader::Stage { NearestPqFragModule, VK_SHADER_STAGE_FRAGMENT_BIT }
    } );

    static constexpr std::array bindings = {
        VkDescriptorSetLayoutBinding { 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT }
    };
    constexpr VkDescriptorSetLayoutCreateInfo setLayoutInfo = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
        .bindingCount = bindings.size(),
        .pBindings = bindings.data()
    };
    m_setLayout = std::make_shared<VlkDescriptorSetLayout>( *m_device, setLayoutInfo );


    const std::array<VkDescriptorSetLayout, 1> sets = { *m_setLayout };
    static constexpr std::array pushConstantRange = {
        VkPushConstantRange {
            .stageFlags = VK_SHADER_STAGE_VERTEX_BIT,
            .offset = offsetof( PushConstant, screenSize ),
            .size = sizeof( float ) * 2
        },
        VkPushConstantRange {
            .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
            .offset = offsetof( PushConstant, div ),
            .size = sizeof( float )
        }
    };
    const VkPipelineLayoutCreateInfo pipelineLayoutInfo = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = sets.size(),
        .pSetLayouts = sets.data(),
        .pushConstantRangeCount = pushConstantRange.size(),
        .pPushConstantRanges = pushConstantRange.data()
    };
    m_pipelineLayout = std::make_shared<VlkPipelineLayout>( *m_device, pipelineLayoutInfo );
    CreatePipeline( format );


    constexpr uint16_t idata[] = { 0, 1, 2, 2, 3, 0 };
    constexpr VkBufferCreateInfo iinfo = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = sizeof( idata ),
        .usage = VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE
    };
    m_indexBuffer = std::make_shared<VlkBuffer>( *m_device, iinfo, VlkBuffer::PreferDevice | VlkBuffer::WillWrite );
    memcpy( m_indexBuffer->Ptr(), idata, sizeof( idata ) );
    m_indexBuffer->Flush();

    m_selection.SetImageView( this );
}

ImageView::~ImageView()
{
    if( m_anim )
    {
        std::vector<std::shared_ptr<VlkBase>> frames;
        frames.reserve( m_anim->frames.size() );
        for( auto& frame : m_anim->frames )
        {
            if( frame.texture ) frames.push_back( std::move( frame.texture ) );
        }
        m_anim.reset();
        if( !frames.empty() ) m_garbage.Recycle( std::move( frames ) );
    }

    m_garbage.Recycle( {
        std::move( m_pipelineMin ),
        std::move( m_pipelineExact ),
        std::move( m_pipelineNearest ),
        std::move( m_pipelineLayout ),
        std::move( m_setLayout ),
        std::move( m_shaderMin[0] ),
        std::move( m_shaderMin[1] ),
        std::move( m_shaderExact[0] ),
        std::move( m_shaderExact[1] ),
        std::move( m_shaderNearest[0] ),
        std::move( m_shaderNearest[1] ),
        std::move( m_vertexBuffer ),
        std::move( m_indexBuffer ),
        std::move( m_texture ),
        std::move( m_tiled ),
        std::move( m_samplerLinear ),
        std::move( m_samplerNearest ),
    } );
}

void ImageView::Render( VlkCommandBuffer& cmdbuf, const VkExtent2D& extent )
{
    CheckPanic( m_texture || m_tiled || m_anim, "No texture" );

    if( m_tiled )
    {
        m_tiled->Render( cmdbuf, extent, m_imgOrigin, m_imgScale, m_div, m_filteredNearest, *m_samplerLinear, *m_samplerNearest );
        return;
    }

    const VkViewport viewport = {
        .width = float( extent.width ),
        .height = float( extent.height )
    };
    const VkRect2D scissor = {
        .extent = extent
    };

    const PushConstant pushConstant = {
        float( extent.width ),
        float( extent.height ),
        m_div
    };

    const std::array<VkBuffer, 1> vertexBuffers = { *m_vertexBuffer };
    constexpr std::array<VkDeviceSize, 1> offsets = { 0 };

    ZoneVk( *m_device, cmdbuf, "ImageView", true );
    if( m_imgScale >= 1 )
    {
        if( m_filteredNearest )
        {
            vkCmdBindPipeline( cmdbuf, VK_PIPELINE_BIND_POINT_GRAPHICS, *m_pipelineNearest );
        }
        else
        {
            vkCmdBindPipeline( cmdbuf, VK_PIPELINE_BIND_POINT_GRAPHICS, *m_pipelineExact );
        }
    }
    else
    {
        vkCmdBindPipeline( cmdbuf, VK_PIPELINE_BIND_POINT_GRAPHICS, *m_pipelineMin );
    }
    vkCmdPushConstants( cmdbuf, *m_pipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, offsetof( PushConstant, screenSize ), sizeof( float ) * 2, &pushConstant );
    vkCmdPushConstants( cmdbuf, *m_pipelineLayout, VK_SHADER_STAGE_FRAGMENT_BIT, offsetof( PushConstant, div ), sizeof( float ), &pushConstant.div );
    vkCmdSetViewport( cmdbuf, 0, 1, &viewport );
    vkCmdSetScissor( cmdbuf, 0, 1, &scissor );
    vkCmdBindVertexBuffers( cmdbuf, 0, 1, vertexBuffers.data(), offsets.data() );
    vkCmdBindIndexBuffer( cmdbuf, *m_indexBuffer, 0, VK_INDEX_TYPE_UINT16 );
    vkCmdPushDescriptorSet( cmdbuf, VK_PIPELINE_BIND_POINT_GRAPHICS, *m_pipelineLayout, 0, 1, &m_descWrite );
    vkCmdDrawIndexed( cmdbuf, 6, 1, 0, 0, 0 );
}

void ImageView::PrepareRender( const VkExtent2D& extent )
{
    if( m_tiled ) m_tiled->Prepare( m_imgOrigin, m_imgScale, extent );
}

void ImageView::Resize( const VkExtent2D& extent )
{
    const auto dx = int32_t( extent.width - m_extent.width );
    const auto dy = int32_t( extent.height - m_extent.height );
    if( dx == 0 && dy == 0 ) return;

    if( m_fitMode == FitMode::TooSmall )
    {
        FitToExtent( extent );
    }
    else if( m_fitMode == FitMode::Always )
    {
        FitToWindow( extent );
    }
    else
    {
        m_extent = extent;
        m_imgOrigin.x += dx / 2.f;
        m_imgOrigin.y += dy / 2.f;
    }

    UpdateVertexBuffer();
}

std::shared_ptr<ImageModel> ImageView::SetBitmap( const std::shared_ptr<Bitmap>& bitmap, TaskDispatch& td, bool newBitmap, uint64_t expectedGeneration )
{
    if( expectedGeneration != anyGeneration && expectedGeneration != ModelGeneration() )
    {
        mclog( LogLevel::Debug, "Stale image update dropped (model changed since selection)" );
        return {};
    }
    if( newBitmap ) m_selection.AbortDrag();

    if( !bitmap )
    {
        std::lock_guard lock( m_lock );
        Cleanup();
        return {};
    }

    const uint32_t maxDim = m_device->GetPhysicalDevice()->Properties().limits.maxImageDimension2D;
    if( m_forceTiled || std::max( bitmap->Width(), bitmap->Height() ) > maxDim )
    {
        const VkFormat buildFormat = RenderFormat();
        auto tiled = std::make_shared<TiledImage>( *m_device, m_garbage, bitmap, SdrFormat, TileBudget(), buildFormat, &td );

        std::lock_guard lock( m_lock );
        if( expectedGeneration != anyGeneration && expectedGeneration != m_generation )
        {
            mclog( LogLevel::Debug, "Stale image update dropped (model changed during rebuild)" );
            return {};
        }
        const int orientation = Orientation::Normalize( bitmap->Orientation() );
        const uint32_t displayW = Orientation::DisplayWidth( bitmap->Width(), bitmap->Height(), orientation );
        const uint32_t displayH = Orientation::DisplayHeight( bitmap->Width(), bitmap->Height(), orientation );
        Cleanup();
        m_tiled = std::move( tiled );
        m_orientation = orientation;
        if( m_renderFormat != buildFormat ) m_tiled->FormatChange( m_renderFormat );
        if( newBitmap )
        {
            m_bitmapExtent = { displayW, displayH };
            FitToExtent( m_extent );
        }
        else
        {
            CheckPanic( m_bitmapExtent.width == displayW && m_bitmapExtent.height == displayH, "Bitmap size changed, but newBitmap is false" );
            UpdateVertexBuffer();
        }
        return m_tiled;
    }

    std::vector<std::shared_ptr<VlkFence>> texFences;
    auto texture = std::make_shared<Texture>( *m_device, *bitmap, SdrFormat, true, texFences, &td, m_mipGen.get() );
    for( auto& fence : texFences ) fence->Wait();

    SetTexture( texture, bitmap->Width(), bitmap->Height(), Orientation::Normalize( bitmap->Orientation() ), newBitmap );
    return texture;
}

std::shared_ptr<ImageModel> ImageView::SetBitmap( const std::shared_ptr<BitmapHdr>& bitmap, TaskDispatch& td, bool newBitmap, uint64_t expectedGeneration )
{
    if( expectedGeneration != anyGeneration && expectedGeneration != ModelGeneration() )
    {
        mclog( LogLevel::Debug, "Stale image update dropped (model changed since selection)" );
        return {};
    }
    if( newBitmap ) m_selection.AbortDrag();

    if( !bitmap )
    {
        std::lock_guard lock( m_lock );
        Cleanup();
        return {};
    }

    const uint32_t maxDim = m_device->GetPhysicalDevice()->Properties().limits.maxImageDimension2D;
    if( m_forceTiled || std::max( bitmap->Width(), bitmap->Height() ) > maxDim )
    {
        const VkFormat buildFormat = RenderFormat();
        auto tiled = std::make_shared<TiledImage>( *m_device, m_garbage, bitmap, HdrFormat, TileBudget(), buildFormat, &td );

        std::lock_guard lock( m_lock );
        if( expectedGeneration != anyGeneration && expectedGeneration != m_generation )
        {
            mclog( LogLevel::Debug, "Stale image update dropped (model changed during rebuild)" );
            return {};
        }
        const int orientation = Orientation::Normalize( bitmap->Orientation() );
        const uint32_t displayW = Orientation::DisplayWidth( bitmap->Width(), bitmap->Height(), orientation );
        const uint32_t displayH = Orientation::DisplayHeight( bitmap->Width(), bitmap->Height(), orientation );
        Cleanup();
        m_tiled = std::move( tiled );
        m_orientation = orientation;
        if( m_renderFormat != buildFormat ) m_tiled->FormatChange( m_renderFormat );
        if( newBitmap )
        {
            m_bitmapExtent = { displayW, displayH };
            FitToExtent( m_extent );
        }
        else
        {
            CheckPanic( m_bitmapExtent.width == displayW && m_bitmapExtent.height == displayH, "Bitmap size changed, but newBitmap is false" );
            UpdateVertexBuffer();
        }
        return m_tiled;
    }

    std::vector<std::shared_ptr<VlkFence>> texFences;
    auto texture = std::make_shared<Texture>( *m_device, *bitmap, HdrFormat, true, texFences, &td, m_mipGen.get() );
    for( auto& fence : texFences ) fence->Wait();

    SetTexture( texture, bitmap->Width(), bitmap->Height(), Orientation::Normalize( bitmap->Orientation() ), newBitmap );
    return texture;
}

std::shared_ptr<ImageView::AnimationState> ImageView::BuildAnimation( const BitmapAnim& anim, TaskDispatch& td, uint32_t width, uint32_t height )
{
    auto animation = std::make_shared<AnimationState>();
    animation->frames.reserve( anim.FrameCount() );

    std::vector<std::shared_ptr<VlkFence>> fences;
    for( size_t i = 0; i < anim.FrameCount(); i++ )
    {
        const auto& frame = anim.GetFrame( i );
        if( !frame.bmp || frame.bmp->Width() != width || frame.bmp->Height() != height )
        {
            mclog( LogLevel::Error, "Animation frame %zu has mismatched or invalid size", i );
            return {};
        }

        auto texture = std::make_shared<Texture>( *m_device, *frame.bmp, SdrFormat, true, fences, &td, m_mipGen.get() );
        animation->frames.push_back( { std::move( texture ), frame.delay_us } );
    }
    for( auto& fence : fences ) fence->Wait();
    return animation;
}

std::shared_ptr<ImageModel> ImageView::SetAnimation( std::shared_ptr<BitmapAnim> anim, TaskDispatch& td, bool newBitmap )
{
    if( !anim || anim->FrameCount() < 2 ) return {};

    const auto& first = anim->GetFrame( 0 );
    if( !first.bmp ) return {};
    const uint32_t width = first.bmp->Width();
    const uint32_t height = first.bmp->Height();
    if( width == 0 || height == 0 ) return {};

    const uint32_t maxDim = m_device->GetPhysicalDevice()->Properties().limits.maxImageDimension2D;
    if( m_forceTiled || std::max( width, height ) > maxDim )
    {
        mclog( LogLevel::Warning, "Animation too large for texture path: %ux%u", width, height );
        return {};
    }

    const uint64_t frameBytes = uint64_t( width ) * height * 4 * 4 / 3;
    if( uint64_t( anim->FrameCount() ) * frameBytes > TileBudget() )
    {
        mclog( LogLevel::Warning, "Animation exceeds texture budget: %zu frames at %ux%u", anim->FrameCount(), width, height );
        return {};
    }

    auto animation = BuildAnimation( *anim, td, width, height );
    if( !animation ) return {};

    const int orientation = Orientation::Normalize( first.bmp->Orientation() );
    const uint32_t displayW = Orientation::DisplayWidth( width, height, orientation );
    const uint32_t displayH = Orientation::DisplayHeight( width, height, orientation );

    m_selection.AbortDrag();
    std::lock_guard lock( m_lock );
    Cleanup();

    m_orientation = orientation;
    m_anim = std::move( animation );
    m_imageInfo.imageView = *m_anim->frames[0].texture;
    if( newBitmap )
    {
        m_bitmapExtent = { displayW, displayH };
        FitToExtent( m_extent );
    }
    else
    {
        CheckPanic( m_bitmapExtent.width == displayW && m_bitmapExtent.height == displayH, "Bitmap size changed, but newBitmap is false" );
        UpdateVertexBuffer();
    }
    return m_anim->frames[0].texture;
}

std::shared_ptr<ImageModel> ImageView::ReplaceAnimation( std::shared_ptr<BitmapAnim> anim, TaskDispatch& td, uint64_t expectedGeneration )
{
    if( expectedGeneration != anyGeneration && expectedGeneration != ModelGeneration() )
    {
        mclog( LogLevel::Debug, "Stale animation update dropped (model changed since selection)" );
        return {};
    }
    if( !anim || anim->FrameCount() < 2 ) return {};

    const auto& first = anim->GetFrame( 0 );
    if( !first.bmp ) return {};
    const uint32_t width = first.bmp->Width();
    const uint32_t height = first.bmp->Height();
    if( width == 0 || height == 0 ) return {};
    const int orientation = Orientation::Normalize( first.bmp->Orientation() );
    const uint32_t displayW = Orientation::DisplayWidth( width, height, orientation );
    const uint32_t displayH = Orientation::DisplayHeight( width, height, orientation );

    {
        std::lock_guard lock( m_lock );
        if( expectedGeneration != anyGeneration && expectedGeneration != m_generation )
        {
            mclog( LogLevel::Debug, "Stale animation update dropped (model changed since selection)" );
            return {};
        }
        if( m_bitmapExtent.width != displayW || m_bitmapExtent.height != displayH ) return {};
    }

    if( m_forceTiled ) return {};

    const uint64_t frameBytes = uint64_t( width ) * height * 4 * 4 / 3;
    if( uint64_t( anim->FrameCount() ) * frameBytes > TileBudget() )
    {
        mclog( LogLevel::Warning, "Animation exceeds texture budget: %zu frames at %ux%u", anim->FrameCount(), width, height );
        return {};
    }

    auto animation = BuildAnimation( *anim, td, width, height );
    if( !animation ) return {};

    std::lock_guard lock( m_lock );
    if( expectedGeneration != anyGeneration && expectedGeneration != m_generation ) return {};
    if( m_bitmapExtent.width != displayW || m_bitmapExtent.height != displayH ) return {};

    const uint32_t current = m_anim ? m_anim->current : 0;
    Cleanup();
    m_orientation = orientation;
    m_anim = std::move( animation );
    m_anim->current = current % m_anim->frames.size();
    m_imageInfo.imageView = *m_anim->frames[m_anim->current].texture;
    UpdateVertexBuffer();
    return m_anim->frames[m_anim->current].texture;
}

bool ImageView::AdvanceAnimation()
{
    if( !m_anim || m_anim->frames.size() <= 1 ) return false;

    const uint32_t count = uint32_t( m_anim->frames.size() );
    m_anim->current = ( m_anim->current + 1 ) % count;
    m_imageInfo.imageView = *m_anim->frames[m_anim->current].texture;
    return true;
}

uint32_t ImageView::AnimationDelayMs() const
{
    if( !m_anim || m_anim->frames.empty() ) return 0;

    const uint32_t delayUs = m_anim->frames[m_anim->current].delayUs;
    return std::max<uint32_t>( 1, uint32_t( ( uint64_t( delayUs ) + 999 ) / 1000 ) );
}

std::shared_ptr<ImageModel> ImageView::SetChunked( std::shared_ptr<Texture> texture, std::vector<std::shared_ptr<VlkFence>> fences, uint32_t width, uint32_t height, int orientation, bool newBitmap )
{
    m_selection.AbortDrag();
    for( auto& fence : fences ) fence->Wait();
    SetTexture( std::move( texture ), width, height, orientation, newBitmap );
    return GetImage();
}

std::function<std::unique_ptr<TextureChunkSink>()> ImageView::ChunkSinkFactory()
{
    static const bool rowsDisabled = []
    {
        const char* env = getenv( "IV_NOROWS" );
        return env && strcmp( env, "0" ) != 0;
    }();
    if( rowsDisabled || m_forceTiled ) return {};
    auto* device = m_device.get();
    auto* mipGen = m_mipGen.get();
    if( !device || !mipGen ) return {};
    const uint32_t maxDim = device->GetPhysicalDevice()->Properties().limits.maxImageDimension2D;
    return [device, mipGen, maxDim] { return std::make_unique<TextureChunkSink>( *device, mipGen, maxDim ); };
}

void ImageView::SetTexture( std::shared_ptr<Texture> texture, uint32_t width, uint32_t height, int orientation, bool newBitmap )
{
    std::lock_guard lock( m_lock );
    Cleanup();

    std::swap( m_texture, texture );
    m_imageInfo.imageView = *m_texture;

    orientation = Orientation::Normalize( orientation );
    m_orientation = orientation;
    const uint32_t displayW = Orientation::DisplayWidth( width, height, orientation );
    const uint32_t displayH = Orientation::DisplayHeight( width, height, orientation );

    if( newBitmap )
    {
        m_bitmapExtent = { displayW, displayH };
        FitToExtent( m_extent );
    }
    else
    {
        CheckPanic( m_bitmapExtent.width == displayW && m_bitmapExtent.height == displayH, "Bitmap size changed, but newBitmap is false" );
        UpdateVertexBuffer();
    }
}

std::shared_ptr<ImageModel> ImageView::GetImage()
{
    std::lock_guard lock( m_lock );
    if( m_anim ) return m_anim->frames[m_anim->current].texture;
    if( m_tiled ) return m_tiled;
    return m_texture;
}

std::shared_ptr<BitmapAnim> ImageView::SnapshotAnimation()
{
    std::vector<std::shared_ptr<Texture>> textures;
    std::vector<uint32_t> delays;
    {
        std::lock_guard lock( m_lock );
        if( !m_anim ) return {};
        textures.reserve( m_anim->frames.size() );
        delays.reserve( m_anim->frames.size() );
        for( const auto& frame : m_anim->frames )
        {
            textures.push_back( frame.texture );
            delays.push_back( frame.delayUs );
        }
    }

    auto anim = std::make_shared<BitmapAnim>( uint32_t( textures.size() ) );
    for( size_t i = 0; i < textures.size(); i++ )
    {
        auto bmp = textures[i]->ReadbackSdr( *m_device );
        if( !bmp ) return {};
        anim->AddFrame( std::move( bmp ), delays[i] );
    }
    return anim;
}

std::pair<std::shared_ptr<ImageModel>, uint64_t> ImageView::SnapshotModel()
{
    std::lock_guard lock( m_lock );
    if( m_anim ) return { m_anim->frames[m_anim->current].texture, m_generation };
    return { m_tiled ? std::shared_ptr<ImageModel>( m_tiled ) : m_texture, m_generation };
}

void ImageView::SetScale( float scale, const VkExtent2D& extent )
{
    const auto ratio = scale / m_scale;
    m_scale = scale;
    m_extent = extent;
    m_div = 1.f / 8.f / scale;
    if( !HasBitmap() ) return;

    m_imgOrigin.x *= ratio;
    m_imgOrigin.y *= ratio;
    SetImgScale( m_imgScale * ratio );
    UpdateVertexBuffer();
}

void ImageView::FormatChange( VkFormat format )
{
    m_renderFormat = format;
    m_garbage.Recycle( {
        std::move( m_pipelineMin ),
        std::move( m_pipelineExact ),
        std::move( m_pipelineNearest )
    } );
    CreatePipeline( format );
    if( m_tiled ) m_tiled->FormatChange( format );
}

void ImageView::FitToExtent( const VkExtent2D& extent )
{
    m_fitMode = FitMode::TooSmall;
    m_extent = extent;

    if( m_bitmapExtent.width <= extent.width &&
        m_bitmapExtent.height <= extent.height )
    {
        m_imgOrigin = {
            float( extent.width - m_bitmapExtent.width ) / 2,
            float( extent.height - m_bitmapExtent.height ) / 2
        };
        SetImgScale( 1 );
    }
    else
    {
        const auto ratioWidth = float( extent.width ) / m_bitmapExtent.width;
        const auto ratioHeight = float( extent.height ) / m_bitmapExtent.height;
        const auto scale = std::min( ratioWidth, ratioHeight );
        m_imgOrigin = {
            float( extent.width - m_bitmapExtent.width * scale ) / 2,
            float( extent.height - m_bitmapExtent.height * scale ) / 2
        };
        SetImgScale( scale );
    }
    UpdateVertexBuffer();
}

void ImageView::FitToWindow( const VkExtent2D& extent )
{
    m_fitMode = FitMode::Always;
    m_extent = extent;

    const auto ratioWidth = float( extent.width ) / m_bitmapExtent.width;
    const auto ratioHeight = float( extent.height ) / m_bitmapExtent.height;
    const auto scale = std::min( ratioWidth, ratioHeight );
    m_imgOrigin = {
        float( extent.width - m_bitmapExtent.width * scale ) / 2,
        float( extent.height - m_bitmapExtent.height * scale ) / 2
    };
    SetImgScale( scale );

    UpdateVertexBuffer();
}

void ImageView::FitPixelPerfect( const VkExtent2D& extent, uint32_t zoom, const Vector2<float>* focus )
{
    m_fitMode = FitMode::None;
    m_extent = extent;
    if( focus )
    {
        m_imgOrigin.x = focus->x + ( m_imgOrigin.x - focus->x ) * zoom / m_imgScale;
        m_imgOrigin.y = focus->y + ( m_imgOrigin.y - focus->y ) * zoom / m_imgScale;
    }
    else
    {
        m_imgOrigin.x = ( (float)extent.width - m_bitmapExtent.width * zoom ) / 2;
        m_imgOrigin.y = ( (float)extent.height - m_bitmapExtent.height * zoom ) / 2;
    }
    SetImgScale( zoom );
    if( focus ) ClampImagePosition();
    UpdateVertexBuffer();
}

void ImageView::Pan( const Vector2<float>& delta )
{
    m_fitMode = FitMode::None;
    m_imgOrigin += delta;
    ClampImagePosition();
    UpdateVertexBuffer();
}

void ImageView::Zoom( const Vector2<float>& focus, float factor )
{
    m_fitMode = FitMode::None;
    const auto oldScale = m_imgScale;
    SetImgScale( std::clamp( m_imgScale * factor, 1.f / 128.f, 128.f ) );
    m_imgOrigin.x = focus.x + ( m_imgOrigin.x - focus.x ) * m_imgScale / oldScale;
    m_imgOrigin.y = focus.y + ( m_imgOrigin.y - focus.y ) * m_imgScale / oldScale;
    ClampImagePosition();
    UpdateVertexBuffer();
}

void ImageView::ClampImagePosition()
{
    m_imgOrigin.x = std::clamp( m_imgOrigin.x, m_extent.width / 2.f - m_bitmapExtent.width * m_imgScale, m_extent.width / 2.f );
    m_imgOrigin.y = std::clamp( m_imgOrigin.y, m_extent.height / 2.f - m_bitmapExtent.height * m_imgScale, m_extent.height / 2.f );
}

void ImageView::SetImgScale( float scale )
{
    if( scale >= 0.999f && std::abs( scale - std::round( scale ) ) < 0.01f )
    {
        scale = std::round( scale );
        m_filteredNearest = false;
        m_imageInfo.sampler = *m_samplerNearest;
    }
    else
    {
        m_filteredNearest = true;
        m_imageInfo.sampler = *m_samplerLinear;
    }

    m_imgScale = scale;
}

void ImageView::CreatePipeline( VkFormat format )
{
    static constexpr VkVertexInputBindingDescription vertexBindingDescription = {
        .binding = 0,
        .stride = sizeof( Vertex ),
        .inputRate = VK_VERTEX_INPUT_RATE_VERTEX
    };
    static constexpr std::array vertexAttributeDescription = {
        VkVertexInputAttributeDescription { 0, 0, VK_FORMAT_R32G32_SFLOAT, offsetof( Vertex, x ) },
        VkVertexInputAttributeDescription { 1, 0, VK_FORMAT_R32G32_SFLOAT, offsetof( Vertex, u ) }
    };
    constexpr VkPipelineVertexInputStateCreateInfo vertexInputInfo = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 1,
        .pVertexBindingDescriptions = &vertexBindingDescription,
        .vertexAttributeDescriptionCount = vertexAttributeDescription.size(),
        .pVertexAttributeDescriptions = vertexAttributeDescription.data()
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
    const std::array colorAttachmentFormats = {
        format
    };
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
        .dynamicStateCount = dynamicStateList.size(),
        .pDynamicStates = dynamicStateList.data()
    };
    const bool pq = format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 || format == VK_FORMAT_A2R10G10B10_UNORM_PACK32;
    VkGraphicsPipelineCreateInfo pipelineInfo = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = &rendering,
        .stageCount = pq ? m_shaderMin[1]->GetStageCount() : m_shaderMin[0]->GetStageCount(),
        .pStages = pq ? m_shaderMin[1]->GetStages() : m_shaderMin[0]->GetStages(),
        .pVertexInputState = &vertexInputInfo,
        .pInputAssemblyState = &inputAssembly,
        .pViewportState = &viewportState,
        .pRasterizationState = &rasterizer,
        .pMultisampleState = &multisampling,
        .pColorBlendState = &colorBlending,
        .pDynamicState = &dynamicState,
        .layout = *m_pipelineLayout,
    };
    m_pipelineMin = std::make_shared<VlkPipeline>( *m_device, pipelineInfo );

    pipelineInfo.stageCount = pq ? m_shaderExact[1]->GetStageCount() : m_shaderExact[0]->GetStageCount();
    pipelineInfo.pStages = pq ? m_shaderExact[1]->GetStages() : m_shaderExact[0]->GetStages();
    m_pipelineExact = std::make_shared<VlkPipeline>( *m_device, pipelineInfo );

    pipelineInfo.stageCount = pq ? m_shaderNearest[1]->GetStageCount() : m_shaderNearest[0]->GetStageCount();
    pipelineInfo.pStages = pq ? m_shaderNearest[1]->GetStages() : m_shaderNearest[0]->GetStages();
    m_pipelineNearest = std::make_shared<VlkPipeline>( *m_device, pipelineInfo );
}

void ImageView::Cleanup()
{
    m_generation++;
    std::vector<std::shared_ptr<VlkBase>> dead;
    if( m_texture ) dead.push_back( std::move( m_texture ) );
    if( m_tiled ) dead.push_back( std::move( m_tiled ) );
    if( m_anim )
    {
        for( auto& frame : m_anim->frames )
        {
            if( frame.texture ) dead.push_back( std::move( frame.texture ) );
        }
        m_anim.reset();
    }
    if( m_vertexBuffer ) dead.push_back( std::move( m_vertexBuffer ) );
    if( !dead.empty() ) m_garbage.Recycle( std::move( dead ) );
}

std::array<ImageView::Vertex, 4> ImageView::SetupVertexBuffer() const
{
    float x0 = std::floor( m_imgOrigin.x );
    float y0 = std::floor( m_imgOrigin.y );
    float x1 = std::round( x0 + m_bitmapExtent.width * m_imgScale );
    float y1 = std::round( y0 + m_bitmapExtent.height * m_imgScale );

    float u0x, u0y, u1x, u1y, u2x, u2y, u3x, u3y;
    Orientation::MapUv( m_orientation, 0, 0, u0x, u0y );
    Orientation::MapUv( m_orientation, 1, 0, u1x, u1y );
    Orientation::MapUv( m_orientation, 1, 1, u2x, u2y );
    Orientation::MapUv( m_orientation, 0, 1, u3x, u3y );

    return { {
        { x0, y0, u0x, u0y },
        { x1, y0, u1x, u1y },
        { x1, y1, u2x, u2y },
        { x0, y1, u3x, u3y }
    } };
}

void ImageView::UpdateVertexBuffer()
{
    constexpr VkBufferCreateInfo vinfo = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = sizeof( Vertex ) * 4,
        .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE
    };
    auto vb = std::make_shared<VlkBuffer>( *m_device, vinfo, VlkBuffer::PreferDevice | VlkBuffer::WillWrite );

    const auto vdata = SetupVertexBuffer();
    memcpy( vb->Ptr(), vdata.data(), sizeof( Vertex ) * 4 );
    vb->Flush();

    if( m_vertexBuffer ) m_garbage.Recycle( std::move( m_vertexBuffer ) );
    std::swap( m_vertexBuffer, vb );

    if( m_selection.IsActive() ) m_selection.UpdateVertexBuffer();
}
