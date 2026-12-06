#pragma once

#include <memory>

#include <OpenEXRConfig.h>

#include "ImageLoader.hpp"
#include "util/NoCopy.hpp"

class Bitmap;
class DataBuffer;
class FileWrapper;
class TaskDispatch;

namespace OPENEXR_IMF_INTERNAL_NAMESPACE
{
    class IStream;
    class RgbaInputFile;
}

class ExrLoader : public ImageLoader
{
public:
    explicit ExrLoader( std::shared_ptr<FileWrapper> file, ToneMap::Operator tonemap, TaskDispatch* td );
    explicit ExrLoader( std::shared_ptr<DataBuffer> buf, ToneMap::Operator tonemap, TaskDispatch* td );
    ~ExrLoader() override;
    NoCopy( ExrLoader );

    static bool IsValidSignature( const uint8_t* buf, size_t size );

    [[nodiscard]] bool IsValid() const override;
    [[nodiscard]] bool IsHdr() override { return true; }

    [[nodiscard]] std::unique_ptr<Bitmap> Load() override;
    [[nodiscard]] std::unique_ptr<BitmapHdr> LoadHdr( Colorspace colorspace ) override;

    [[nodiscard]] bool LoadChunksHdr( RowSink& sink, Colorspace colorspace ) override;
    [[nodiscard]] bool SupportsChunks() const override { return true; }

private:
    std::unique_ptr<OPENEXR_IMF_INTERNAL_NAMESPACE::IStream> m_stream;
    std::unique_ptr<OPENEXR_IMF_INTERNAL_NAMESPACE::RgbaInputFile> m_exr;

    TaskDispatch* m_td;

    bool m_valid;
    ToneMap::Operator m_tonemap;
};
