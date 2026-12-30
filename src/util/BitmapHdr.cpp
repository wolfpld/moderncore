#include <cmath>
#include <exception>
#include <ImfStdIO.h>
#include <ImfRgbaFile.h>
#include <lcms2.h>
#include <stb_image_resize2.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <tracy/Tracy.hpp>
#include <unistd.h>

#if defined __F16C__
#  include <x86intrin.h>
#endif

#include "contrib/half.hpp"

#include "Bitmap.hpp"
#include "BitmapHdr.hpp"
#include "HalfConv.hpp"
#include "IccTransform.hpp"
#include "Logs.hpp"
#include "Panic.hpp"
#include "PixelBytes.hpp"
#include "Simd.hpp"
#include "TaskDispatch.hpp"

BitmapHdr::BitmapHdr( uint32_t width, uint32_t height, Colorspace colorspace, int orientation )
    : m_width( width )
    , m_height( height )
    , m_data( PixelAllocUninitialized<half_float::half>( width, height ) )
    , m_colorspace( colorspace )
    , m_orientation( orientation )
{
}

BitmapHdr::~BitmapHdr()
{
    free( m_data );
}

void BitmapHdr::Resize( uint32_t width, uint32_t height, TaskDispatch* td )
{
    auto newData = PixelAllocUninitialized<half_float::half>( width, height );
    STBIR_RESIZE resize;
    stbir_resize_init( &resize, m_data, m_width, m_height, 0, newData, width, height, 0, STBIR_RGBA, STBIR_TYPE_HALF_FLOAT );
    stbir_set_non_pm_alpha_speed_over_quality( &resize, 1 );
    if( td )
    {
        auto threads = td->NumWorkers() + 1;
        threads = stbir_build_samplers_with_splits( &resize, threads );
        CheckPanic( threads, "Failed to build resize samplers" );
        for( size_t i=0; i<threads; i++ )
        {
            td->Queue( [i, &resize, threads] {
                CheckPanic( stbir_resize_extended_split( &resize, i, 1 ), "Failed to resize image" );
            } );
        }
        td->Sync();
        stbir_free_samplers( &resize );
    }
    else
    {
        CheckPanic( stbir_resize_extended( &resize ), "Failed to resize image" );
    }
    free( m_data );
    m_data = newData;
    m_width = width;
    m_height = height;
}

std::unique_ptr<BitmapHdr> BitmapHdr::ResizeNew( uint32_t width, uint32_t height, TaskDispatch* td ) const
{
    auto ret = std::make_unique<BitmapHdr>( width, height, m_colorspace, m_orientation );
    STBIR_RESIZE resize;
    stbir_resize_init( &resize, m_data, m_width, m_height, 0, ret->m_data, width, height, 0, STBIR_RGBA, STBIR_TYPE_HALF_FLOAT );
    stbir_set_non_pm_alpha_speed_over_quality( &resize, 1 );
    if( td )
    {
        auto threads = td->NumWorkers() + 1;
        threads = stbir_build_samplers_with_splits( &resize, threads );
        CheckPanic( threads, "Failed to build resize samplers" );
        for( size_t i=0; i<threads; i++ )
        {
            td->Queue( [i, &resize, threads] {
                CheckPanic( stbir_resize_extended_split( &resize, i, 1 ), "Failed to resize image" );
            } );
        }
        td->Sync();
        stbir_free_samplers( &resize );
    }
    else
    {
        CheckPanic( stbir_resize_extended( &resize ), "Failed to resize image" );
    }
    return ret;
}

void BitmapHdr::Crop( uint32_t x, uint32_t y, uint32_t width, uint32_t height )
{
    CheckPanic( x + width <= m_width && y + height <= m_height, "Invalid crop" );

    auto data = PixelAllocUninitialized<half_float::half>( width, height );
    auto dst = data;
    auto src = m_data + ( size_t( y ) * m_width + x ) * 4;

    for( uint32_t i=0; i<height; i++ )
    {
        memcpy( dst, src, width * 4 * sizeof( half_float::half ) );
        src += m_width * 4;
        dst += width * 4;
    }

    free( m_data );
    m_data = data;
    m_width = width;
    m_height = height;
}

