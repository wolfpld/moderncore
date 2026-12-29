#pragma once

#include <memory>
#include <stdint.h>
#include <time.h>

#include "util/Colorspace.hpp"
#include "util/Tonemapper.hpp"

constexpr uint32_t MaxVectorImageDimension = 16384;
constexpr uint64_t MaxVectorImagePixels = 64ull * 1024 * 1024;

class Bitmap;
class BitmapAnim;
class BitmapHdr;
class DataBuffer;
class RowSink;
class TaskDispatch;
class VectorImage;

class ImageLoader
{
public:
    virtual ~ImageLoader() = default;

    [[nodiscard]] virtual bool IsValid() const = 0;
    [[nodiscard]] virtual bool IsAnimated() { return false; }
    [[nodiscard]] virtual bool IsHdr() { return false; }
    [[nodiscard]] virtual bool PreferHdr() { return false; }

    [[nodiscard]] virtual std::unique_ptr<Bitmap> Load() = 0;
    [[nodiscard]] virtual std::unique_ptr<BitmapAnim> LoadAnim();
    [[nodiscard]] virtual std::unique_ptr<BitmapHdr> LoadHdr( Colorspace colorspace = Colorspace::BT709 );

    [[nodiscard]] virtual bool LoadChunks( RowSink& sink );
    [[nodiscard]] virtual bool LoadChunksHdr( RowSink& sink, Colorspace colorspace = Colorspace::BT709 );

    [[nodiscard]] virtual bool SupportsChunks() const { return false; }
};

std::unique_ptr<ImageLoader> GetImageLoader( const char* path, ToneMap::Operator tonemap, TaskDispatch* td = nullptr, struct timespec* mtime = nullptr );
std::unique_ptr<ImageLoader> GetImageLoader( const std::shared_ptr<DataBuffer>& buffer, ToneMap::Operator tonemap, TaskDispatch* td = nullptr );

std::unique_ptr<Bitmap> LoadImage( const char* path );
std::unique_ptr<VectorImage> LoadVectorImage( const char* path );
[[nodiscard]] bool IsVectorImage( const char* path );
std::unique_ptr<Bitmap> RasterizeVectorImage( const VectorImage& image, int targetWidth, int targetHeight );
