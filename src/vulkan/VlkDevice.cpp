#include <array>
#include <algorithm>
#include <cstdlib>
#include <format>
#include <ranges>
#include <string.h>
#include <tracy/Tracy.hpp>
#include <vector>

#include "VlkCommandBuffer.hpp"
#include "VlkCommandPool.hpp"
#include "VlkDevice.hpp"
#include "VlkError.hpp"
#include "VlkFence.hpp"
#include "VlkGarbage.hpp"
#include "VlkInstance.hpp"
#include "VlkPhysicalDevice.hpp"
#include "vulkan/VlkStagingRing.hpp"
#include "vulkan/ext/Tracy.hpp"

constexpr size_t maxPooledFences = 64;

VlkDevice::VlkDevice( VlkInstance& instance, std::shared_ptr<VlkPhysicalDevice> physDev, int flags, VkSurfaceKHR presentSurface )
    : m_physDev( std::move( physDev ) )
    , m_garbage( std::make_shared<VlkGarbage>() )
    , m_queueInfo {}
    , m_queue {}
{
    ZoneScoped;
    ZoneVkDevice( m_physDev );

    CheckPanic( flags & ( RequireGraphic | RequireCompute ), "Requested Device without graphic and compute queues." );

    auto& qfp = m_physDev->QueueFamilyProperties();
    const auto sz = uint32_t( qfp.size() );

    bool presentOnGraphicsQueue = false;
    std::vector<VkBool32> presentSupport( sz );
    if( flags & RequirePresent )
    {
        if( presentSurface )
        {
            for( size_t i=0; i<sz; i++ )
            {
                vkGetPhysicalDeviceSurfaceSupportKHR( *m_physDev, uint32_t( i ), presentSurface, &presentSupport[i] );
            }
        }
        else
        {
            mclog( LogLevel::Debug, "No present surface provided, assuming all queues support present." );
            std::ranges::fill( presentSupport, VK_TRUE );
        }
    }

    if( flags & RequireGraphic )
    {
        CheckPanic( m_physDev->IsGraphicCapable(), "Requested Device with graphic queue, but it does not has any graphic queues." );
        uint32_t idx = sz;
        if( flags & RequirePresent )
        {
            if( flags & RequireCompute )
            {
                for( idx=0; idx<sz; idx++ )
                {
                    if(  ( qfp[idx].queueFlags & VK_QUEUE_GRAPHICS_BIT ) &&
                        !( qfp[idx].queueFlags & VK_QUEUE_COMPUTE_BIT  ) &&
                        presentSupport[idx] )
                    {
                        presentOnGraphicsQueue = true;
                        break;
                    }
                }
            }
            if( idx == sz )
            {
                for( idx=0; idx<sz; idx++ )
                {
                    if( ( qfp[idx].queueFlags & VK_QUEUE_GRAPHICS_BIT ) &&
                        presentSupport[idx] )
                    {
                        presentOnGraphicsQueue = true;
                        break;
                    }
                }
            }
        }
        if( idx == sz && ( flags & RequireCompute ) )
        {
            for( idx=0; idx<sz; idx++ )
            {
                if(  ( qfp[idx].queueFlags & VK_QUEUE_GRAPHICS_BIT ) &&
                    !( qfp[idx].queueFlags & VK_QUEUE_COMPUTE_BIT  ) )
                {
                    break;
                }
            }
        }
        if( idx == sz )
        {
            for( idx=0; idx<sz; idx++ )
            {
                if( ( qfp[idx].queueFlags & VK_QUEUE_GRAPHICS_BIT ) )
                {
                    break;
                }
            }
        }
        CheckPanic( idx != sz, "Requested Device with graphic queue, but it does not has any graphic queues." );
        m_queueInfo[(int)QueueType::Graphic].idx = idx;
    }

    if( flags & RequireCompute )
    {
        CheckPanic( m_physDev->IsComputeCapable(), "Requested Device with compute queue, but it does not has any compute queues." );
        uint32_t idx;
        for( idx=0; idx<sz; idx++ )
        {
            if( ( (int)idx != m_queueInfo[(int)QueueType::Graphic].idx ) &&
                ( qfp[idx].queueFlags & VK_QUEUE_COMPUTE_BIT ) )
            {
                break;
            }
        }
        if( idx == sz )
        {
            for( idx=0; idx<sz; idx++ )
            {
                if( ( qfp[idx].queueFlags & VK_QUEUE_COMPUTE_BIT ) )
                {
                    break;
                }
            }
        }
        m_queueInfo[(int)QueueType::Compute].idx = idx;
    }

    // Always want transfer queue
    {
        uint32_t idx;
        for( idx=0; idx<sz; idx++ )
        {
            if( ( (int)idx != m_queueInfo[(int)QueueType::Graphic].idx ) &&
                ( (int)idx != m_queueInfo[(int)QueueType::Compute].idx ) &&
                ( qfp[idx].queueFlags & ( VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT ) ) &&
                qfp[idx].minImageTransferGranularity.height != 0 )
            {
                break;
            }
        }
        if( idx == sz )
        {
            for( idx=0; idx<sz; idx++ )
            {
                if( ( qfp[idx].queueFlags & ( VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT ) ) &&
                    qfp[idx].minImageTransferGranularity.height != 0 )
                {
                    break;
                }
            }
        }
        m_queueInfo[(int)QueueType::Transfer].idx = idx;
    }

    if( flags & RequirePresent )
    {
        if( presentOnGraphicsQueue )
        {
            m_queueInfo[(int)QueueType::Present].idx = m_queueInfo[(int)QueueType::Graphic].idx;
        }
        else
        {
            uint32_t idx;
            for( idx=0; idx<sz; idx++ )
            {
                if( presentSupport[idx] )
                {
                    if( m_queueInfo[(int)QueueType::Compute].idx == idx ) continue;
                    if( m_queueInfo[(int)QueueType::Transfer].idx == idx ) continue;

                    m_queueInfo[(int)QueueType::Present].idx = idx;
                    break;
                }
            }
            if( idx == sz )
            {
                for( idx=0; idx<sz; idx++ )
                {
                    if( presentSupport[idx] )
                    {
                        m_queueInfo[(int)QueueType::Present].idx = idx;
                        break;
                    }
                }
            }
        }
    }

    if( m_queueInfo[(int)QueueType::Graphic].idx != -1 )
    {
        if( m_queueInfo[(int)QueueType::Graphic].idx == m_queueInfo[(int)QueueType::Compute].idx )
        {
            m_queueInfo[(int)QueueType::Graphic].shareCompute = true;
            m_queueInfo[(int)QueueType::Compute].shareGraphic = true;
        }
        if( m_queueInfo[(int)QueueType::Graphic].idx == m_queueInfo[(int)QueueType::Transfer].idx )
        {
            m_queueInfo[(int)QueueType::Graphic].shareTransfer = true;
            m_queueInfo[(int)QueueType::Transfer].shareGraphic = true;
        }
        if( m_queueInfo[(int)QueueType::Graphic].idx == m_queueInfo[(int)QueueType::Present].idx )
        {
            m_queueInfo[(int)QueueType::Graphic].sharePresent = true;
            m_queueInfo[(int)QueueType::Present].shareGraphic = true;
        }
    }

    if( m_queueInfo[(int)QueueType::Compute].idx != -1 )
    {
        if( m_queueInfo[(int)QueueType::Compute].idx == m_queueInfo[(int)QueueType::Transfer].idx )
        {
            m_queueInfo[(int)QueueType::Compute].shareTransfer = true;
            m_queueInfo[(int)QueueType::Transfer].shareCompute = true;
        }
        if( m_queueInfo[(int)QueueType::Compute].idx == m_queueInfo[(int)QueueType::Present].idx )
        {
            m_queueInfo[(int)QueueType::Compute].sharePresent = true;
            m_queueInfo[(int)QueueType::Present].shareCompute = true;
        }
    }

    if( m_queueInfo[(int)QueueType::Transfer].idx != -1 )
    {
        if( m_queueInfo[(int)QueueType::Transfer].idx == m_queueInfo[(int)QueueType::Present].idx )
        {
            m_queueInfo[(int)QueueType::Transfer].sharePresent = true;
            m_queueInfo[(int)QueueType::Present].shareTransfer = true;
        }
    }

    constexpr float queuePriority = 1.0;
    std::vector<VkDeviceQueueCreateInfo> queueCreate;

    if( m_queueInfo[(int)QueueType::Graphic].idx >= 0 )
    {
        const VkDeviceQueueCreateInfo qi = {
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = (uint32_t)m_queueInfo[(int)QueueType::Graphic].idx,
            .queueCount = 1,
            .pQueuePriorities = &queuePriority
        };
        queueCreate.emplace_back( qi );
    }

    if(  ( m_queueInfo[(int)QueueType::Compute].idx >= 0 ) &&
        !( m_queueInfo[(int)QueueType::Compute].shareGraphic ) )
    {
        const VkDeviceQueueCreateInfo qi = {
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = (uint32_t)m_queueInfo[(int)QueueType::Compute].idx,
            .queueCount = 1,
            .pQueuePriorities = &queuePriority
        };
        queueCreate.emplace_back( qi );
    }

    if(  ( m_queueInfo[(int)QueueType::Transfer].idx >= 0 ) &&
        !( m_queueInfo[(int)QueueType::Transfer].shareGraphic ) &&
        !( m_queueInfo[(int)QueueType::Transfer].shareCompute ) )
    {
        const VkDeviceQueueCreateInfo qi = {
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = (uint32_t)m_queueInfo[(int)QueueType::Transfer].idx,
            .queueCount = 1,
            .pQueuePriorities = &queuePriority
        };
        queueCreate.emplace_back( qi );
    }

    if(  ( m_queueInfo[(int)QueueType::Present].idx >= 0 ) &&
        !( m_queueInfo[(int)QueueType::Present].shareGraphic ) &&
        !( m_queueInfo[(int)QueueType::Present].shareCompute ) &&
        !( m_queueInfo[(int)QueueType::Present].shareTransfer ) )
    {
        const VkDeviceQueueCreateInfo qi = {
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = (uint32_t)m_queueInfo[(int)QueueType::Present].idx,
            .queueCount = 1,
            .pQueuePriorities = &queuePriority
        };
        queueCreate.emplace_back( qi );
    }

    std::vector<const char*> deviceExtensions = {};

    if( instance.Type() == VlkInstanceType::Wayland )
    {
        deviceExtensions.emplace_back( VK_KHR_SWAPCHAIN_EXTENSION_NAME );
        deviceExtensions.emplace_back( VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME );
    }
    else
    {
        deviceExtensions.emplace_back( VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME );
        deviceExtensions.emplace_back( VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME );
        deviceExtensions.emplace_back( VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME );
        deviceExtensions.emplace_back( VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME );
        deviceExtensions.emplace_back( VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME );
    }

    if( m_physDev->HasExternalMemoryHost() )
    {
        deviceExtensions.emplace_back( VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME );
    }

    const auto& txInfo = m_queueInfo[(int)QueueType::Transfer];
    m_hostImageCopy = m_physDev->HasHostImageCopy() && ( txInfo.shareCompute || txInfo.shareGraphic );

#ifndef NDEBUG
    if( getenv( "MCORE_FORCE_STAGING" ) ) m_hostImageCopy = false;
#endif

    mclog( LogLevel::Info, "Host image copy: %s", m_hostImageCopy ? "enabled" : "disabled" );

    VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT featuresSwapchainMaintenance1 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT,
        .swapchainMaintenance1 = VK_TRUE
    };
    VkPhysicalDeviceVulkan14Features features14 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES,
        .pNext = &featuresSwapchainMaintenance1,
        .hostImageCopy = m_hostImageCopy,
        .pushDescriptor = VK_TRUE
    };
    VkPhysicalDeviceVulkan13Features features13 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
        .pNext = &features14,
        .synchronization2 = VK_TRUE,
        .dynamicRendering = VK_TRUE
    };
    VkPhysicalDeviceVulkan12Features features12 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
        .pNext = &features13
    };
    VkPhysicalDeviceVulkan11Features features11 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES,
        .pNext = &features12
    };
    VkPhysicalDeviceFeatures2 features = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
        .pNext = &features11
    };

