#include <stdlib.h>
#include <sys/mman.h>

#include "VlkHostImportBuffer.hpp"

#include "vulkan/VlkDevice.hpp"
#include "vulkan/VlkError.hpp"
#include "vulkan/VlkPhysicalDevice.hpp"
#include "vulkan/VlkProxy.hpp"

std::unique_ptr<VlkHostImportBuffer> VlkHostImportBuffer::Create( VlkDevice& device, uint64_t reqSize, VkBufferUsageFlags usage )
{
    const VkDeviceSize align = device.HostPointerImportAlignment();
    if( align == 0 || reqSize == 0 || !GetMemoryHostPointerPropertiesEXT ) return nullptr;

    const VkPhysicalDeviceExternalBufferInfo extBufInfo = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO,
        .usage = usage,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT
    };
    VkExternalBufferProperties extBufProps = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES
    };
    vkGetPhysicalDeviceExternalBufferProperties( *device.GetPhysicalDevice(), &extBufInfo, &extBufProps );
    if( !( extBufProps.externalMemoryProperties.compatibleHandleTypes & VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT ) ||
        !( extBufProps.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT ) )
    {
        mclog( LogLevel::Info, "HostPointerImport: usage %x not importable", usage );
        return nullptr;
    }

    const uint64_t size = ( reqSize + align - 1 ) & ~( align - 1 );

    const VkExternalMemoryBufferCreateInfo externalInfo = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT
    };
    const VkBufferCreateInfo bufferInfo = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = &externalInfo,
        .size = size,
        .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE
    };
    VkBuffer buffer = VK_NULL_HANDLE;
    const VkResult bufRes = vkCreateBuffer( device, &bufferInfo, nullptr, &buffer );
    if( bufRes != VK_SUCCESS )
    {
        mclog( LogLevel::Info, "HostPointerImport: vkCreateBuffer failed (%s)", string_VkResult( bufRes ) );
        return nullptr;
    }

    void* host = aligned_alloc( (size_t)align, (size_t)size );
    if( !host )
    {
        vkDestroyBuffer( device, buffer, nullptr );
        return nullptr;
    }
    madvise( host, (size_t)size, MADV_POPULATE_WRITE );

    // The importable memory types depend on the pointer itself, and the bindable
    // ones on the buffer; only the intersection is valid for both steps.
    VkMemoryRequirements bufReqs;
    vkGetBufferMemoryRequirements( device, buffer, &bufReqs );

    VkMemoryHostPointerPropertiesEXT hostPtrProps = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT
    };
    const VkResult propRes = GetMemoryHostPointerPropertiesEXT( device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, host, &hostPtrProps );
    if( propRes != VK_SUCCESS )
    {
        mclog( LogLevel::Info, "HostPointerImport: host pointer query failed (%s)", string_VkResult( propRes ) );
        vkDestroyBuffer( device, buffer, nullptr );
        free( host );
        return nullptr;
    }

    const auto& memProps = device.GetPhysicalDevice()->MemoryProperties();
    constexpr VkMemoryPropertyFlags wantFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    const uint32_t usableTypes = hostPtrProps.memoryTypeBits & bufReqs.memoryTypeBits;
    uint32_t type = 0;
    bool found = false;
    for( uint32_t i = 0; i < memProps.memoryTypeCount; i++ )
    {
        if( ( usableTypes & ( 1u << i ) ) &&
            ( ( memProps.memoryTypes[i].propertyFlags & wantFlags ) == wantFlags ) )
        {
            type = i;
            found = true;
            break;
        }
    }
    if( !found )
    {
        mclog( LogLevel::Info, "HostPointerImport: no importable coherent visible memory type (pointer %x, buffer %x)", hostPtrProps.memoryTypeBits, bufReqs.memoryTypeBits );
        vkDestroyBuffer( device, buffer, nullptr );
        free( host );
        return nullptr;
    }

    const VkImportMemoryHostPointerInfoEXT importInfo = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
        .pHostPointer = host
    };
    const VkMemoryAllocateInfo allocInfo = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &importInfo,
        .allocationSize = size,
        .memoryTypeIndex = type
    };
    VkDeviceMemory memory = VK_NULL_HANDLE;
    const VkResult allocRes = vkAllocateMemory( device, &allocInfo, nullptr, &memory );
    if( allocRes != VK_SUCCESS )
    {
        mclog( LogLevel::Info, "HostPointerImport: vkAllocateMemory failed (%s)", string_VkResult( allocRes ) );
        vkDestroyBuffer( device, buffer, nullptr );
        free( host );
        return nullptr;
    }

    const VkResult bindRes = vkBindBufferMemory( device, buffer, memory, 0 );
    if( bindRes != VK_SUCCESS )
    {
        mclog( LogLevel::Info, "HostPointerImport: vkBindBufferMemory failed (%s)", string_VkResult( bindRes ) );
        vkFreeMemory( device, memory, nullptr );
        vkDestroyBuffer( device, buffer, nullptr );
        free( host );
        return nullptr;
    }
    return std::unique_ptr<VlkHostImportBuffer>( new VlkHostImportBuffer( device, host, memory, buffer, size ) );
}

VlkHostImportBuffer::VlkHostImportBuffer( VlkDevice& device, void* host, VkDeviceMemory memory, VkBuffer buffer, uint64_t size )
    : m_device( device )
    , m_host( host )
    , m_memory( memory )
    , m_buffer( buffer )
    , m_size( size )
{
}

VlkHostImportBuffer::~VlkHostImportBuffer()
{
    vkDestroyBuffer( m_device, m_buffer, nullptr );
    vkFreeMemory( m_device, m_memory, nullptr );
    free( m_host );
}
