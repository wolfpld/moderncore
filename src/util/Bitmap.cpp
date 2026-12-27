#include <stb_image_resize2.h>
#include <errno.h>
#include <png.h>
#include <stdexcept>
#include <string.h>
#include <tracy/Tracy.hpp>
#include <unistd.h>
#include <utility>

#include "Alloca.h"
#include "Bitmap.hpp"
#include "Panic.hpp"
#include "PixelBytes.hpp"
#include "PngExif.hpp"
#include "TaskDispatch.hpp"

#if defined __SSE2__
#  include <x86intrin.h>
#endif

Bitmap::Bitmap( uint32_t width, uint32_t height, int orientation )
    : m_width( width )
    , m_height( height )
    , m_data( PixelAlloc<uint8_t>( width, height ) )
    , m_orientation( orientation )
{
}

Bitmap::~Bitmap()
{
    delete[] m_data;
}

Bitmap::Bitmap( Bitmap&& other ) noexcept
    : m_width( other.m_width )
    , m_height( other.m_height )
    , m_data( other.m_data )
    , m_orientation( other.m_orientation )
{
    other.m_data = nullptr;
}

Bitmap& Bitmap::operator=( Bitmap&& other ) noexcept
{
    std::swap( m_width, other.m_width );
    std::swap( m_height, other.m_height );
    std::swap( m_data, other.m_data );
    std::swap( m_orientation, other.m_orientation );
    return *this;
}