#ifdef TRACY_ENABLE
    CheckPanic( m_physDev->HasCalibratedTimestamps(), "Calibrated timestamps not supported, cannot profile." );
    deviceExtensions.emplace_back( VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME );
    features12.hostQueryReset = VK_TRUE;
#endif

    const VkDeviceCreateInfo devInfo = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &features,
        .queueCreateInfoCount = (uint32_t)queueCreate.size(),
        .pQueueCreateInfos = queueCreate.data(),
        .enabledExtensionCount = (uint32_t)deviceExtensions.size(),
        .ppEnabledExtensionNames = deviceExtensions.data()
    };
    auto res = vkCreateDevice( *m_physDev, &devInfo, nullptr, &m_device );
    if( res != VK_SUCCESS ) throw DeviceException( std::format( "Failed to create logical device ({}).", string_VkResult( res ) ) );

    if( m_physDev->HasExternalMemoryHost() )
    {
        VkPhysicalDeviceExternalMemoryHostPropertiesEXT hostProps = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT
        };
        VkPhysicalDeviceProperties2 props2 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
            .pNext = &hostProps
        };
        vkGetPhysicalDeviceProperties2( *m_physDev, &props2 );
        if( hostProps.minImportedHostPointerAlignment != 0 &&
            ( hostProps.minImportedHostPointerAlignment & ( hostProps.minImportedHostPointerAlignment - 1 ) ) == 0 )
        {
            m_hostImportAlignment = hostProps.minImportedHostPointerAlignment;
        }
    }

    if( instance.Type() == VlkInstanceType::Drm )
    {
        constexpr VkPhysicalDeviceExternalSemaphoreInfo extSemInfo = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO,
            .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT
        };
        VkExternalSemaphoreProperties extSemProps = {
            .sType = VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES
        };
        vkGetPhysicalDeviceExternalSemaphoreProperties( *m_physDev, &extSemInfo, &extSemProps );

        if( !( extSemProps.externalSemaphoreFeatures & VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT ) )
        {
            throw DeviceException( "External semaphore import not supported." );
        }
    }

    if( m_queueInfo[(int)QueueType::Graphic].idx >= 0 )
    {
        vkGetDeviceQueue( m_device, m_queueInfo[(int)QueueType::Graphic].idx, 0, &m_queue[(int)QueueType::Graphic] );
    }
    if( m_queueInfo[(int)QueueType::Compute].idx >= 0 )
    {
        vkGetDeviceQueue( m_device, m_queueInfo[(int)QueueType::Compute].idx, 0, &m_queue[(int)QueueType::Compute] );
    }
    if( m_queueInfo[(int)QueueType::Transfer].idx >= 0 )
    {
        vkGetDeviceQueue( m_device, m_queueInfo[(int)QueueType::Transfer].idx, 0, &m_queue[(int)QueueType::Transfer] );
    }
    if( m_queueInfo[(int)QueueType::Present].idx >= 0 )
    {
        vkGetDeviceQueue( m_device, m_queueInfo[(int)QueueType::Present].idx, 0, &m_queue[(int)QueueType::Present] );
    }

    const VmaAllocatorCreateInfo allocInfo = {
        .physicalDevice = *m_physDev,
        .device = m_device,
        .instance = instance,
        .vulkanApiVersion = instance.ApiVersion()
    };
    VkVerify( vmaCreateAllocator( &allocInfo, &m_allocator ) );

    if( m_queueInfo[(int)QueueType::Graphic].idx >= 0 )
    {
        m_commandPool[(int)QueueType::Graphic] = std::make_shared<VlkCommandPool>( *this, m_queueInfo[(int)QueueType::Graphic].idx, QueueType::Graphic );
        m_queueLock[(int)QueueType::Graphic] = std::make_shared<std::mutex>();

        if( m_queueInfo[(int)QueueType::Graphic].shareCompute )
        {
            m_commandPool[(int)QueueType::Compute] = m_commandPool[(int)QueueType::Graphic];
            m_queueLock[(int)QueueType::Compute] = m_queueLock[(int)QueueType::Graphic];
        }

        if( m_queueInfo[(int)QueueType::Graphic].shareTransfer )
        {
            m_commandPool[(int)QueueType::Transfer] = m_commandPool[(int)QueueType::Graphic];
            m_queueLock[(int)QueueType::Transfer] = m_queueLock[(int)QueueType::Graphic];
        }

        if( m_queueInfo[(int)QueueType::Graphic].sharePresent )
        {
            m_queueLock[(int)QueueType::Present] = m_queueLock[(int)QueueType::Graphic];
        }
    }
    if( m_queueInfo[(int)QueueType::Compute].idx >= 0 )
    {
        if( !m_commandPool[(int)QueueType::Compute] )
        {
            m_commandPool[(int)QueueType::Compute] = std::make_shared<VlkCommandPool>( *this, m_queueInfo[(int)QueueType::Compute].idx, QueueType::Compute );
            m_queueLock[(int)QueueType::Compute] = std::make_shared<std::mutex>();
        }
        if( !m_commandPool[(int)QueueType::Transfer] && m_queueInfo[(int)QueueType::Compute].shareTransfer )
        {
            m_commandPool[(int)QueueType::Transfer] = m_commandPool[(int)QueueType::Compute];
            m_queueLock[(int)QueueType::Transfer] = m_queueLock[(int)QueueType::Compute];
        }
        if( !m_queueLock[(int)QueueType::Present] && m_queueInfo[(int)QueueType::Compute].sharePresent )
        {
            m_queueLock[(int)QueueType::Present] = m_queueLock[(int)QueueType::Compute];
        }
    }
    if( m_queueInfo[(int)QueueType::Transfer].idx >= 0 )
    {
        if( !m_commandPool[(int)QueueType::Transfer] )
        {
            m_commandPool[(int)QueueType::Transfer] = std::make_shared<VlkCommandPool>( *this, m_queueInfo[(int)QueueType::Transfer].idx, QueueType::Transfer );
            m_queueLock[(int)QueueType::Transfer] = std::make_shared<std::mutex>();
        }
        if( !m_queueLock[(int)QueueType::Present] && m_queueInfo[(int)QueueType::Transfer].sharePresent )
        {
            m_queueLock[(int)QueueType::Present] = m_queueLock[(int)QueueType::Transfer];
        }
    }
    if( m_queueInfo[(int)QueueType::Present].idx >= 0 )
    {
        if( !m_queueLock[(int)QueueType::Present] )
        {
            m_queueLock[(int)QueueType::Present] = std::make_shared<std::mutex>();
        }
    }

