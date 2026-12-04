#include <algorithm>

#include "contrib/half.hpp"
#include "TonemappingSink.hpp"
#include "util/Panic.hpp"
#include "util/TaskDispatch.hpp"

TonemappingSink::TonemappingSink( RowSink& downstream, ToneMap::Operator op, TaskDispatch* td )
    : m_downstream( &downstream )
    , m_tonemap( op )
    , m_td( td )
{
}

bool TonemappingSink::Begin( uint32_t width, uint32_t height, Colorspace colorspace, int orientation, bool hdr )
{
    CheckPanic( hdr, "TonemappingSink requires HDR chunks" );

    m_width = width;
    m_pixels = 0;
    if( !m_downstream->Begin( width, height, Colorspace::BT709, orientation, false ) )
    {
        m_downstream = nullptr;
        return false;
    }

    return true;
}

void TonemappingSink::Push( const void* rows, uint32_t count )
{
    const size_t pixels = (size_t)m_width * count;
    if( m_sdr.size() < pixels * 4 ) m_sdr.resize( pixels * 4 );

    auto src = (const half_float::half*)rows;
    auto dst = m_sdr.data();
    size_t left = pixels;
    size_t off = 0;

    while( left > 0 )
    {
        const auto chunk = std::min( left, 16384 - ( m_pixels % 16384 ) );
        if( m_td )
        {
            m_td->Queue( [src, dst, chunk, off, tonemap = m_tonemap] {
                ToneMap::Process( tonemap, (uint32_t*)( dst + off * 4 ), src, chunk );
            } );
        }
        else
        {
            ToneMap::Process( m_tonemap, (uint32_t*)( dst + off * 4 ), src, chunk );
        }
        src += chunk * 4;
        off += chunk;
        m_pixels += chunk;
        left -= chunk;
    }

    if( m_td ) m_td->Sync();
    m_downstream->Push( dst, count );
}

void TonemappingSink::Finish()
{
    m_downstream->Finish();
}

void TonemappingSink::Abort()
{
    if( m_downstream ) m_downstream->Abort();
}
