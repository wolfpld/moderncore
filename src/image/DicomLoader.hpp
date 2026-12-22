#pragma once

#include <memory>
#include <stdint.h>

#include "ImageLoader.hpp"
#include "util/NoCopy.hpp"

class Bitmap;
class FileWrapper;

class DicomLoader : public ImageLoader
{
public:
    explicit DicomLoader( std::shared_ptr<FileWrapper> file );
    NoCopy( DicomLoader );

    [[nodiscard]] bool IsValid() const override;
    [[nodiscard]] std::unique_ptr<Bitmap> Load() override;

private:
    enum class Photo
    {
        Mono1,
        Mono2,
        Rgb,
        YbrFull,
        Unsupported,
    };

    struct Info
    {
        uint32_t rows = 0;
        uint32_t columns = 0;
        uint32_t samples = 1;
        uint32_t bitsAllocated = 0;
        uint32_t bitsStored = 0;
        uint32_t highBit = UINT32_MAX;
        uint32_t frames = 1;
        uint32_t planar = 0;
        bool pixelSigned = false;
        Photo photo = Photo::Unsupported;

        double windowCenter = 0.0;
        double windowWidth = 0.0;
        bool hasWindow = false;

        double rescaleIntercept = 0.0;
        double rescaleSlope = 1.0;

        size_t pixelOffset = 0;
        size_t pixelSize = 0;
        bool pixelFound = false;
        bool big = false;
    };

    [[nodiscard]] bool ParseHeader( const uint8_t* data, size_t size );
    [[nodiscard]] static bool ParseDataset( Info& info, const uint8_t* data, size_t size, size_t start, bool implicit, bool big );
    [[nodiscard]] static bool ValidateInfo( const Info& info );

    bool m_valid = false;
    Info m_info;
    std::shared_ptr<FileWrapper> m_file;
};
