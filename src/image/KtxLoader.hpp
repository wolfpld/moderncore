#pragma once

#include <memory>
#include <stddef.h>
#include <stdint.h>
#include <vector>

#include "ImageLoader.hpp"
#include "image/RawPixelFormat.hpp"
#include "image/block/BlockFormat.hpp"
#include "util/NoCopy.hpp"

class Bitmap;
class BitmapHdr;
class FileWrapper;
class TaskDispatch;

class KtxLoader : public ImageLoader
{
public:
    explicit KtxLoader( std::shared_ptr<FileWrapper> file, ToneMap::Operator tonemap, TaskDispatch* td );
    NoCopy( KtxLoader );

    static bool IsValidSignature( const uint8_t* buf, size_t size );

    [[nodiscard]] bool IsValid() const override;
    [[nodiscard]] bool IsHdr() override;
    [[nodiscard]] bool PreferHdr() override;

    [[nodiscard]] std::unique_ptr<Bitmap> Load() override;
    [[nodiscard]] std::unique_ptr<BitmapHdr> LoadHdr( Colorspace colorspace ) override;

private:
    bool ValidateDimensions( bool hdr ) const;
    bool InflateLevel( const uint8_t* compressed, size_t compressedSize, std::vector<uint8_t>& out ) const;

    bool m_valid;
    std::shared_ptr<FileWrapper> m_file;
    ToneMap::Operator m_tonemap;
    TaskDispatch* m_td;

    BlockFormat m_format;
    RawFormatDesc m_rawDesc;
    uint32_t m_width;
    uint32_t m_height;
    size_t m_offset;
    size_t m_size;
    uint32_t m_supercompression;
    size_t m_uncompressedSize;
    bool m_ktx1;
    uint32_t m_rawSwapUnit;
    bool m_flipHorizontal;
    bool m_flipVertical;
    bool m_premultipliedAlpha;
    bool m_hasSourceColorspace;
    Colorspace m_sourceColorspace;
    uint8_t m_transferFunction;
};
