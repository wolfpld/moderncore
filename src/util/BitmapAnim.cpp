#include <algorithm>
#include <errno.h>
#include <fcntl.h>
#include <limits>
#include <string.h>
#include <unistd.h>
#include <vector>
#include <zlib.h>

#include "BitmapAnim.hpp"
#include "Logs.hpp"
#include "PngExif.hpp"

namespace
{

bool WriteAll( int fd, const void* data, size_t size )
{
    const auto* ptr = (const uint8_t*)data;
    while( size > 0 )
    {
        const auto written = write( fd, ptr, size );
        if( written < 0 )
        {
            if( errno == EINTR ) continue;
            return false;
        }
        if( written == 0 ) return false;
        ptr += written;
        size -= written;
    }
    return true;
}

void WriteBE16( uint8_t* dst, uint16_t value )
{
    dst[0] = uint8_t( value >> 8 );
    dst[1] = uint8_t( value );
}

void WriteBE32( uint8_t* dst, uint32_t value )
{
    dst[0] = uint8_t( value >> 24 );
    dst[1] = uint8_t( value >> 16 );
    dst[2] = uint8_t( value >> 8 );
    dst[3] = uint8_t( value );
}

bool WriteChunk( int fd, const char* name, const uint8_t* data, size_t size )
{
    if( size > std::numeric_limits<uint32_t>::max() ) return false;

    uint8_t header[8];
    WriteBE32( header, uint32_t( size ) );
    memcpy( header + 4, name, 4 );
    if( !WriteAll( fd, header, sizeof( header ) ) ) return false;
    if( size > 0 && !WriteAll( fd, data, size ) ) return false;

    uLong crc = crc32( 0L, Z_NULL, 0 );
    crc = crc32( crc, (const Bytef*)name, 4 );
    if( size > 0 ) crc = crc32( crc, data, uInt( size ) );

    uint8_t crcBuf[4];
    WriteBE32( crcBuf, uint32_t( crc ) );
    return WriteAll( fd, crcBuf, sizeof( crcBuf ) );
}

bool CheckCompression( int level )
{
    if( level >= -1 && level <= 9 ) return true;
    mclog( LogLevel::Error, "APNG save failed: compression level %d out of range", level );
    return false;
}

bool CompressFrame( const Bitmap& bmp, int level, std::vector<uint8_t>& out )
{
    const uint32_t width = bmp.Width();
    const uint32_t height = bmp.Height();
    if( width == 0 || height == 0 ) return false;

    const size_t rowBytes = size_t( width ) * 4;
    const size_t rawSize = ( rowBytes + 1 ) * height;
    std::vector<uint8_t> raw( rawSize );

    const uint8_t* src = bmp.Data();
    uint8_t* dst = raw.data();
    for( uint32_t y = 0; y < height; y++ )
    {
        *dst++ = 0;
        memcpy( dst, src + size_t( y ) * rowBytes, rowBytes );
        dst += rowBytes;
    }

    uLongf compressedSize = compressBound( rawSize );
    out.resize( compressedSize );
    const int res = compress2( out.data(), &compressedSize, raw.data(), rawSize, level );
    if( res != Z_OK ) return false;
    out.resize( compressedSize );
    return true;
}

void EncodeDelay( uint32_t delayUs, uint16_t& delayNum, uint16_t& delayDen )
{
    if( delayUs == 0 )
    {
        delayNum = 0;
        delayDen = 1000;
        return;
    }

    const uint64_t ms = ( uint64_t( delayUs ) + 500 ) / 1000;
    if( ms > 0 && ms <= std::numeric_limits<uint16_t>::max() )
    {
        delayNum = uint16_t( ms );
        delayDen = 1000;
        return;
    }
    if( ms == 0 )
    {
        const uint64_t scaled = ( uint64_t( delayUs ) * 65535 + 500000 ) / 1000000;
        delayNum = uint16_t( std::clamp<uint64_t>( scaled, 1, std::numeric_limits<uint16_t>::max() ) );
        delayDen = 65535;
        return;
    }

    const uint64_t seconds = ( uint64_t( delayUs ) + 500000 ) / 1000000;
    delayNum = uint16_t( std::min<uint64_t>( std::max<uint64_t>( seconds, 1 ), std::numeric_limits<uint16_t>::max() ) );
    delayDen = 1;
}

} // namespace

BitmapAnim::BitmapAnim( uint32_t frameCount )
{
    m_frames.reserve( frameCount );
}

void BitmapAnim::AddFrame( std::shared_ptr<Bitmap> bmp, uint32_t delay_us )
{
    m_frames.push_back( { std::move( bmp ), delay_us } );
}

void BitmapAnim::Resize( uint32_t width, uint32_t height, TaskDispatch* td )
{
    for( auto& frame : m_frames )
    {
        frame.bmp->Resize( width, height, td );
    }
}