#ifdef TRACY_ENABLE
    auto gpdctd = (PFN_vkGetPhysicalDeviceCalibrateableTimeDomainsEXT)vkGetInstanceProcAddr( instance, "vkGetPhysicalDeviceCalibrateableTimeDomainsEXT" );
    auto gct = (PFN_vkGetCalibratedTimestampsEXT)vkGetInstanceProcAddr( instance, "vkGetCalibratedTimestampsEXT" );

    uint32_t count;
    gpdctd( *m_physDev, &count, nullptr );
    std::vector<VkTimeDomainEXT> domains( count );
    gpdctd( *m_physDev, &count, domains.data() );

    CheckPanic( std::find( domains.begin(), domains.end(), VK_TIME_DOMAIN_CLOCK_MONOTONIC_EXT ) != domains.end(), "VK_TIME_DOMAIN_CLOCK_MONOTONIC_RAW_EXT not supported, cannot profile." );

    m_tracyCtx = TracyVkContextHostCalibrated( *m_physDev, m_device, vkResetQueryPool, gpdctd, gct );
    auto& properties = m_physDev->Properties();
    TracyVkContextName( m_tracyCtx, properties.deviceName, strlen( properties.deviceName ) );
    mclog( LogLevel::Info, "Vulkan profiling available on device %s", properties.deviceName );
