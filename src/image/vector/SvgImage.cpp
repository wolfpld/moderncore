#include <algorithm>
#include <cairo.h>
#include <climits>
#include <glib.h>
#include <librsvg/rsvg.h>
#include <math.h>
#include <stdint.h>
#include <string.h>
#include <zlib.h>

#include "CairoImage.hpp"
#include "SvgImage.hpp"
#include "util/Bitmap.hpp"
#include "util/DataBuffer.hpp"
#include "util/FileBuffer.hpp"
#include "util/Logs.hpp"
#include "util/Panic.hpp"

SvgImage::SvgImage( FileWrapper& file )
    : SvgImage( std::make_shared<FileBuffer>( file ) )
{
}

SvgImage::SvgImage( std::shared_ptr<DataBuffer> buf )
    : m_buf( std::move( buf ) )
    , m_stream( g_memory_input_stream_new_from_data( m_buf->data(), m_buf->size(), nullptr ) )
    , m_handle( rsvg_handle_new_from_stream_sync( m_stream, nullptr, RSVG_HANDLE_FLAGS_NONE, nullptr, nullptr ) )
{
    if( m_handle )
    {
        rsvg_handle_set_dpi( m_handle, 96 );

        double w, h;
        if( rsvg_handle_get_intrinsic_size_in_pixels( m_handle, &w, &h ) && w > 0 && h > 0 )
        {
            m_width = w >= double( INT_MAX ) ? INT_MAX : int( ceil( w ) );
            m_height = h >= double( INT_MAX ) ? INT_MAX : int( ceil( h ) );
        }
    }
}

SvgImage::~SvgImage()
{
    if( m_handle ) g_object_unref( m_handle );
    g_object_unref( m_stream );
}

bool SvgImage::IsValid() const
{
    return m_handle != nullptr;
}

std::unique_ptr<Bitmap> SvgImage::Rasterize( int width, int height ) const
{
    CheckPanic( m_handle, "Invalid SVG image" );
    if( !m_handle ) return nullptr;

    if( width <= 0 || height <= 0 || width > INT_MAX / 4 ) return nullptr;
    CheckPanic( width - 2 * int( m_border ) > 0 && height - 2 * int( m_border ) > 0, "Invalid rasterize size (%d×%d, with %d px border)", width, height, m_border );

    const int stride = cairo_format_stride_for_width( CAIRO_FORMAT_ARGB32, width );
    if( stride <= 0 || size_t( height ) > SIZE_MAX / size_t( stride ) ) return nullptr;
    const size_t bytes = size_t( height ) * size_t( stride );
    auto data = new uint8_t[bytes];
    memset( data, 0, bytes );
    auto surface = cairo_image_surface_create_for_data( data, CAIRO_FORMAT_ARGB32, width, height, stride );
    auto cr = cairo_create( surface );

    RsvgRectangle viewbox = { double( m_border ), double( m_border ), double( width - 2 * m_border ), double( height - 2 * m_border ) };
    if( !rsvg_handle_render_document( m_handle, cr, &viewbox, nullptr ) )
    {
        cairo_destroy( cr );
        cairo_surface_destroy( surface );
        delete[] data;
        return nullptr;
    }

    auto img = CairoToBitmap( surface );

    cairo_destroy( cr );
    cairo_surface_destroy( surface );
    delete[] data;

    return img;
}