bool BitmapAnim::SaveApng( const char* path, int compression ) const
{
    if( !CheckCompression( compression ) ) return false;

    const int fd = open( path, O_WRONLY | O_CREAT | O_TRUNC, 0666 );
    if( fd < 0 )
    {
        mclog( LogLevel::Error, "Failed to open %s for writing", path );
        return false;
    }

    mclog( LogLevel::Info, "Saving APNG: %s", path );
    const bool ok = SaveApng( fd, compression );
    close( fd );
    return ok;
}

bool BitmapAnim::SaveApng( int fd, int compression ) const
{
    if( !CheckCompression( compression ) ) return false;
    if( m_frames.empty() ) return false;

    const auto* first = m_frames[0].bmp.get();
    if( !first ) return false;
    const uint32_t width = first->Width();
    const uint32_t height = first->Height();
    if( width == 0 || height == 0 ) return false;

    for( const auto& frame : m_frames )
    {
        if( !frame.bmp || frame.bmp->Width() != width || frame.bmp->Height() != height ) return false;
    }

    static constexpr char signature[] = "\x89PNG\r\n\x1a\n";
    if( !WriteAll( fd, signature, 8 ) ) return false;

    uint8_t ihdr[13];
    WriteBE32( ihdr, width );
    WriteBE32( ihdr + 4, height );
    ihdr[8] = 8;
    ihdr[9] = 6;
    ihdr[10] = 0;
    ihdr[11] = 0;
    ihdr[12] = 0;
    if( !WriteChunk( fd, "IHDR", ihdr, sizeof( ihdr ) ) ) return false;

    const int orientation = first->Orientation();
    if( orientation > 1 && orientation <= 8 )
    {
        uint8_t exif[ExifOrientationSize];
        BuildExifOrientation( orientation, exif );
        if( !WriteChunk( fd, "eXIf", exif, sizeof( exif ) ) ) return false;
    }

    uint8_t actl[8];
    WriteBE32( actl, uint32_t( m_frames.size() ) );
    WriteBE32( actl + 4, 0 );
    if( !WriteChunk( fd, "acTL", actl, sizeof( actl ) ) ) return false;

    uint32_t sequence = 0;
    std::vector<uint8_t> compressed;
    for( size_t i = 0; i < m_frames.size(); i++ )
    {
        const auto& frame = m_frames[i];

        uint16_t delayNum, delayDen;
        EncodeDelay( frame.delay_us, delayNum, delayDen );

        uint8_t fctl[26];
        WriteBE32( fctl, sequence++ );
        WriteBE32( fctl + 4, width );
        WriteBE32( fctl + 8, height );
        WriteBE32( fctl + 12, 0 );
        WriteBE32( fctl + 16, 0 );
        WriteBE16( fctl + 20, delayNum );
        WriteBE16( fctl + 22, delayDen );
        fctl[24] = 0;
        fctl[25] = 0;
        if( !WriteChunk( fd, "fcTL", fctl, sizeof( fctl ) ) ) return false;

        if( !CompressFrame( *frame.bmp, compression, compressed ) ) return false;

        if( i == 0 )
        {
            if( !WriteChunk( fd, "IDAT", compressed.data(), compressed.size() ) ) return false;
        }
        else
        {
            std::vector<uint8_t> fdat( 4 + compressed.size() );
            WriteBE32( fdat.data(), sequence++ );
            memcpy( fdat.data() + 4, compressed.data(), compressed.size() );
            if( !WriteChunk( fd, "fdAT", fdat.data(), fdat.size() ) ) return false;
        }
    }

    return WriteChunk( fd, "IEND", nullptr, 0 );
}

void BitmapAnim::NormalizeSize()
{
    if( m_frames.empty() ) return;

    bool normalize = false;
    uint32_t mw = m_frames[0].bmp->Width();
    uint32_t mh = m_frames[0].bmp->Height();

    for( size_t i=1; i<m_frames.size(); i++ )
    {
        const auto fw = m_frames[i].bmp->Width();
        const auto fh = m_frames[i].bmp->Height();
        if( fw != mw || fh != mh )
        {
            normalize = true;
            if( fw > mw ) mw = fw;
            if( fh > mh ) mh = fh;
        }
    }

    mclog( LogLevel::Info, "Animation size: %ux%u", mw, mh );

    if( normalize )
    {
        for( size_t i=0; i<m_frames.size(); i++ )
        {
            const auto fw = m_frames[i].bmp->Width();
            const auto fh = m_frames[i].bmp->Height();
            if( fw != mw || fh != mh )
            {
                mclog( LogLevel::Info, "Extending frame %zu (size %ux%u)", i, fw, fh );
                m_frames[i].bmp->Extend( mw, mh );
            }
        }
    }
}
