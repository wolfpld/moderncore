#pragma once

#include <memory>
#include <vulkan/vulkan.h>

class Bitmap;
class BitmapHdr;
class VlkDevice;

class ImageModel
{
public:
    virtual ~ImageModel() = default;

    [[nodiscard]] virtual VkFormat Format() const = 0;
    [[nodiscard]] virtual std::shared_ptr<Bitmap> ReadbackSdr( VlkDevice& device ) const = 0;
    [[nodiscard]] virtual std::shared_ptr<BitmapHdr> ReadbackHdr( VlkDevice& device ) const = 0;
};
