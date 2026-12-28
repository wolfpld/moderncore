#pragma once

#include <memory>
#include <stdint.h>

#include "ImageLoader.hpp"
#include "image/RawPixelFormat.hpp"
#include "image/block/BlockFormat.hpp"
#include "util/NoCopy.hpp"

class Bitmap;
class BitmapHdr;
class FileWrapper;
class TaskDispatch;

class DdsLoader : public ImageLoader
{
public:
    explicit DdsLoader( std::shared_ptr<FileWrapper> file, ToneMap::Operator tonemap, TaskDispatch* td );
    NoCopy( DdsLoader );

    static bool IsValidSignature( const uint8_t* buf, size_t size );

    [[nodiscard]] bool IsValid() const override;
    [[nodiscard]] bool IsHdr() override;
    [[nodiscard]] bool PreferHdr() override;

    [[nodiscard]] std::unique_ptr<Bitmap> Load() override;
    [[nodiscard]] std::unique_ptr<BitmapHdr> LoadHdr( Colorspace colorspace ) override;

private:
    bool SetMaskedFormat( uint32_t bitsPerPixel, uint32_t rMask, uint32_t gMask, uint32_t bMask, uint32_t aMask );
    bool SetDxgiFormat( uint32_t dxgiFormat );

    bool m_valid;
    std::shared_ptr<FileWrapper> m_file;
    ToneMap::Operator m_tonemap;
    TaskDispatch* m_td;

    BlockFormat m_format;
    uint32_t m_offset;
    RawFormatDesc m_rawDesc;
    bool m_premultipliedAlpha;
};
