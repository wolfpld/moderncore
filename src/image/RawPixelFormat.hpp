#pragma once

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "contrib/half.hpp"

enum class RawChannelType : uint8_t
{
    Unorm,
    Snorm,
    Float16,
    Float32,
    Float11,
    Float10,
    Float9E5,
};

struct RawChannelDesc
{
    RawChannelType type;
    uint16_t bitOffset;
    uint16_t bitWidth;
};

struct RawFormatDesc
{
    uint8_t bytesPerPixel;
    bool hdr;
    RawChannelDesc channels[4];
    uint16_t sharedExpBitOffset;
};

static constexpr RawChannelDesc RawCh( RawChannelType type, uint16_t bitOffset, uint16_t bitWidth )
{
    return { type, bitOffset, bitWidth };
}

static constexpr RawChannelDesc RawNone()
{
    return RawCh( RawChannelType::Unorm, 0, 0 );
}

static constexpr RawChannelDesc RawU( uint16_t bitOffset, uint16_t bitWidth )
{
    return RawCh( RawChannelType::Unorm, bitOffset, bitWidth );
}

static constexpr RawChannelDesc RawS( uint16_t bitOffset, uint16_t bitWidth )
{
    return RawCh( RawChannelType::Snorm, bitOffset, bitWidth );
}

static constexpr RawChannelDesc RawF16( uint16_t byteOffset )
{
    return RawCh( RawChannelType::Float16, uint16_t( byteOffset * 8 ), 16 );
}

static constexpr RawChannelDesc RawF32( uint16_t byteOffset )
{
    return RawCh( RawChannelType::Float32, uint16_t( byteOffset * 8 ), 32 );
}

static constexpr RawChannelDesc RawF11( uint16_t bitOffset )
{
    return RawCh( RawChannelType::Float11, bitOffset, 11 );
}

static constexpr RawChannelDesc RawF10( uint16_t bitOffset )
{
    return RawCh( RawChannelType::Float10, bitOffset, 10 );
}

static constexpr RawChannelDesc RawF9E5( uint16_t bitOffset )
{
    return RawCh( RawChannelType::Float9E5, bitOffset, 9 );
}

static constexpr RawFormatDesc RawDesc( uint8_t bytesPerPixel, bool hdr,
                                        RawChannelDesc r, RawChannelDesc g,
                                        RawChannelDesc b, RawChannelDesc a,
                                        uint16_t sharedExpBitOffset = 0 )
{
    return { bytesPerPixel, hdr, { r, g, b, a }, sharedExpBitOffset };
}

inline uint64_t RawReadLEBytes( const uint8_t* src, uint32_t bytes )
{
    uint64_t v = 0;
    for( uint32_t i = 0; i < bytes; ++i ) v |= uint64_t( src[i] ) << ( i * 8 );
    return v;
}

inline uint32_t RawExtractBits( const uint8_t* src, uint16_t bitOffset, uint16_t bitWidth )
{
    const uint32_t bytes = ( uint32_t( bitOffset ) + bitWidth + 7 ) / 8;
    const uint64_t mask = ( uint64_t( 1 ) << bitWidth ) - 1;
    return uint32_t( ( RawReadLEBytes( src, bytes ) >> bitOffset ) & mask );
}

inline uint8_t DecodeRawSdrChannel( const uint8_t* src, const RawChannelDesc& ch, uint8_t absent )
{
    if( ch.bitWidth == 0 ) return absent;
    const uint32_t v = RawExtractBits( src, ch.bitOffset, ch.bitWidth );
    if( ch.type == RawChannelType::Snorm )
    {
        int64_t s = int64_t( v );
        if( v & ( 1u << ( ch.bitWidth - 1 ) ) ) s -= int64_t( uint64_t( 1 ) << ch.bitWidth );
        const int64_t maxPos = ( int64_t( 1 ) << ( ch.bitWidth - 1 ) ) - 1;
        if( s < -maxPos ) s = -maxPos;
        else if( s > maxPos ) s = maxPos;
        return uint8_t( ( ( s + maxPos ) * 255 + maxPos ) / ( 2 * maxPos ) );
    }
    const uint64_t max = ( uint64_t( 1 ) << ch.bitWidth ) - 1;
    return uint8_t( ( uint64_t( v ) * 255 + max / 2 ) / max );
}