#endif
}

VlkDevice::~VlkDevice()
{
    m_stagingRing.reset();
    m_garbage->Shutdown();

#ifdef TRACY_ENABLE
    TracyVkDestroy( m_tracyCtx );
#endif

    for( auto& pool : m_commandPool ) pool.reset();
    std::lock_guard lock( m_fencePoolLock );
    if( !m_fencePending.empty() ) vkWaitForFences( m_device, (uint32_t)m_fencePending.size(), m_fencePending.data(), VK_TRUE, UINT64_MAX );
    for( VkFence fence : m_fencePending ) vkDestroyFence( m_device, fence, nullptr );
    m_fencePending.clear();
    for( VkFence fence : m_fencePool ) vkDestroyFence( m_device, fence, nullptr );
    m_fencePool.clear();
    vmaDestroyAllocator( m_allocator );
    vkDestroyDevice( m_device, nullptr );
}

VlkStagingRing& VlkDevice::GetStagingRing()
{
    std::lock_guard lock( m_stagingRingLock );
    if( !m_stagingRing ) m_stagingRing = std::make_unique<VlkStagingRing>( *this );
    return *m_stagingRing;
}

uint64_t VlkDevice::FreeDeviceLocalBytes() const
{
    std::array<VmaBudget, VK_MAX_MEMORY_HEAPS> budgets = {};
    vmaGetHeapBudgets( m_allocator, budgets.data() );
    const auto& memProps = m_physDev->MemoryProperties();
    uint64_t freeBytes = 0;
    for( uint32_t i = 0; i < memProps.memoryHeapCount; i++ )
    {
        if( memProps.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT )
        {
            const uint64_t heapFree = budgets[i].budget > budgets[i].usage ? budgets[i].budget - budgets[i].usage : 0;
            freeBytes = std::max( freeBytes, heapFree );
        }
    }
    return freeBytes;
}