static size_t DecodeXmlPrefix( const uint8_t* src, size_t sz, char* dst, size_t dstSize )
{
    enum class Encoding
    {
        Utf8,
        Utf16LE,
        Utf16BE,
        Utf32LE,
        Utf32BE,
    };

    Encoding encoding = Encoding::Utf8;
    size_t offset = 0;

    if( sz >= 4 && src[0] == 0xFF && src[1] == 0xFE && src[2] == 0x00 && src[3] == 0x00 )
    {
        encoding = Encoding::Utf32LE;
        offset = 4;
    }
    else if( sz >= 4 && src[0] == 0x00 && src[1] == 0x00 && src[2] == 0xFE && src[3] == 0xFF )
    {
        encoding = Encoding::Utf32BE;
        offset = 4;
    }
    else if( sz >= 2 && src[0] == 0xFF && src[1] == 0xFE )
    {
        encoding = Encoding::Utf16LE;
        offset = 2;
    }
    else if( sz >= 2 && src[0] == 0xFE && src[1] == 0xFF )
    {
        encoding = Encoding::Utf16BE;
        offset = 2;
    }
    else if( sz >= 3 && src[0] == 0xEF && src[1] == 0xBB && src[2] == 0xBF )
    {
        offset = 3;
    }
    else if( sz >= 4 && src[0] == 0x3C && src[1] == 0x00 && src[2] == 0x00 && src[3] == 0x00 )
    {
        encoding = Encoding::Utf32LE;
    }
    else if( sz >= 4 && src[0] == 0x00 && src[1] == 0x00 && src[2] == 0x00 && src[3] == 0x3C )
    {
        encoding = Encoding::Utf32BE;
    }
    else if( sz >= 4 && src[0] == 0x3C && src[1] == 0x00 && src[2] == 0x3F && src[3] == 0x00 )
    {
        encoding = Encoding::Utf16LE;
    }
    else if( sz >= 4 && src[0] == 0x00 && src[1] == 0x3C && src[2] == 0x00 && src[3] == 0x3F )
    {
        encoding = Encoding::Utf16BE;
    }

    if( encoding == Encoding::Utf8 )
    {
        const size_t n = std::min( sz - offset, dstSize );
        memcpy( dst, src + offset, n );
        return n;
    }

    size_t out = 0;
    if( encoding == Encoding::Utf16LE || encoding == Encoding::Utf16BE )
    {
        for( size_t i = offset; i + 2 <= sz && out < dstSize; i += 2 )
        {
            const uint32_t cp = encoding == Encoding::Utf16LE
                ? src[i] | ( uint32_t( src[i + 1] ) << 8 )
                : ( uint32_t( src[i] ) << 8 ) | src[i + 1];
            dst[out++] = cp < 0x80 ? char( cp ) : '?';
        }
        return out;
    }

    for( size_t i = offset; i + 4 <= sz && out < dstSize; i += 4 )
    {
        const uint32_t cp = encoding == Encoding::Utf32LE
            ? src[i] | ( uint32_t( src[i + 1] ) << 8 ) | ( uint32_t( src[i + 2] ) << 16 ) | ( uint32_t( src[i + 3] ) << 24 )
            : ( uint32_t( src[i] ) << 24 ) | ( uint32_t( src[i + 1] ) << 16 ) | ( uint32_t( src[i + 2] ) << 8 ) | src[i + 3];
        dst[out++] = cp < 0x80 ? char( cp ) : '?';
    }
    return out;
}

