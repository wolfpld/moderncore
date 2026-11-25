#include "VlkDevice.hpp"
#include "VlkError.hpp"
#include "VlkFence.hpp"

VlkFence::VlkFence( VlkDevice& device, VkFenceCreateFlags flags )
    : m_device( device )
{
    const VkFenceCreateInfo createInfo = {
        .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
        .flags = flags
    };
    VkVerify( vkCreateFence( device, &createInfo, nullptr, &m_fence ) );
}

VlkFence::VlkFence( VlkDevice& device, VkFence fence )
    : m_device( device )
    , m_fence( fence )
{
}

VlkFence::~VlkFence()
{
    m_device.RetireFence( m_fence );
}

VkResult VlkFence::Wait( uint64_t timeout )
{
    return vkWaitForFences( m_device, 1, &m_fence, VK_TRUE, timeout );
}

void VlkFence::Reset()
{
    VkVerify( vkResetFences( m_device, 1, &m_fence ) );
}
