#pragma once

#include <memory>

#include "RowSink.hpp"

class Bitmap;
class BitmapHdr;

class BitmapAccumSink final : public RowSink
{
public:
    bool Begin( uint32_t width, uint32_t height, Colorspace colorspace, int orientation, bool hdr ) override;
    void Push( const void* rows, uint32_t count ) override;
    void Finish() override {}
    void Abort() override;

    [[nodiscard]] std::unique_ptr<Bitmap> TakeBitmap();
    [[nodiscard]] std::unique_ptr<BitmapHdr> TakeBitmapHdr();

private:
    std::unique_ptr<Bitmap> m_bmp;
    std::unique_ptr<BitmapHdr> m_hdr;
    uint32_t m_width = 0;
    uint32_t m_height = 0;
    uint32_t m_row = 0;
    bool m_hdrFlag = false;
};