inline uint16_t RawFloatToHalfBits( float f )
{
    half_float::half h( f );
    uint16_t bits;
    memcpy( &bits, &h, sizeof( bits ) );
    return bits;
}

inline float DecodeRawPartialFloat( uint32_t v, uint32_t mantBits )
{
    const uint32_t exp = v >> mantBits;
    const uint32_t mant = v & ( ( 1u << mantBits ) - 1 );
    if( exp == 0 ) return ldexpf( float( mant ), 1 - 15 - int( mantBits ) );
    if( exp == 0x1F ) return mant != 0 ? NAN : INFINITY;
    return ldexpf( 1.f + float( mant ) / float( 1u << mantBits ), int( exp ) - 15 );
}

inline uint16_t DecodeRawHdrChannel( const uint8_t* src, const RawChannelDesc& ch,
                                     const RawFormatDesc& desc, uint16_t absent )
{
    if( ch.bitWidth == 0 ) return absent;
    switch( ch.type )
    {
    case RawChannelType::Float16:
        return uint16_t( RawReadLEBytes( src + ( ch.bitOffset / 8 ), 2 ) );
    case RawChannelType::Float32:
    {
        const uint32_t bits = uint32_t( RawReadLEBytes( src + ( ch.bitOffset / 8 ), 4 ) );
        float f;
        memcpy( &f, &bits, 4 );
        return RawFloatToHalfBits( f );
    }
    case RawChannelType::Float11:
        return RawFloatToHalfBits( DecodeRawPartialFloat( RawExtractBits( src, ch.bitOffset, 11 ), 6 ) );
    case RawChannelType::Float10:
        return RawFloatToHalfBits( DecodeRawPartialFloat( RawExtractBits( src, ch.bitOffset, 10 ), 5 ) );
    case RawChannelType::Float9E5:
    {
        const uint32_t exp = RawExtractBits( src, desc.sharedExpBitOffset, 5 );
        const uint32_t mant = RawExtractBits( src, ch.bitOffset, 9 );
        return RawFloatToHalfBits( ldexpf( float( mant ), int( exp ) - 24 ) );
    }
    default:
        return absent;
    }
}

inline void RawStoreHalfBits( half_float::half* dst, uint16_t bits )
{
    memcpy( dst, &bits, sizeof( bits ) );
}

inline bool RawIsByteAlignedSdr( const RawFormatDesc& desc )
{
    for( int i = 0; i < 4; ++i )
    {
        const auto& ch = desc.channels[i];
        if( ch.bitWidth == 0 ) continue;
        if( ch.type != RawChannelType::Unorm || ch.bitWidth != 8 || ( ch.bitOffset & 7 ) != 0 ) return false;
    }
    return true;
}

