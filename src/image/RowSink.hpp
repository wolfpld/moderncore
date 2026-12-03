#pragma once

#include <stdint.h>

#include "util/Colorspace.hpp"

class RowSink
{
public:
    virtual ~RowSink() = default;

    [[nodiscard]] virtual bool Begin( uint32_t width, uint32_t height, Colorspace colorspace, int orientation, bool hdr ) = 0;
    virtual void Push( const void* rows, uint32_t count ) = 0;
    virtual void Finish() = 0;
    virtual void Abort() = 0;
};