std::shared_ptr<VlkFence> VlkDevice::AcquireFence()
{
    VkFence pooled = VK_NULL_HANDLE;
    {
        std::lock_guard lock( m_fencePoolLock );
        std::vector<VkFence> keep;
        for( VkFence pending : m_fencePending )
        {
            const VkResult status = vkGetFenceStatus( m_device, pending );
            if( status == VK_NOT_READY )
            {
                keep.push_back( pending );
            }
            else if( status == VK_SUCCESS && vkResetFences( m_device, 1, &pending ) == VK_SUCCESS )
            {
                if( m_fencePool.size() < maxPooledFences )
                {
                    m_fencePool.push_back( pending );
                }
                else
                {
                    vkDestroyFence( m_device, pending, nullptr );
                }
            }
            else
            {
                vkDestroyFence( m_device, pending, nullptr );
            }
        }
        m_fencePending = std::move( keep );
        if( !m_fencePool.empty() )
        {
            pooled = m_fencePool.back();
            m_fencePool.pop_back();
        }
    }
    if( pooled != VK_NULL_HANDLE ) return std::shared_ptr<VlkFence>( new VlkFence( *this, pooled ) );
    return std::make_shared<VlkFence>( *this );
}

void VlkDevice::RetireFence( VkFence fence )
{
    const VkResult status = vkGetFenceStatus( m_device, fence );
    if( status == VK_NOT_READY )
    {
        std::lock_guard lock( m_fencePoolLock );
        m_fencePending.push_back( fence );
    }
    else if( status == VK_SUCCESS && vkResetFences( m_device, 1, &fence ) == VK_SUCCESS )
    {
        std::lock_guard lock( m_fencePoolLock );
        if( m_fencePool.size() < maxPooledFences )
        {
            m_fencePool.push_back( fence );
        }
        else
        {
            vkDestroyFence( m_device, fence, nullptr );
        }
    }
    else
    {
        vkDestroyFence( m_device, fence, nullptr );
    }
}