void Bitmap::Resize( uint32_t width, uint32_t height, TaskDispatch* td )
{
    auto newData = PixelAlloc<uint8_t>( width, height );
    STBIR_RESIZE resize;
    stbir_resize_init( &resize, m_data, m_width, m_height, 0, newData, width, height, 0, STBIR_RGBA, STBIR_TYPE_UINT8_SRGB );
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

std::unique_ptr<Bitmap> Bitmap::ResizeNew( uint32_t width, uint32_t height, TaskDispatch* td ) const
{
    auto ret = std::make_unique<Bitmap>( width, height, m_orientation );
    STBIR_RESIZE resize;
    stbir_resize_init( &resize, m_data, m_width, m_height, 0, ret->m_data, width, height, 0, STBIR_RGBA, STBIR_TYPE_UINT8_SRGB );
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

void Bitmap::Extend( uint32_t width, uint32_t height )
{
    CheckPanic( width >= m_width && height >= m_height, "Invalid extension" );

    auto data = PixelAlloc<uint8_t>( width, height );
    auto stride = width - m_width;

    auto src = m_data;
    auto dst = data;

    for( uint32_t y=0; y<m_height; y++ )
    {
        memcpy( dst, src, m_width * 4 );
        src += m_width * 4;
        dst += m_width * 4;
        memset( dst, 0, stride * 4 );
        dst += stride * 4;
    }
    memset( dst, 0, PixelChannelCount( width, height - m_height ) );

    delete[] m_data;
    m_data = data;
    m_width = width;
    m_height = height;
}

void Bitmap::Crop( uint32_t x, uint32_t y, uint32_t width, uint32_t height )
{
    CheckPanic( x + width <= m_width && y + height <= m_height, "Invalid crop" );

    auto data = PixelAlloc<uint8_t>( width, height );
    auto dst = data;
    auto src = m_data + ( size_t( y ) * m_width + x ) * 4;

    for( uint32_t i=0; i<height; i++ )
    {
        memcpy( dst, src, width * 4 );
        src += m_width * 4;
        dst += width * 4;
    }

    delete[] m_data;
    m_data = data;
    m_width = width;
    m_height = height;
}

void Bitmap::FillBlack( uint32_t x, uint32_t y, uint32_t width, uint32_t height )
{
    CheckPanic( x + width <= m_width && y + height <= m_height, "Invalid fill" );

    constexpr uint32_t black = 0xff000000;
    auto row = (uint32_t*)( m_data + ( size_t( y ) * m_width + x ) * 4 );
    for( uint32_t i=0; i<height; i++ )
    {
        auto ptr = row;
        for( uint32_t j=0; j<width; j++ ) *ptr++ = black;
        row += m_width;
    }
}

void Bitmap::FlipVertical()
{
    auto ptr1 = m_data;
    auto ptr2 = m_data + size_t( m_height - 1 ) * m_width * 4;
    auto tmp = PixelAlloc<uint8_t>( m_width, 1 );

    for( uint32_t y=0; y<m_height/2; y++ )
    {
        memcpy( tmp, ptr1, m_width * 4 );
        memcpy( ptr1, ptr2, m_width * 4 );
        memcpy( ptr2, tmp, m_width * 4 );
        ptr1 += m_width * 4;
        ptr2 -= m_width * 4;
    }

    delete[] tmp;
}

void Bitmap::FlipHorizontal()
{
    auto ptr = (uint32_t*)m_data;

    for( uint32_t y=0; y<m_height; y++ )
    {
        auto ptr1 = ptr;
        auto ptr2 = ptr + m_width - 1;

        for( uint32_t x=0; x<m_width/2; x++ )
        {
            std::swap( *ptr1++, *ptr2-- );
        }

        ptr += m_width;
    }
}

void Bitmap::Rotate90()
{
    auto tmp = PixelAlloc<uint8_t>( m_width, m_height );

    auto src = (uint32_t*)m_data;
    auto dst = (uint32_t*)tmp;

    for( size_t y=0; y<m_height; y++ )
    {
        for( size_t x=0; x<m_width; x++ )
        {
            dst[x * m_height + m_height - y - 1] = src[y * m_width + x];
        }
    }

    delete[] m_data;
    m_data = tmp;
    std::swap( m_width, m_height );
}

void Bitmap::Rotate180()
{
    auto ptr1 = (uint32_t*)m_data;
    auto ptr2 = (uint32_t*)m_data + PixelCount( m_width, m_height ) - 1;

    for( size_t i=0; i<PixelCount( m_width, m_height ) / 2; i++ )
    {
        std::swap( *ptr1++, *ptr2-- );
    }
}

void Bitmap::Rotate270()
{
    auto tmp = PixelAlloc<uint8_t>( m_width, m_height );

    auto src = (uint32_t*)m_data;
    auto dst = (uint32_t*)tmp;

    for( uint32_t y=0; y<m_height; y++ )
    {
        for( uint32_t x=0; x<m_width; x++ )
        {
            dst[size_t( m_width - x - 1 ) * m_height + y] = src[size_t( y ) * m_width + x];
        }
    }

    delete[] m_data;
    m_data = tmp;
    std::swap( m_width, m_height );
}

void Bitmap::SetAlpha( uint8_t alpha )
{
    auto ptr = m_data;
    size_t sz = PixelCount( m_width, m_height );

    if( alpha == 0xFF )
    {
#ifdef __AVX512F__
        const auto alpha16 = _mm512_set1_epi32( alpha << 24 );
        while( sz >= 16 )
        {
            auto v = _mm512_loadu_si512( ptr );
            v = _mm512_or_si512( v, alpha16 );
            _mm512_storeu_si512( ptr, v );
            ptr += 16 * 4;
            sz -= 16;
        }
#endif
#ifdef __AVX2__
        const auto alpha8 = _mm256_set1_epi32( alpha << 24 );
        while( sz >= 8 )
        {
            auto v = _mm256_loadu_si256( (const __m256i*)ptr );
            v = _mm256_or_si256( v, alpha8 );
            _mm256_storeu_si256( (__m256i*)ptr, v );
            ptr += 8 * 4;
            sz -= 8;
        }
#endif
#ifdef __SSE2__
        const auto alpha4 = _mm_set1_epi32( alpha << 24 );
        while( sz >= 4 )
        {
            auto v = _mm_loadu_si128( (const __m128i*)ptr );
            v = _mm_or_si128( v, alpha4 );
            _mm_storeu_si128( (__m128i*)ptr, v );
            ptr += 4 * 4;
            sz -= 4;
        }
#endif
    }
    else
    {
#ifdef __AVX512F__
        const auto alpha16 = _mm512_set1_epi32( alpha << 24 );
        const auto mask16 = _mm512_set1_epi32( 0x00FFFFFF );
        while( sz >= 16 )
        {
            auto v = _mm512_loadu_si512( ptr );
            v = _mm512_and_si512( v, mask16 );
            v = _mm512_or_si512( v, alpha16 );
            _mm512_storeu_si512( ptr, v );
            ptr += 16 * 4;
            sz -= 16;
        }
#endif
#ifdef __AVX2__
        const auto alpha8 = _mm256_set1_epi32( alpha << 24 );
        const auto mask8 = _mm256_set1_epi32( 0x00FFFFFF );
        while( sz >= 8 )
        {
            auto v = _mm256_loadu_si256( (const __m256i*)ptr );
            v = _mm256_and_si256( v, mask8 );
            v = _mm256_or_si256( v, alpha8 );
            _mm256_storeu_si256( (__m256i*)ptr, v );
            ptr += 8 * 4;
            sz -= 8;
        }
#endif
#ifdef __SSE2__
        const auto alpha4 = _mm_set1_epi32( alpha << 24 );
        const auto mask4 = _mm_set1_epi32( 0x00FFFFFF );
        while( sz >= 4 )
        {
            auto v = _mm_loadu_si128( (const __m128i*)ptr );
            v = _mm_and_si128( v, mask4 );
            v = _mm_or_si128( v, alpha4 );
            _mm_storeu_si128( (__m128i*)ptr, v );
            ptr += 4 * 4;
            sz -= 4;
        }
#endif
    }

    ptr += 3;
    while( sz-- )
    {
        memset( ptr, alpha, 1 );
        ptr += 4;
    }
}

void Bitmap::NormalizeOrientation()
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

void Bitmap::BgrToRgb()
{
    auto sz = PixelCount( m_width, m_height );
    auto ptr = (uint32_t*)m_data;

#ifdef __AVX512F__
    while( sz >= 16 )
    {
        __m512i v = _mm512_loadu_si512( ptr );
        v = _mm512_shuffle_epi8( v, _mm512_set_epi64(
            0x3f3c3d3e3b38393a, 0x3734353633303132,
            0x2f2c2d2e2b28292a, 0x2724252623202122,
            0x1f1c1d1e1b18191a, 0x1714151613101112,
            0x0f0c0d0e0b08090a, 0x0704050603000102
        ) );
        _mm512_storeu_si512( ptr, v );
        ptr += 16;
        sz -= 16;
    }
#endif
#ifdef __AVX2__
    while( sz >= 8 )
    {
        __m256i v = _mm256_loadu_si256( (const __m256i*)ptr );
        v = _mm256_shuffle_epi8( v, _mm256_set_epi64x(
            0x1f1c1d1e1b18191a, 0x1714151613101112,
            0x0f0c0d0e0b08090a, 0x0704050603000102
        ) );
        _mm256_storeu_si256( (__m256i*)ptr, v );
        ptr += 8;
        sz -= 8;
    }
#endif
#ifdef __SSSE3__
    while( sz >= 4 )
    {
        __m128i v = _mm_loadu_si128( (const __m128i*)ptr );
        v = _mm_shuffle_epi8( v, _mm_set_epi64x( 0x0f0c0d0e0b08090a, 0x0704050603000102 ) );
        _mm_storeu_si128( (__m128i*)ptr, v );
        ptr += 4;
        sz -= 4;
    }
#endif

    while( sz-- )
    {
        uint32_t v = *ptr;
        v = (v & 0xff00ff00) | ((v & 0x00ff0000) >> 16) | ((v & 0x000000ff) << 16);
        *ptr++ = v;
    }
}

static bool CheckPngCompression( int compression )
{
    if( compression >= -1 && compression <= 9 ) return true;
    mclog( LogLevel::Error, "PNG save failed: compression level %d out of range", compression );
    return false;
}

bool Bitmap::SavePng( const char* path, int compression ) const
{
    if( !CheckPngCompression( compression ) ) return false;
    FILE* f = fopen( path, "wb" );
    if( !f )
    {
        mclog( LogLevel::Error, "Failed to open %s for writing", path );
        return false;
    }

    mclog( LogLevel::Info, "Saving PNG: %s", path );
    auto res = SavePng( fileno( f ), compression );
    fclose( f );

    return res;
}

namespace
{

struct PngWriteCtx
{
    png_structp png = nullptr;
    png_infop info = nullptr;
    ~PngWriteCtx()
    {
        if( png ) png_destroy_write_struct( &png, &info );
    }
};

void PngThrowWrite( png_structp, png_const_charp msg )
{
    throw std::runtime_error( msg );
}

void PngWarnWrite( png_structp, png_const_charp msg )
{
    mclog( LogLevel::Warning, "PNG write warning: %s", msg );
}

} // namespace

bool Bitmap::SavePng( int fd, int compression ) const
{
    ZoneScoped;

    if( !CheckPngCompression( compression ) ) return false;

    PngWriteCtx ctx;
    try
    {
        ctx.png = png_create_write_struct( PNG_LIBPNG_VER_STRING, nullptr, &PngThrowWrite, &PngWarnWrite );
        if( !ctx.png )
        {
            mclog( LogLevel::Error, "PNG save failed: out of memory" );
            return false;
        }
        ctx.info = png_create_info_struct( ctx.png );
        if( !ctx.info )
        {
            mclog( LogLevel::Error, "PNG save failed: out of memory" );
            return false;
        }

        png_set_compression_level( ctx.png, compression );
        png_set_write_fn( ctx.png, (png_voidp)(ptrdiff_t)fd, []( png_structp png, png_bytep data, size_t length )
        {
            auto ioPtr = (int)(ptrdiff_t)png_get_io_ptr( png );
            while( length > 0 )
            {
                auto cnt = write( ioPtr, data, length );
                if( cnt < 0 )
                {
                    if( errno == EINTR ) continue;
                    png_error( png, "Write error" );
                }
                if( cnt == 0 ) png_error( png, "Zero-length write" );
                data += cnt;
                length -= cnt;
            }
        }, nullptr );

        png_set_IHDR( ctx.png, ctx.info, m_width, m_height, 8, PNG_COLOR_TYPE_RGB_ALPHA, PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_BASE, PNG_FILTER_TYPE_BASE );
        png_set_sRGB( ctx.png, ctx.info, PNG_sRGB_INTENT_PERCEPTUAL );
        if( m_orientation > 1 && m_orientation <= 8 )
        {
            uint8_t exif[ExifOrientationSize];
            BuildExifOrientation( m_orientation, exif );
            png_set_eXIf_1( ctx.png, ctx.info, uint32_t( sizeof( exif ) ), exif );
        }

        png_write_info( ctx.png, ctx.info );

        auto ptr = (uint32_t*)m_data;
        for( int i=0; i<m_height; i++ )
        {
            png_write_rows( ctx.png, (png_bytepp)(&ptr), 1 );
            ptr += m_width;
        }

        png_write_end( ctx.png, ctx.info );
        return true;
    }
    catch( const std::exception& e )
    {
        mclog( LogLevel::Error, "PNG save failed: %s", e.what() );
        return false;
    }
}
