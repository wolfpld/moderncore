#include <cairo.h>
#include <glib.h>
#include <librsvg/rsvg.h>
#include <math.h>
#include <string.h>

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
        if( rsvg_handle_get_intrinsic_size_in_pixels( m_handle, &w, &h ) )
        {
            m_width = ceil( w );
            m_height = ceil( h );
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

    CheckPanic( width - 2 * int( m_border ) > 0 && height - 2 * int( m_border ) > 0, "Invalid rasterize size (%d×%d, with %d px border)", width, height, m_border );

    const auto stride = cairo_format_stride_for_width( CAIRO_FORMAT_ARGB32, width );
    auto data = new uint8_t[height * stride];
    memset( data, 0, height * stride );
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
