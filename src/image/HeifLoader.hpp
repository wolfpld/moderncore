#pragma once

#include <memory>
#include <optional>
#include <stdint.h>

#include "ImageLoader.hpp"
#include "util/FastIccTransform.hpp"
#include "util/NoCopy.hpp"

class Bitmap;
class BitmapAnim;
class BitmapHdr;
class FileBuffer;
class FileWrapper;
class TaskDispatch;
namespace half_float { class half; }

struct heif_context;
struct heif_decoding_options;
struct heif_image;
struct heif_image_handle;
struct heif_track;
struct heif_color_profile_nclx;

class HeifLoader : public ImageLoader
{
    enum class Conversion
    {
        BT601,
        BT709,
        BT2020,
    };

public:
    explicit HeifLoader( std::shared_ptr<FileWrapper> file, ToneMap::Operator tonemap, TaskDispatch* td );
    ~HeifLoader() override;
    NoCopy( HeifLoader );

    static bool IsValidSignature( const uint8_t* buf, size_t size );

    [[nodiscard]] bool IsValid() const override;
    [[nodiscard]] bool IsAnimated() override;
    [[nodiscard]] bool IsHdr() override;

    [[nodiscard]] std::unique_ptr<Bitmap> Load() override;
    [[nodiscard]] std::unique_ptr<BitmapAnim> LoadAnim() override;
    [[nodiscard]] std::unique_ptr<BitmapHdr> LoadHdr( Colorspace colorspace ) override;

private:
    [[nodiscard]] bool Open();

    void ResetDecode();
    void ClearSequenceProfile();
    [[nodiscard]] bool ConfigureDecode( bool hdr, Colorspace colorspace, bool allowGainMap );
    [[nodiscard]] bool SetupDecode( bool hdr, Colorspace colorspace );
    [[nodiscard]] heif_image* DecodeSequenceFirstImage( heif_track*& track, heif_decoding_options*& opts, bool& rgb );
    [[nodiscard]] std::unique_ptr<Bitmap> ConvertCurrentFrameToBitmap( bool hdr );
    [[nodiscard]] std::unique_ptr<BitmapHdr> ConvertCurrentImageToHdr( Colorspace colorspace );
    void ConvertSdrChunk( uint32_t* out, size_t chunk, size_t offset );
    void ConvertHdrChunk( uint32_t* out, size_t chunk, size_t offset );

    void LoadYCbCr( float* ptr, size_t sz, size_t offset );
    void LoadRGB( float* ptr, size_t sz, size_t offset );
    void ConvertYCbCrToRGB( float* ptr, size_t sz );
    void ApplyTransfer( float* ptr, size_t sz, size_t offset );
    void TransformAndTransfer( float* ptr, size_t sz, size_t offset );

    [[nodiscard]] bool GetGainMapHeadroom( heif_image_handle* handle );

    bool m_valid;
    bool m_opened;
    bool m_isSequence;
    bool m_sequenceProbeKnown;
    bool m_sequenceHdr;
    bool m_sequenceRgb;
    ToneMap::Operator m_tonemap;
    std::shared_ptr<FileWrapper> m_file;
    std::unique_ptr<FileBuffer> m_buf;

    heif_context* m_ctx;
    heif_image_handle* m_handle;
    heif_image_handle* m_handleGainMap;
    heif_image* m_image;
    heif_color_profile_nclx* m_nclx;

    int m_width, m_height;
    int m_stride, m_bpp;
    float m_bppDiv;
    float m_bppDivA;
    float m_gainMapHeadroom;

    Conversion m_matrix;
    Colorspace m_colorspace;
    bool m_linearizeFirst;
    bool m_limited;

    size_t m_iccSize;
    char* m_iccData;

    half_float::half* m_gainMap;

    bool m_rgb;
    int m_samples;
    int m_strideRGB;
    const uint8_t* m_planeRGB;
    const uint8_t* m_planeY;
    const uint8_t* m_planeCb;
    const uint8_t* m_planeCr;
    const uint8_t* m_planeA;

    void* m_profileIn;
    void* m_profileOut;
    void* m_transform;
    bool m_identityTransform;
    std::optional<FastIccTransform> m_fast;

    TaskDispatch* m_td;
    int m_threads;
    int m_codecThreads;
    bool m_avif;
};
