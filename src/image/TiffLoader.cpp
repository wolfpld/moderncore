#include <algorithm>
#include <string.h>
#include <vector>
#include <tiffio.h>

#include "BitmapAccumSink.hpp"
#include "RowSink.hpp"
#include "TiffLoader.hpp"
#include "util/Bitmap.hpp"
#include "util/BitmapHdr.hpp"
#include "util/FileWrapper.hpp"
#include "util/Logs.hpp"

TiffLoader::TiffLoader( std::shared_ptr<FileWrapper> file )
    : m_file( std::move( file ) )
    , m_tiff( nullptr )
{
    fseek( *m_file, 0, SEEK_SET );
    uint8_t hdr[4];
    if( fread( hdr, 1, 4, *m_file ) == 4 && ( memcmp( hdr, "II*\0", 4 ) == 0 || memcmp( hdr, "MM\0*", 4 ) == 0 ) )
    {
        fseek( *m_file, 0, SEEK_SET );
        fflush( *m_file );
        m_tiff = TIFFFdOpen( fileno( *m_file ), "<unknown>", "r" );
    }
}

TiffLoader::~TiffLoader()
{
    if( m_tiff ) TIFFClose( m_tiff );
}

bool TiffLoader::IsValidSignature( const uint8_t* buf, size_t size )
{
    if( size < 4 ) return false;
    return ( memcmp( buf, "II*\0", 4 ) == 0 || memcmp( buf, "MM\0*", 4 ) == 0 );
}

bool TiffLoader::IsValid() const
{
    return m_tiff != nullptr;
}

namespace
{
bool TiffStreamable( struct tiff* t, uint16_t& planarPhoto, uint16_t& spp )
{
    if( TIFFIsTiled( t ) ) return false;

    uint16_t planar = PLANARCONFIG_CONTIG, orient = ORIENTATION_TOPLEFT, bps = 0;
    TIFFGetFieldDefaulted( t, TIFFTAG_PLANARCONFIG, &planar );
    TIFFGetFieldDefaulted( t, TIFFTAG_ORIENTATION, &orient );
    TIFFGetFieldDefaulted( t, TIFFTAG_BITSPERSAMPLE, &bps );
    TIFFGetFieldDefaulted( t, TIFFTAG_SAMPLESPERPIXEL, &spp );
    if( !TIFFGetField( t, TIFFTAG_PHOTOMETRIC, &planarPhoto ) ) return false;

    if( planar != PLANARCONFIG_CONTIG ) return false;
    if( orient != ORIENTATION_TOPLEFT ) return false;
    if( bps != 8 ) return false;

    switch( planarPhoto )
    {
    case PHOTOMETRIC_MINISBLACK:
    case PHOTOMETRIC_MINISWHITE:
        return spp == 1;
    case PHOTOMETRIC_RGB:
        return spp >= 3 && spp <= 4;
    default:
        return false;
    }
}
}

std::unique_ptr<Bitmap> TiffLoader::Load()
{
    if( !m_tiff ) return nullptr;

    uint32_t width = 0, height = 0;
    TIFFGetField( m_tiff, TIFFTAG_IMAGEWIDTH, &width );
    TIFFGetField( m_tiff, TIFFTAG_IMAGELENGTH, &height );

    uint16_t photo = 0, spp = 0;
    if( !TiffStreamable( m_tiff, photo, spp ) )
    {
        auto bmp = std::make_unique<Bitmap>( width, height );
        if( TIFFReadRGBAImageOriented( m_tiff, width, height, (uint32_t*)bmp->Data(), ORIENTATION_TOPLEFT ) == 0 ) return nullptr;

        return bmp;
    }

    BitmapAccumSink sink;
    if( !LoadChunks( sink ) ) return nullptr;

    return sink.TakeBitmap();
}

bool TiffLoader::LoadChunks( RowSink& sink )
{
    if( !m_tiff ) return false;

    uint32_t width = 0, height = 0;
    TIFFGetField( m_tiff, TIFFTAG_IMAGEWIDTH, &width );
    TIFFGetField( m_tiff, TIFFTAG_IMAGELENGTH, &height );

    uint16_t photo = 0, spp = 0;
    if( !TiffStreamable( m_tiff, photo, spp ) )
    {
        if( !sink.Begin( width, height, Colorspace::BT709, 0, false ) )
        {
            sink.Abort();
            return false;
        }
        std::unique_ptr<Bitmap> bmp;
        try
        {
            bmp = std::make_unique<Bitmap>( width, height );
        }
        catch( const std::bad_alloc& )
        {
            mclog( LogLevel::Error, "TIFF: out of memory staging %ux%u decode", width, height );
            sink.Abort();
            return false;
        }
        if( TIFFReadRGBAImageOriented( m_tiff, width, height, (uint32_t*)bmp->Data(), ORIENTATION_TOPLEFT ) == 0 )
        {
            sink.Abort();
            return false;
        }
        sink.Push( bmp->Data(), height );
        sink.Finish();
        return true;
    }

    if( !sink.Begin( width, height, Colorspace::BT709, 0, false ) )
    {
        sink.Abort();
        return false;
    }

    const uint32_t chunkRows = std::max<uint32_t>( 1, std::min<uint32_t>( height, (uint32_t)( 1024 * 1024 / std::max( (size_t)width * 4, (size_t) 1 ) ) ) );
    std::vector<uint8_t> chunkBuf;
    std::vector<uint8_t> scan;
    try
    {
        chunkBuf.resize( (size_t)width * 4 * chunkRows );
        scan.resize( std::max( size_t( TIFFScanlineSize( m_tiff ) ), size_t( 1 ) ) );
    }
    catch( const std::bad_alloc& )
    {
        mclog( LogLevel::Error, "TIFF: out of memory staging %ux%u chunks", width, height );
        sink.Abort();
        return false;
    }

    const bool gray = photo == PHOTOMETRIC_MINISBLACK || photo == PHOTOMETRIC_MINISWHITE;

    for( uint32_t y = 0; y < height; y += chunkRows )
    {
        const uint32_t n = std::min( chunkRows, height - y );
        for( uint32_t i = 0; i < n; i++ )
        {
            if( TIFFReadScanline( m_tiff, scan.data(), y + i, 0 ) < 0 )
            {
                sink.Abort();
                return false;
            }
            auto dst = chunkBuf.data() + (size_t)i * width * 4;
            if( gray )
            {
                for( uint32_t x = 0; x < width; x++ )
                {
                    const uint8_t v = photo == PHOTOMETRIC_MINISWHITE ? (uint8_t)( 255 - scan[x] ) : scan[x];
                    dst[x * 4 + 0] = v;
                    dst[x * 4 + 1] = v;
                    dst[x * 4 + 2] = v;
                    dst[x * 4 + 3] = 0xFF;
                }
            }
            else if( spp == 4 )
            {
                memcpy( dst, scan.data(), (size_t)width * 4 );
            }
            else
            {
                for( uint32_t x = 0; x < width; x++ )
                {
                    dst[x * 4 + 0] = scan[x * 3 + 0];
                    dst[x * 4 + 1] = scan[x * 3 + 1];
                    dst[x * 4 + 2] = scan[x * 3 + 2];
                    dst[x * 4 + 3] = 0xFF;
                }
            }
        }
        sink.Push( chunkBuf.data(), n );
    }

    sink.Finish();

    return true;
}
