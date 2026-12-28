#pragma once

#include <memory>
#include <stdint.h>

#include "ImageLoader.hpp"
#include "image/block/BlockFormat.hpp"
#include "util/NoCopy.hpp"

class Bitmap;
class BitmapHdr;
class FileWrapper;
class TaskDispatch;

class PvrLoader : public ImageLoader
{
public:
    explicit PvrLoader( std::shared_ptr<FileWrapper> file, ToneMap::Operator tonemap, TaskDispatch* td );
    NoCopy( PvrLoader );

    static bool IsValidSignature( const uint8_t* buf, size_t size );

    [[nodiscard]] bool IsValid() const override;
    [[nodiscard]] bool IsHdr() override;
    [[nodiscard]] bool PreferHdr() override;

    [[nodiscard]] std::unique_ptr<Bitmap> Load() override;
    [[nodiscard]] std::unique_ptr<BitmapHdr> LoadHdr( Colorspace colorspace ) override;

private:
    bool m_valid;
    std::shared_ptr<FileWrapper> m_file;
    ToneMap::Operator m_tonemap;
    TaskDispatch* m_td;

    BlockFormat m_format;
    bool m_v2;
    bool m_premultipliedAlpha;
    bool m_flipHorizontal;
    bool m_flipVertical;
};
