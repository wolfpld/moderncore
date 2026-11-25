#pragma once

#include <memory>
#include <stdint.h>
#include <vulkan/vulkan.h>

#include "util/NoCopy.hpp"

class VlkDevice;

class VlkHostImportBuffer
{
public:
    [[nodiscard]] static std::unique_ptr<VlkHostImportBuffer> Create( VlkDevice& device, uint64_t size, VkBufferUsageFlags usage );

    ~VlkHostImportBuffer();

    NoCopy( VlkHostImportBuffer );

    [[nodiscard]] void* Host() const { return m_host; }
    [[nodiscard]] uint64_t Size() const { return m_size; }
    operator VkBuffer() const { return m_buffer; }

private:
    VlkHostImportBuffer( VlkDevice& device, void* host, VkDeviceMemory memory, VkBuffer buffer, uint64_t size );

    VlkDevice& m_device;
    void* m_host;
    VkDeviceMemory m_memory;
    VkBuffer m_buffer;
    uint64_t m_size;
};
