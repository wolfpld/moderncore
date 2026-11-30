#include <lz4.h>
#include <memory>
#include <string.h>

#include "TilePack.hpp"
#include "util/Panic.hpp"

namespace
{
void RowDiff( const uint8_t* src, uint8_t* dst, uint32_t pitch, uint32_t bpp )
{
    const size_t rowBytes = size_t( pitch ) * bpp;
    memcpy( dst, src, rowBytes );
    for( uint32_t r = 1; r < pitch; r++ )
    {
        const uint8_t* prev = src + size_t( r - 1 ) * rowBytes;
        const uint8_t* cur = src + size_t( r ) * rowBytes;
        uint8_t* out = dst + size_t( r ) * rowBytes;
        for( size_t i = 0; i < rowBytes; i++ ) out[i] = uint8_t( cur[i] - prev[i] );
    }
}

void RowUndiff( uint8_t* data, uint32_t pitch, uint32_t bpp )
{
    const size_t rowBytes = size_t( pitch ) * bpp;
    for( uint32_t r = 1; r < pitch; r++ )
    {
        const uint8_t* prev = data + size_t( r - 1 ) * rowBytes;
        uint8_t* cur = data + size_t( r ) * rowBytes;
        for( size_t i = 0; i < rowBytes; i++ ) cur[i] = uint8_t( cur[i] + prev[i] );
    }
}

void SplitPlanes( const uint8_t* src, uint8_t* dst, size_t pixels )
{
    for( size_t i = 0; i < pixels; i++ )
    {
        for( uint32_t b = 0; b < 8; b++ ) dst[b * pixels + i] = src[i * 8 + b];
    }
}

void MergePlanes( const uint8_t* src, uint8_t* dst, size_t pixels )
{
    for( size_t i = 0; i < pixels; i++ )
    {
        for( uint32_t b = 0; b < 8; b++ ) dst[i * 8 + b] = src[b * pixels + i];
    }
}
}

namespace TilePack
{
uint32_t PackBound( uint32_t pitch, uint32_t bpp )
{
    return 4 + uint32_t( LZ4_compressBound( int( uint64_t( pitch ) * pitch * bpp ) ) );
}

uint32_t Pack( const void* tile, uint32_t pitch, uint32_t bpp, uint8_t* out, uint32_t outCap )
{
    CheckPanic( bpp == 4 || bpp == 8, "TilePack: unsupported bpp %u", bpp );
    const size_t size = size_t( pitch ) * pitch * bpp;
    CheckPanic( outCap >= 4 + size, "TilePack: out capacity %u below raw bound", outCap );
    uint8_t* payload = out + 4;
    std::unique_ptr<uint8_t[]> planeBuf = std::make_unique_for_overwrite<uint8_t[]>( size );
    const uint8_t* toCompress = planeBuf.get();

    if( bpp == 4 )
    {
        RowDiff( static_cast<const uint8_t*>( tile ), planeBuf.get(), pitch, bpp );
    }
    else
    {
        SplitPlanes( static_cast<const uint8_t*>( tile ), planeBuf.get(), size_t( pitch ) * pitch );
    }

    const int c = LZ4_compress_default( (const char*)toCompress, (char*)payload, int( size ), int( outCap - 4 ) );

    const bool compressed = c > 0 && size_t( c ) < size;
    uint32_t payloadSize = compressed ? uint32_t( c ) : uint32_t( size );
    if( !compressed ) memcpy( payload, toCompress, size );
    memcpy( out, &payloadSize, 4 );
    return 4 + payloadSize;
}

void Unpack( const uint8_t* blob, uint32_t blobSize, uint8_t* dst, uint8_t* temp, uint32_t pitch, uint32_t bpp )
{
    CheckPanic( bpp == 4 || bpp == 8, "TilePack: unsupported bpp %u", bpp );
    const size_t size = size_t( pitch ) * pitch * bpp;
    CheckPanic( blobSize >= 4, "Corrupt tile blob" );
    uint32_t payloadSize;
    memcpy( &payloadSize, blob, 4 );
    CheckPanic( payloadSize <= blobSize - 4, "Corrupt tile blob" );
    const bool storedRaw = payloadSize >= size;
    if( storedRaw )
    {
        memcpy( bpp == 8 ? temp : dst, blob + 4, size );
    }
    else
    {
        uint8_t* target = bpp == 8 ? temp : dst;
        const int dec = LZ4_decompress_safe( (const char*)( blob + 4 ), (char*)target, int( payloadSize ), int( size ) );
        CheckPanic( dec == int( size ), "Tile blob decompress mismatch" );
    }

    if( bpp == 4 )
    {
        RowUndiff( dst, pitch, bpp );
    }
    else
    {
        MergePlanes( temp, dst, size_t( pitch ) * pitch );
    }
}
}
