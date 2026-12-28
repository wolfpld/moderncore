#include <algorithm>
#include <cassert>
#include <climits>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "image/block/BlockCodec.hpp"

namespace basisu
{
template<typename T>
class vector : public std::vector<T>
{
public:
    using std::vector<T>::vector;
    using std::vector<T>::operator=;

    uint32_t size_u32() const { return uint32_t( this->size() ); }
};

template<typename T>
inline T clamp( T v, T lo, T hi )
{
    return v < lo ? lo : ( v > hi ? hi : v );
}
}

#define BASISU_NOTE_UNUSED( x ) (void)( x )
#define BASISU_ASTC_HELPERS_IMPLEMENTATION
#include "contrib/basisu_astc_helpers.h"

static void EnsureAstcTables()
{
    static std::once_flag flag;
    std::call_once( flag, [] { astc_helpers::init_tables(); } );
}

static astc_helpers::decode_mode GetAstcDecodeMode( BlockFormat format )
{
    const size_t offset = size_t( format ) - size_t( BlockFormat::ASTC_4x4_UNORM );
    switch( offset % 3 )
    {
    case 0:
        return astc_helpers::cDecodeModeLDR8;
    case 1:
        return astc_helpers::cDecodeModeSRGB8;
    default:
        return astc_helpers::cDecodeModeHDR16;
    }
}

static void FillAstcErrorLdr( uint8_t* tile, uint32_t pixels )
{
    for( uint32_t i = 0; i < pixels; ++i )
    {
        tile[i * 4 + 0] = 0xFF;
        tile[i * 4 + 1] = 0;
        tile[i * 4 + 2] = 0xFF;
        tile[i * 4 + 3] = 0xFF;
    }
}

static void FillAstcErrorHdr( uint16_t* tile, uint32_t pixels )
{
    for( uint32_t i = 0; i < pixels * 4; ++i ) tile[i] = 0xFFFF;
}

void DecodeAstcBlock( BlockFormat format, const uint8_t* block, uint32_t* dst, uint32_t width )
{
    const auto mode = GetAstcDecodeMode( format );
    if( mode == astc_helpers::cDecodeModeHDR16 ) return;

    EnsureAstcTables();

    const auto& desc = Describe( format );
    const uint32_t bw = desc.blockW;
    const uint32_t bh = desc.blockH;
    const uint32_t pixels = bw * bh;

    alignas( 4 ) uint8_t tile[144 * 4];
    astc_helpers::log_astc_block logBlk;
    if( !astc_helpers::unpack_block( block, logBlk, bw, bh ) ||
        !astc_helpers::decode_block( logBlk, tile, bw, bh, mode ) )
    {
        FillAstcErrorLdr( tile, pixels );
    }

    for( uint32_t y = 0; y < bh; ++y )
    {
        for( uint32_t x = 0; x < bw; ++x )
        {
            memcpy( dst + y * width + x, tile + ( y * bw + x ) * 4, 4 );
        }
    }
}

void DecodeAstcBlockHdr( BlockFormat format, const uint8_t* block, uint16_t* dst, uint32_t width )
{
    if( GetAstcDecodeMode( format ) != astc_helpers::cDecodeModeHDR16 ) return;

    EnsureAstcTables();

    const auto& desc = Describe( format );
    const uint32_t bw = desc.blockW;
    const uint32_t bh = desc.blockH;
    const uint32_t pixels = bw * bh;

    uint16_t tile[144 * 4];
    astc_helpers::log_astc_block logBlk;
    if( !astc_helpers::unpack_block( block, logBlk, bw, bh ) ||
        !astc_helpers::decode_block( logBlk, tile, bw, bh, astc_helpers::cDecodeModeHDR16 ) )
    {
        FillAstcErrorHdr( tile, pixels );
    }

    for( uint32_t y = 0; y < bh; ++y )
    {
        for( uint32_t x = 0; x < bw; ++x )
        {
            const uint16_t* src = tile + ( y * bw + x ) * 4;
            uint16_t* out = dst + ( size_t( y ) * width + x ) * 4;
            out[0] = src[0];
            out[1] = src[1];
            out[2] = src[2];
            out[3] = src[3];
        }
    }
}