static bool LooksLikeSvg( const char* buf, size_t sz )
{
    size_t pos = 0;

    while( pos < sz )
    {
        while( pos < sz && ( buf[pos] == ' ' || buf[pos] == '\t' || buf[pos] == '\r' || buf[pos] == '\n' ) ) pos++;
        if( pos >= sz || buf[pos] != '<' ) return false;

        if( pos + 4 <= sz && memcmp( buf + pos, "<!--", 4 ) == 0 )
        {
            pos += 4;
            bool found = false;
            while( pos + 3 <= sz )
            {
                if( memcmp( buf + pos, "-->", 3 ) == 0 )
                {
                    pos += 3;
                    found = true;
                    break;
                }
                pos++;
            }
            if( !found ) return false;
        }
        else if( pos + 2 <= sz && memcmp( buf + pos, "<?", 2 ) == 0 )
        {
            pos += 2;
            bool found = false;
            while( pos + 2 <= sz )
            {
                if( memcmp( buf + pos, "?>", 2 ) == 0 )
                {
                    pos += 2;
                    found = true;
                    break;
                }
                pos++;
            }
            if( !found ) return false;
        }
        else if( pos + 9 <= sz && memcmp( buf + pos, "<!DOCTYPE", 9 ) == 0 )
        {
            pos += 9;
            int subsetDepth = 0;
            char quote = 0;
            bool found = false;
            while( pos < sz )
            {
                if( quote )
                {
                    const char c = buf[pos++];
                    if( c == quote ) quote = 0;
                    continue;
                }
                if( pos + 4 <= sz && memcmp( buf + pos, "<!--", 4 ) == 0 )
                {
                    pos += 4;
                    bool closed = false;
                    while( pos + 3 <= sz )
                    {
                        if( memcmp( buf + pos, "-->", 3 ) == 0 )
                        {
                            pos += 3;
                            closed = true;
                            break;
                        }
                        pos++;
                    }
                    if( !closed ) return false;
                    continue;
                }
                if( pos + 2 <= sz && memcmp( buf + pos, "<?", 2 ) == 0 )
                {
                    pos += 2;
                    bool closed = false;
                    while( pos + 2 <= sz )
                    {
                        if( memcmp( buf + pos, "?>", 2 ) == 0 )
                        {
                            pos += 2;
                            closed = true;
                            break;
                        }
                        pos++;
                    }
                    if( !closed ) return false;
                    continue;
                }

                const char c = buf[pos++];
                if( c == '"' || c == '\'' )
                {
                    quote = c;
                }
                else if( c == '[' )
                {
                    subsetDepth++;
                }
                else if( c == ']' )
                {
                    if( subsetDepth > 0 ) subsetDepth--;
                }
                else if( c == '>' && subsetDepth == 0 )
                {
                    found = true;
                    break;
                }
            }
            if( !found ) return false;
        }
        else
        {
            if( pos + 4 > sz || memcmp( buf + pos, "<svg", 4 ) != 0 ) return false;
            if( pos + 4 >= sz ) return false;
            const char c = buf[pos + 4];
            return c == '>' || c == '/' || c == ':' || c == ' ' || c == '\t' || c == '\r' || c == '\n';
        }
    }
    return false;
}

static size_t InflateGzipPrefix( const uint8_t* src, size_t sz, char* dst, size_t dstSize )
{
    z_stream strm{};
    if( inflateInit2( &strm, 16 + MAX_WBITS ) != Z_OK ) return 0;

    strm.next_in = const_cast<Bytef*>( src );
    strm.avail_in = uInt( std::min<size_t>( sz, UINT_MAX ) );
    strm.next_out = reinterpret_cast<Bytef*>( dst );
    strm.avail_out = uInt( std::min<size_t>( dstSize, UINT_MAX ) );

    while( strm.avail_out > 0 && strm.avail_in > 0 )
    {
        const int ret = inflate( &strm, Z_NO_FLUSH );
        if( ret == Z_STREAM_END )
        {
            if( inflateReset( &strm ) != Z_OK ) break;
            continue;
        }
        if( ret != Z_OK ) break;
    }

    const size_t produced = size_t( strm.next_out - reinterpret_cast<Bytef*>( dst ) );
    inflateEnd( &strm );
    return produced;
}

bool SvgImage::IsValidSignature( const uint8_t* buf, size_t size )
{
    uint8_t inflated[4096];
    const uint8_t* xml = buf;
    size_t xmlSize = size;

    if( size >= 2 && buf[0] == 0x1F && buf[1] == 0x8B )
    {
        xmlSize = InflateGzipPrefix( buf, size, reinterpret_cast<char*>( inflated ), sizeof( inflated ) );
        xml = inflated;
    }

    char text[4096];
    const size_t textSize = DecodeXmlPrefix( xml, xmlSize, text, sizeof( text ) );
    return LooksLikeSvg( text, textSize );
}
