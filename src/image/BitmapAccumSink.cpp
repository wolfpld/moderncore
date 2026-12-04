#include <string.h>

#include "BitmapAccumSink.hpp"
#include "contrib/half.hpp"
#include "util/Bitmap.hpp"
#include "util/BitmapHdr.hpp"
#include "util/Logs.hpp"
#include "util/Panic.hpp"

bool BitmapAccumSink::Begin( uint32_t width, uint32_t height, Colorspace colorspace, int orientation, bool hdr )
{
    if( !width || !height ) return false;

    m_width = width;
    m_height = height;
    m_row = 0;
    m_hdrFlag = hdr;

    try
    {
        if( hdr ) m_hdr = std::make_unique<BitmapHdr>( width, height, colorspace, orientation );
        else m_bmp = std::make_unique<Bitmap>( width, height, orientation );
    }
    catch( const std::bad_alloc& )
    {
        mclog( LogLevel::Error, "RowSink: out of memory allocating %ux%u bitmap", width, height );
        Abort();
        return false;
    }

    return true;
}

void BitmapAccumSink::Push( const void* rows, uint32_t count )
{
    CheckPanic( m_width > 0 && m_row + count <= m_height, "RowSink chunkBuf past image end" );

    const size_t rowBytes = (size_t)m_width * 4 * ( m_hdrFlag ? 2 : 1 );
    if( m_hdrFlag )
    {
        auto dst = m_hdr->Data() + (size_t)m_row * m_width * 4;
        memcpy( dst, rows, rowBytes * count );
    }
    else
    {
        auto dst = m_bmp->Data() + (size_t)m_row * m_width * 4;
        memcpy( dst, rows, rowBytes * count );
    }
    m_row += count;
}

void BitmapAccumSink::Abort()
{
    m_bmp.reset();
    m_hdr.reset();
    m_width = m_height = m_row = 0;
}

std::unique_ptr<Bitmap> BitmapAccumSink::TakeBitmap()
{
    return std::move( m_bmp );
}

std::unique_ptr<BitmapHdr> BitmapAccumSink::TakeBitmapHdr()
{
    return std::move( m_hdr );
}
