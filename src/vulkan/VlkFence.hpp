#pragma once

#include <stdint.h>
#include <vulkan/vulkan.h>

#include "util/NoCopy.hpp"

class VlkDevice;

class VlkFence
{
public:
    explicit VlkFence( VlkDevice& device, VkFenceCreateFlags flags = 0 );
    ~VlkFence();

    NoCopy( VlkFence );

    VkResult Wait( uint64_t timeout = UINT64_MAX );
    void Reset();

    operator VkFence&() { return m_fence; }

private:
    friend class VlkDevice;

    VlkFence( VlkDevice& device, VkFence fence );

    VlkDevice& m_device;
    VkFence m_fence;
};