void BitmapHdr::FillBlack( uint32_t x, uint32_t y, uint32_t width, uint32_t height )
{
    CheckPanic( x + width <= m_width && y + height <= m_height, "Invalid fill" );

    auto row = m_data + ( size_t( y ) * m_width + x ) * 4;
    for( uint32_t i=0; i<height; i++ )
    {
        auto ptr = row;
        for( uint32_t j=0; j<width; j++ )
        {
            *ptr++ = 0;
            *ptr++ = 0;
            *ptr++ = 0;
            *ptr++ = 1;
        }
        row += m_width * 4;
    }
}

void BitmapHdr::SetAlpha( float alpha )
{
    half_float::half a( alpha );
    auto ptr = m_data;
    auto sz = PixelCount( m_width, m_height );

#if defined( __AVX512F__ ) && defined( __AVX512BW__ )
    while( sz >= 8 )
    {
        __m512i px = _mm512_loadu_si512( ptr );
        px = _mm512_mask_mov_epi16( px, 0x88888888, _mm512_set1_epi16( *(int16_t*)&a ) );
        _mm512_storeu_si512( ptr, px );
        ptr += 32;
        sz -= 8;
    }
#endif

    while( sz-- )
    {
        ptr[3] = a;
        ptr += 4;
    }
}

void BitmapHdr::NormalizeOrientation()
{
    if( m_orientation <= 1 ) return;

    switch( m_orientation )
    {
    case 2:
        FlipHorizontal();
        break;
    case 3:
        Rotate180();
        break;
    case 4:
        FlipVertical();
        break;
    case 5:
        Rotate270();
        FlipVertical();
        break;
    case 6:
        Rotate90();
        break;
    case 7:
        Rotate90();
        FlipVertical();
        break;
    case 8:
        Rotate270();
        break;
    default:
        Panic( "Invalid orientation value!" );
    }

    m_orientation = 1;
}

void BitmapHdr::SetColorspace( Colorspace colorspace, TaskDispatch* td )
{
    if( m_colorspace == colorspace )
    {
        mclog( LogLevel::Warning, "Requested a no-op colorspace transform." );
        return;
    }

    ZoneScoped;

    cmsToneCurve* linear = cmsBuildGamma( nullptr, 1 );
    cmsToneCurve* linear3[3] = { linear, linear, linear };

    auto profile709 = cmsCreateRGBProfile( &white709, &primaries709, linear3 );
    auto profile2020 = cmsCreateRGBProfile( &white709, &primaries2020, linear3 );

    auto profileIn = profile709;
    auto profileOut = profile2020;
    if( m_colorspace == Colorspace::BT2020 && colorspace == Colorspace::BT709 )
    {
        profileIn = profile2020;
        profileOut = profile709;
    }
    else if( m_colorspace != Colorspace::BT709 || colorspace != Colorspace::BT2020 )
    {
        Panic( "Invalid colorspace transform!" );
    }

    const auto sz = PixelCount( m_width, m_height );
    const IccTransform icc( profileIn, profileOut );
    if( !icc.RunHalf( td, (uint16_t*)m_data, sz ) )
    {
        Panic( "Failed to create colorspace transform!" );
    }

    cmsCloseProfile( profile709 );
    cmsCloseProfile( profile2020 );
    cmsFreeToneCurve( linear );

    m_colorspace = colorspace;
}

void BitmapHdr::FlipVertical()
{
    auto ptr1 = m_data;
    auto ptr2 = m_data + size_t( m_height - 1 ) * m_width * 4;
    auto tmp = PixelAllocUninitialized<half_float::half>( m_width, 1 );

    const auto rowBytes = size_t( m_width ) * 4 * sizeof( half_float::half );
    for( uint32_t y=0; y<m_height/2; y++ )
    {
        memcpy( tmp, ptr1, rowBytes );
        memcpy( ptr1, ptr2, rowBytes );
        memcpy( ptr2, tmp, rowBytes );
        ptr1 += m_width * 4;
        ptr2 -= m_width * 4;
    }

    free( tmp );
}

