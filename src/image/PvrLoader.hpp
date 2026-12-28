#pragma once

#include <memory>
#include <stdint.h>

#include "ImageLoader.hpp"
#include "image/block/BlockFormat.hpp"
#include "util/NoCopy.hpp"

class Bitmap;
class FileWrapper;

class PvrLoader : public ImageLoader
{
public:
    explicit PvrLoader( std::shared_ptr<FileWrapper> file );
    NoCopy( PvrLoader );

    static bool IsValidSignature( const uint8_t* buf, size_t size );

    [[nodiscard]] bool IsValid() const override;
    [[nodiscard]] std::unique_ptr<Bitmap> Load() override;

private:
    bool m_valid;
    std::shared_ptr<FileWrapper> m_file;

    BlockFormat m_format;
};