void VlkDevice::Submit( const VlkCommandBuffer& cmdbuf, VkFence fence )
{
    Submit( cmdbuf, (QueueType)cmdbuf, fence );
}

void VlkDevice::Submit( VkCommandBuffer cmdBuf, QueueType type, VkFence fence )
{
    Submit( cmdBuf, type, fence, VK_NULL_HANDLE, VK_PIPELINE_STAGE_2_NONE, VK_NULL_HANDLE, VK_PIPELINE_STAGE_2_NONE );
}

void VlkDevice::Submit( VkCommandBuffer cmdBuf, QueueType type, VkFence fence,
    VkSemaphore waitSemaphore, VkPipelineStageFlags2 waitStage,
    VkSemaphore signalSemaphore, VkPipelineStageFlags2 signalStage )
{
    const VkCommandBufferSubmitInfo cmdbufInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
        .commandBuffer = cmdBuf
    };

    const VkSemaphoreSubmitInfo wait = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
        .semaphore = waitSemaphore,
        .stageMask = waitStage
    };
    const VkSemaphoreSubmitInfo signal = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
        .semaphore = signalSemaphore,
        .stageMask = signalStage
    };

    const VkSubmitInfo2 submitInfo = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
        .waitSemaphoreInfoCount = waitSemaphore != VK_NULL_HANDLE ? 1u : 0u,
        .pWaitSemaphoreInfos = waitSemaphore != VK_NULL_HANDLE ? &wait : nullptr,
        .commandBufferInfoCount = 1,
        .pCommandBufferInfos = &cmdbufInfo,
        .signalSemaphoreInfoCount = signalSemaphore != VK_NULL_HANDLE ? 1u : 0u,
        .pSignalSemaphoreInfos = signalSemaphore != VK_NULL_HANDLE ? &signal : nullptr
    };

    lock( type );
    VkVerify( vkQueueSubmit2( GetQueue( type ), 1, &submitInfo, fence ) );
    unlock( type );
}
