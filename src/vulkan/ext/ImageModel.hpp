#pragma once

#include <memory>
#include <vulkan/vulkan.h>

class Bitmap;
class BitmapHdrHalf;
class VlkDevice;

class ImageModel
{
public:
    virtual ~ImageModel() = default;

    [[nodiscard]] virtual VkFormat Format() const = 0;
    [[nodiscard]] virtual std::shared_ptr<Bitmap> ReadbackSdr( VlkDevice& device ) const = 0;
    [[nodiscard]] virtual std::shared_ptr<BitmapHdrHalf> ReadbackHdr( VlkDevice& device ) const = 0;
};
