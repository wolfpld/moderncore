#pragma once

#include <memory>
#include <pugixml.hpp>
#include <stdint.h>
#include <stdlib.h>

#include "ImageLoader.hpp"
#include "util/NoCopy.hpp"

class Bitmap;
class FileBuffer;
class FileWrapper;
class TaskDispatch;
namespace half_float { class half; }
struct Channel;
struct GainMapStream;
struct jpeg_decompress_struct;

bool HasJpegColorspaceExtensions();

class JpgLoader : public ImageLoader
{
public:
    explicit JpgLoader( const std::shared_ptr<FileWrapper>& file, TaskDispatch* td );
    ~JpgLoader() override;
    NoCopy( JpgLoader );

    static bool IsValidSignature( const uint8_t* buf, size_t size );

    [[nodiscard]] bool IsValid() const override;
    [[nodiscard]] bool IsHdr() override;

    [[nodiscard]] std::unique_ptr<Bitmap> Load() override;
    [[nodiscard]] std::unique_ptr<BitmapHdr> LoadHdr( Colorspace colorspace ) override;

    [[nodiscard]] bool LoadChunks( RowSink& sink ) override;
    [[nodiscard]] bool LoadChunksHdr( RowSink& sink, Colorspace colorspace ) override;
    [[nodiscard]] bool SupportsChunks() const override { return true; }

private:
    [[nodiscard]] bool Open();
    [[nodiscard]] const uint8_t* MappedData() const;

    std::unique_ptr<pugi::xml_document> LoadXmp( jpeg_decompress_struct* cinfo );
    [[nodiscard]] bool ReadGainMapMeta( jpeg_decompress_struct* cinfo, Channel* ch );
    [[nodiscard]] bool ProbeGainMap( uint32_t& gmW, uint32_t& gmH );
    [[nodiscard]] std::unique_ptr<Bitmap> LoadNoColorspace();
    [[nodiscard]] std::unique_ptr<Bitmap> DecodeSdrFull();
    void ApplySdrTransform( Bitmap* bmp );
    [[nodiscard]] bool PrepareGainMap( uint32_t bw, uint32_t bh, Channel* ch, bool& gray, bool allowAsync,
                                       bool deferResize,
                                       std::unique_ptr<half_float::half[], decltype(&free)>& plane,
                                       std::unique_ptr<GainMapStream>& stream,
                                       uint32_t& srcW, uint32_t& srcH );
    bool LoadHdrCore( Colorspace colorspace, BitmapHdr* outBitmap, RowSink* sink );

    bool m_valid;
    std::unique_ptr<FileBuffer> m_buf;

    TaskDispatch* m_td;

    jpeg_decompress_struct* m_cinfo;
    unsigned int m_iccSz;
    uint8_t* m_iccData;
    bool m_cmyk;
    bool m_grayScale;
    int m_orientation;
    int64_t m_gainMapOffset;
    bool m_isIso;
};
