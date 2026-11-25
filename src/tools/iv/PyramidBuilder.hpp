#pragma once

#include <array>
#include <memory>
#include <stdint.h>
#include <vulkan/vulkan.h>

#include "util/NoCopy.hpp"

class VlkCommandBuffer;
class VlkDescriptorSetLayout;
class VlkDevice;
class VlkFence;
class VlkHostImportBuffer;
class VlkImage;
class VlkImageView;
class VlkPipeline;
class VlkPipelineLayout;
class VlkSampler;
class VlkSemaphore;
class VlkShaderModule;

class PyramidBuilder
{
public:
    [[nodiscard]] static std::unique_ptr<PyramidBuilder> Create( VlkDevice& device, VkFormat format );

    NoCopy( PyramidBuilder );
    ~PyramidBuilder();

    [[nodiscard]] uint32_t LevelsPerPass() const { return m_levelsPerPass; }

    bool BuildChain( const uint8_t* srcPlane, uint32_t sw, uint32_t sh, uint8_t* const* dstPlanes, const uint32_t* dstW, const uint32_t* dstH, uint32_t levels );

private:
    struct Slot
    {
        std::unique_ptr<VlkHostImportBuffer> arena;
        std::unique_ptr<VlkCommandBuffer> cmd;
        std::unique_ptr<VlkFence> fence;
        std::unique_ptr<VlkSemaphore> done;
        int block = -1;
        bool cmdStarted = false;
    };

    PyramidBuilder( VlkDevice& device, VkFormat format, uint32_t bpp,
                    std::unique_ptr<VlkHostImportBuffer> arena0, std::unique_ptr<VlkHostImportBuffer> arena1 );

    VlkDevice& m_device;
    VkFormat m_format;
    uint32_t m_bpp;
    uint32_t m_levelsPerPass;
    uint32_t m_imageSide;

    std::unique_ptr<VlkShaderModule> m_module;
    std::unique_ptr<VlkSampler> m_sampler;
    std::unique_ptr<VlkDescriptorSetLayout> m_setLayout;
    std::unique_ptr<VlkPipelineLayout> m_pipelineLayout;
    std::unique_ptr<VlkPipeline> m_pipeline;

    std::unique_ptr<VlkImage> m_image[2];
    std::unique_ptr<VlkImageView> m_sampleView[2];
    std::unique_ptr<VlkImageView> m_storageView[2];

    std::array<Slot, 2> m_slots;
    VkSemaphore m_lastDone = VK_NULL_HANDLE;
    std::array<uint64_t, 3> m_dlOffset;
};