inline void DecodeRawSdrSurface( const uint8_t* src, size_t rowPitch, uint32_t width, uint32_t height,
                                 const RawFormatDesc& desc, uint8_t* dst )
{
    const uint32_t bpp = desc.bytesPerPixel;
    const auto& ch = desc.channels;

    if( RawIsByteAlignedSdr( desc ) )
    {
        const bool rPresent = ch[0].bitWidth != 0;
        const bool gPresent = ch[1].bitWidth != 0;
        const bool bPresent = ch[2].bitWidth != 0;
        const bool aPresent = ch[3].bitWidth != 0;
        const uint32_t rOff = ch[0].bitOffset >> 3;
        const uint32_t gOff = ch[1].bitOffset >> 3;
        const uint32_t bOff = ch[2].bitOffset >> 3;
        const uint32_t aOff = ch[3].bitOffset >> 3;

        for( uint32_t y = 0; y < height; ++y )
        {
            const uint8_t* rowSrc = src + size_t( y ) * rowPitch;
            uint8_t* rowDst = dst + size_t( y ) * width * 4;
            for( uint32_t x = 0; x < width; ++x )
            {
                const uint8_t* px = rowSrc + size_t( x ) * bpp;
                const size_t off = size_t( x ) * 4;
                rowDst[off + 0] = rPresent ? px[rOff] : 0;
                rowDst[off + 1] = gPresent ? px[gOff] : 0;
                rowDst[off + 2] = bPresent ? px[bOff] : 0;
                rowDst[off + 3] = aPresent ? px[aOff] : 255;
            }
        }
    }
    else
    {
        for( uint32_t y = 0; y < height; ++y )
        {
            const uint8_t* rowSrc = src + size_t( y ) * rowPitch;
            uint8_t* rowDst = dst + size_t( y ) * width * 4;
            for( uint32_t x = 0; x < width; ++x )
            {
                const uint8_t* px = rowSrc + size_t( x ) * bpp;
                const size_t off = size_t( x ) * 4;
                rowDst[off + 0] = DecodeRawSdrChannel( px, ch[0], 0 );
                rowDst[off + 1] = DecodeRawSdrChannel( px, ch[1], 0 );
                rowDst[off + 2] = DecodeRawSdrChannel( px, ch[2], 0 );
                rowDst[off + 3] = DecodeRawSdrChannel( px, ch[3], 255 );
            }
        }
    }
}

inline void UnpremultiplyAlpha( uint8_t* rgba, uint32_t width, uint32_t height )
{
    const size_t pixels = size_t( width ) * height;
    for( size_t i = 0; i < pixels; ++i )
    {
        uint8_t* p = rgba + i * 4;
        const uint32_t a = p[3];
        if( a == 0 )
        {
            p[0] = 0;
            p[1] = 0;
            p[2] = 0;
            continue;
        }
        if( a == 255 ) continue;
        for( int c = 0; c < 3; ++c )
        {
            const uint32_t v = ( uint32_t( p[c] ) * 255 + a / 2 ) / a;
            p[c] = uint8_t( v > 255 ? 255 : v );
        }
    }
}

inline void UnpremultiplyAlphaHdr( half_float::half* rgba, uint32_t width, uint32_t height )
{
    const size_t pixels = size_t( width ) * height;
    for( size_t i = 0; i < pixels; ++i )
    {
        half_float::half* p = rgba + i * 4;
        const float a = float( p[3] );
        if( a == 0.f )
        {
            p[0] = half_float::half( 0.f );
            p[1] = half_float::half( 0.f );
            p[2] = half_float::half( 0.f );
            continue;
        }
        if( a == 1.f ) continue;
        for( int c = 0; c < 3; ++c ) p[c] = half_float::half( float( p[c] ) / a );
    }
}

inline void DecodeRawHdrSurface( const uint8_t* src, size_t rowPitch, uint32_t width, uint32_t height,
                                 const RawFormatDesc& desc, half_float::half* dst )
{
    const uint32_t bpp = desc.bytesPerPixel;
    const auto& ch = desc.channels;

    for( uint32_t y = 0; y < height; ++y )
    {
        const uint8_t* rowSrc = src + size_t( y ) * rowPitch;
        half_float::half* rowDst = dst + size_t( y ) * width * 4;
        for( uint32_t x = 0; x < width; ++x )
        {
            const uint8_t* px = rowSrc + size_t( x ) * bpp;
            half_float::half* out = rowDst + size_t( x ) * 4;
            RawStoreHalfBits( out + 0, DecodeRawHdrChannel( px, ch[0], desc, 0x0000 ) );
            RawStoreHalfBits( out + 1, DecodeRawHdrChannel( px, ch[1], desc, 0x0000 ) );
            RawStoreHalfBits( out + 2, DecodeRawHdrChannel( px, ch[2], desc, 0x0000 ) );
            RawStoreHalfBits( out + 3, DecodeRawHdrChannel( px, ch[3], desc, 0x3C00 ) );
        }
    }
}
