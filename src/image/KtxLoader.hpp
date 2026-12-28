#pragma once

#include <memory>
#include <stddef.h>
#include <stdint.h>

#include "ImageLoader.hpp"
#include "image/block/BlockFormat.hpp"
#include "util/NoCopy.hpp"

class Bitmap;
class FileWrapper;

class KtxLoader : public ImageLoader
{
public:
    explicit KtxLoader( std::shared_ptr<FileWrapper> file );
    NoCopy( KtxLoader );

    static bool IsValidSignature( const uint8_t* buf, size_t size );

    [[nodiscard]] bool IsValid() const override;
    [[nodiscard]] std::unique_ptr<Bitmap> Load() override;

private:
    bool m_valid;
    std::shared_ptr<FileWrapper> m_file;

    BlockFormat m_format;
    uint32_t m_width;
    uint32_t m_height;
    size_t m_offset;
    size_t m_size;
};
