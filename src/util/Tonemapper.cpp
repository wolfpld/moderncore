#include <algorithm>
#include <cmath>

#include "contrib/half.hpp"

#include "Tonemapper.hpp"
#include "util/HalfConv.hpp"
#include "util/Panic.hpp"

namespace ToneMap
{

void Process( Operator op, uint32_t* dst, float* src, size_t sz )
{
    switch( op )
    {
    case Operator::AgX:
        AgX( dst, src, sz );
        break;
    case Operator::AgXGolden:
        AgXGolden( dst, src, sz );
        break;
    case Operator::AgXPunchy:
        AgXPunchy( dst, src, sz );
        break;
    case Operator::PbrNeutral:
        PbrNeutral( dst, src, sz );
        break;
    default:
        Panic( "Invalid tonemapper operator %d", int( op ) );
    }
}

void Process( Operator op, uint32_t* dst, const half_float::half* src, size_t sz )
{
    float scratch[4096 * 4];
    while( sz > 0 )
    {
        const auto chunk = std::min( sz, size_t( 4096 ) );
        HalfConv::HalfToFloat( src, scratch, chunk * 4 );
        Process( op, dst, scratch, chunk );
        src += chunk * 4;
        dst += chunk;
        sz -= chunk;
    }
}

float LinearToSrgb( float x )
{
    if( x <= 0.0031308f ) return 12.92f * x;
    return 1.055f * std::pow( x, 1.0f / 2.4f ) - 0.055f;
}

}