void BitmapHdr::FlipHorizontal()
{
    auto ptr = m_data;

    for( uint32_t y=0; y<m_height; y++ )
    {
        auto ptr1 = ptr;
        auto ptr2 = ptr + ( m_width - 1 ) * 4;

        for( uint32_t x=0; x<m_width/2; x++ )
        {
            half_float::half tmp[4];
            memcpy( tmp, ptr1, sizeof( tmp ) );
            memcpy( ptr1, ptr2, sizeof( tmp ) );
            memcpy( ptr2, tmp, sizeof( tmp ) );
            ptr1 += 4;
            ptr2 -= 4;
        }

        ptr += m_width * 4;
    }
}

void BitmapHdr::Rotate90()
{
    auto tmp = PixelAllocUninitialized<half_float::half>( m_width, m_height );

    auto src = m_data;
    auto dst = tmp;

    for( size_t y=0; y<m_height; y++ )
    {
        for( size_t x=0; x<m_width; x++ )
        {
            memcpy( dst + ( x * m_height + m_height - y - 1 ) * 4, src + ( y * m_width + x ) * 4, 4 * sizeof( half_float::half ) );
        }
    }

    free( m_data );
    m_data = tmp;
    std::swap( m_width, m_height );
}

void BitmapHdr::Rotate180()
{
    auto ptr1 = m_data;
    auto ptr2 = m_data + ( PixelCount( m_width, m_height ) - 1 ) * 4;

    for( size_t i=0; i<PixelCount( m_width, m_height ) / 2; i++ )
    {
        half_float::half tmp[4];
        memcpy( tmp, ptr1, sizeof( tmp ) );
        memcpy( ptr1, ptr2, sizeof( tmp ) );
        memcpy( ptr2, tmp, sizeof( tmp ) );
        ptr1 += 4;
        ptr2 -= 4;
    }
}

void BitmapHdr::Rotate270()
{
    auto tmp = PixelAllocUninitialized<half_float::half>( m_width, m_height );

    auto src = m_data;
    auto dst = tmp;

    for( size_t y=0; y<m_height; y++ )
    {
        for( size_t x=0; x<m_width; x++ )
        {
            memcpy( dst + ( ( m_width - x - 1 ) * m_height + y ) * 4, src + ( y * m_width + x ) * 4, 4 * sizeof( half_float::half ) );
        }
    }

    free( m_data );
    m_data = tmp;
    std::swap( m_width, m_height );
}

std::unique_ptr<Bitmap> BitmapHdr::Tonemap( ToneMap::Operator op )
{
    ZoneScoped;
    CheckPanic( m_colorspace == Colorspace::BT709, "Tone mapping requires BT.709 colorspace" );
    auto bmp = std::make_unique<Bitmap>( m_width, m_height, m_orientation );
    ToneMap::Process( op, (uint32_t*)bmp->Data(), m_data, PixelCount( m_width, m_height ) );
    return bmp;
}

bool BitmapHdr::SaveExr( const char* path ) const
{
    try
    {
        Imf::RgbaOutputFile output( path, m_width, m_height, Imf::WRITE_RGBA );
        output.setFrameBuffer( (const Imf::Rgba*)m_data, 1, m_width );
        output.writePixels( m_height );
    }
    catch( const std::exception& e )
    {
        mclog( LogLevel::Error, "Failed to save EXR: %s", e.what() );
        return false;
    }
    return true;
}

bool BitmapHdr::SaveExr( int fd ) const
{
    std::string str;
    try
    {
        Imf::StdOSStream buf;
        Imf::Header hdr( m_width, m_height );
        Imf::RgbaOutputFile output( buf, hdr );
        output.setFrameBuffer( (const Imf::Rgba*)m_data, 1, m_width );
        output.writePixels( m_height );

        str = buf.str();
    }
    catch( const std::exception& e )
    {
        mclog( LogLevel::Error, "Failed to save EXR: %s", e.what() );
        return false;
    }

    auto data = str.data();
    auto sz = str.size();

    while( sz > 0 )
    {
        auto chunk = std::min( sz, size_t( 64 * 1024 ) );
        auto cnt = write( fd, data, chunk );
        if( cnt <= 0 ) return false;
        data += cnt;
        sz -= cnt;
    }

    return true;
}
