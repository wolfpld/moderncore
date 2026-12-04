#pragma once

#include <vector>

#include "RowSink.hpp"
#include "util/Tonemapper.hpp"

class TaskDispatch;

class TonemappingSink final : public RowSink
{
public:
    TonemappingSink( RowSink& downstream, ToneMap::Operator op, TaskDispatch* td );

    bool Begin( uint32_t width, uint32_t height, Colorspace colorspace, int orientation, bool hdr ) override;
    void Push( const void* rows, uint32_t count ) override;
    void Finish() override;
    void Abort() override;

private:
    RowSink* m_downstream;
    ToneMap::Operator m_tonemap;
    TaskDispatch* m_td;
    uint32_t m_width = 0;
    size_t m_pixels = 0;
    std::vector<uint8_t> m_sdr;
};
