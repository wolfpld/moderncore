#pragma once

#include <memory>
#include <stdint.h>

#include "ImageLoader.hpp"
#include "util/NoCopy.hpp"

class Bitmap;
class BitmapAnim;
class FileWrapper;
struct GifFileType;

class GifLoader : public ImageLoader
{
public:
    explicit GifLoader( std::shared_ptr<FileWrapper> file );
    ~GifLoader() override;
    NoCopy( GifLoader );

    static bool IsValidSignature( const uint8_t* buf, size_t size );

    [[nodiscard]] bool IsValid() const override;
    [[nodiscard]] bool IsAnimated() override;
    [[nodiscard]] std::unique_ptr<Bitmap> Load() override;
    [[nodiscard]] std::unique_ptr<BitmapAnim> LoadAnim() override;

private:
    bool EnsureLoaded();

    bool m_valid;
    bool m_loaded = false;
    std::shared_ptr<FileWrapper> m_file;
    GifFileType* m_gif = nullptr;
};
