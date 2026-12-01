#include <cmath>
#include <exception>
#include <ImfStdIO.h>
#include <ImfRgbaFile.h>
#include <lcms2.h>
#include <stb_image_resize2.h>
#include <string>
#include <tracy/Tracy.hpp>
#include <unistd.h>

#if defined __F16C__
#  include <x86intrin.h>
#endif

#include "contrib/half.hpp"
#include "HalfConv.hpp"

#include "BitmapHdr.hpp"
#include "BitmapHdrHalf.hpp"

#include "PixelBytes.hpp"
#include "Bitmap.hpp"
#include "IccTransform.hpp"
#include "Logs.hpp"
#include "Panic.hpp"
#include "PixelBytes.hpp"
#include "TaskDispatch.hpp"

BitmapHdrHalf::BitmapHdrHalf( const BitmapHdr& bmp )
    : m_width( bmp.Width() )
    , m_height( bmp.Height() )
    , m_data( PixelAlloc<half_float::half>( m_width, m_height ) )
    , m_colorspace( bmp.GetColorspace() )
    , m_orientation( bmp.Orientation() )
{
    auto src = bmp.Data();
    auto dst = m_data;
    auto sz = PixelChannelCount( m_width, m_height );

    HalfConv::FloatToHalf( src, dst, sz );
}

BitmapHdrHalf::BitmapHdrHalf( uint32_t width, uint32_t height, Colorspace colorspace, int orientation )
    : m_width( width )
    , m_height( height )
    , m_data( PixelAlloc<half_float::half>( width, height ) )
    , m_colorspace( colorspace )
    , m_orientation( orientation )
{
}

BitmapHdrHalf::~BitmapHdrHalf()
{
    delete[] m_data;
}

void BitmapHdrHalf::Resize( uint32_t width, uint32_t height, TaskDispatch* td )
{
    auto newData = PixelAlloc<half_float::half>( width, height );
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
    delete[] m_data;
    m_data = newData;
    m_width = width;
    m_height = height;
}

std::unique_ptr<BitmapHdrHalf> BitmapHdrHalf::ResizeNew( uint32_t width, uint32_t height, TaskDispatch* td ) const
{
    auto ret = std::make_unique<BitmapHdrHalf>( width, height, m_colorspace, m_orientation );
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

void BitmapHdrHalf::Crop( uint32_t x, uint32_t y, uint32_t width, uint32_t height )
{
    CheckPanic( x + width <= m_width && y + height <= m_height, "Invalid crop" );

    auto data = PixelAlloc<half_float::half>( width, height );
    auto dst = data;
    auto src = m_data + ( size_t( y ) * m_width + x ) * 4;

    for( uint32_t i=0; i<height; i++ )
    {
        memcpy( dst, src, width * 4 * sizeof( half_float::half ) );
        src += m_width * 4;
        dst += width * 4;
    }

    delete[] m_data;
    m_data = data;
    m_width = width;
    m_height = height;
}

void BitmapHdrHalf::FillBlack( uint32_t x, uint32_t y, uint32_t width, uint32_t height )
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

void BitmapHdrHalf::SetColorspace( Colorspace colorspace, TaskDispatch* td )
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

void BitmapHdrHalf::NormalizeOrientation()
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


void BitmapHdrHalf::FlipVertical()
{
    auto ptr1 = m_data;
    auto ptr2 = m_data + size_t( m_height - 1 ) * m_width * 4;
    auto tmp = PixelAlloc<half_float::half>( m_width, 1 );

    const auto rowBytes = size_t( m_width ) * 4 * sizeof( half_float::half );
    for( uint32_t y=0; y<m_height/2; y++ )
    {
        memcpy( tmp, ptr1, rowBytes );
        memcpy( ptr1, ptr2, rowBytes );
        memcpy( ptr2, tmp, rowBytes );
        ptr1 += m_width * 4;
        ptr2 -= m_width * 4;
    }

    delete[] tmp;
}

void BitmapHdrHalf::FlipHorizontal()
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

void BitmapHdrHalf::Rotate90()
{
    auto tmp = PixelAlloc<half_float::half>( m_width, m_height );

    auto src = m_data;
    auto dst = tmp;

    for( size_t y=0; y<m_height; y++ )
    {
        for( size_t x=0; x<m_width; x++ )
        {
            memcpy( dst + ( x * m_height + m_height - y - 1 ) * 4, src + ( y * m_width + x ) * 4, 4 * sizeof( half_float::half ) );
        }
    }

    delete[] m_data;
    m_data = tmp;
    std::swap( m_width, m_height );
}

void BitmapHdrHalf::Rotate180()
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

void BitmapHdrHalf::Rotate270()
{
    auto tmp = PixelAlloc<half_float::half>( m_width, m_height );

    auto src = m_data;
    auto dst = tmp;

    for( size_t y=0; y<m_height; y++ )
    {
        for( size_t x=0; x<m_width; x++ )
        {
            memcpy( dst + ( ( m_width - x - 1 ) * m_height + y ) * 4, src + ( y * m_width + x ) * 4, 4 * sizeof( half_float::half ) );
        }
    }

    delete[] m_data;
    m_data = tmp;
    std::swap( m_width, m_height );
}


std::unique_ptr<Bitmap> BitmapHdrHalf::Tonemap( ToneMap::Operator op )
{
    ZoneScoped;
    CheckPanic( m_colorspace == Colorspace::BT709, "Tone mapping requires BT.709 colorspace" );
    auto bmp = std::make_unique<Bitmap>( m_width, m_height, m_orientation );
    ToneMap::Process( op, (uint32_t*)bmp->Data(), m_data, size_t( m_width ) * m_height );
    return bmp;
}

bool BitmapHdrHalf::SaveExr( const char* path ) const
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

bool BitmapHdrHalf::SaveExr( int fd ) const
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
