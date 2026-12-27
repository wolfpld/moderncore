#pragma once

#include <memory>
#include <vector>

#include "image/RowSink.hpp"

class MipGen;
class Texture;
class VlkDevice;
class VlkFence;

class TextureChunkSink final : public RowSink
{
public:
    TextureChunkSink( VlkDevice& device, MipGen* mipGen, uint32_t maxDimension2D );
    ~TextureChunkSink() override;

    bool Begin( uint32_t width, uint32_t height, Colorspace colorspace, int orientation, bool hdr ) override;
    void Push( const void* rows, uint32_t count ) override;
    void Finish() override;
    void Abort() override;

    struct Taken
    {
        std::shared_ptr<Texture> texture;
        std::vector<std::shared_ptr<VlkFence>> fences;
        uint32_t width = 0;
        uint32_t height = 0;
        int orientation = 0;
    };

    Taken Take();

private:
    VlkDevice& m_device;
    MipGen* m_mipGen;
    uint32_t m_maxDim;
    uint32_t m_width = 0;
    uint32_t m_height = 0;
    int m_orientation = 0;
    std::shared_ptr<Texture> m_texture;
    std::vector<std::shared_ptr<VlkFence>> m_fences;
};
