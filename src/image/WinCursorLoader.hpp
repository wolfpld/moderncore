#pragma once

#include <memory>
#include <stdint.h>

#include "ImageLoader.hpp"
#include "util/NoCopy.hpp"

class Bitmap;
class BitmapAnim;
class FileWrapper;

class WinCursorLoader : public ImageLoader
{
public:
    explicit WinCursorLoader( std::shared_ptr<FileWrapper> file );
    NoCopy( WinCursorLoader );

    static bool IsValidSignature( const uint8_t* buf, size_t size );

    [[nodiscard]] bool IsValid() const override;
    [[nodiscard]] bool IsAnimated() override;

    [[nodiscard]] std::unique_ptr<Bitmap> Load() override;
    [[nodiscard]] std::unique_ptr<BitmapAnim> LoadAnim() override;

private:
    std::shared_ptr<FileWrapper> m_file;
    bool m_valid;
    bool m_ani;
};
