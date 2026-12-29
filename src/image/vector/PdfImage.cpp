#include <cairo.h>
#include <climits>
#include <dlfcn.h>
#include <glib-object.h>
#include <stdint.h>
#include <string.h>

#include "CairoImage.hpp"
#include "PdfImage.hpp"
#include "util/Bitmap.hpp"
#include "util/Panic.hpp"

using LoadPdf_t = void*(*)(int, const char*, GError**);
using GetPage_t = void*(*)(void*, int);
using GetPageSize_t = void(*)(void*, double*, double*);
using RenderPage_t = void(*)(void*, cairo_t*);

static LoadPdf_t LoadPdf = nullptr;
static GetPage_t GetPage = nullptr;
static GetPageSize_t GetPageSize = nullptr;
static RenderPage_t RenderPage = nullptr;

struct PdfLibraryLoader
{
    PdfLibraryLoader()
    {
        auto lib = dlopen( "libpoppler-glib.so", RTLD_LAZY );
        if( lib )
        {
            auto LoadPdf_f = (LoadPdf_t)dlsym( lib, "poppler_document_new_from_fd" );
            auto GetPage_f = (GetPage_t)dlsym( lib, "poppler_document_get_page" );
            auto GetPageSize_f = (GetPageSize_t)dlsym( lib, "poppler_page_get_size" );
            auto RenderPage_f = (RenderPage_t)dlsym( lib, "poppler_page_render_for_printing" );

            if( LoadPdf_f && GetPage_f && GetPageSize_f && RenderPage_f )
            {
                LoadPdf = LoadPdf_f;
                GetPage = GetPage_f;
                GetPageSize = GetPageSize_f;
                RenderPage = RenderPage_f;
            }
            else
            {
                dlclose( lib );
            }
        }
    };
};

static void EnsurePdfLibrary()
{
    static PdfLibraryLoader loader;
}

bool PdfImage::IsValidSignature( const uint8_t* buf, size_t size )
{
    return size >= 5 && memcmp( buf, "%PDF-", 5 ) == 0;
}

bool PdfImage::IsSupported()
{
    EnsurePdfLibrary();
    return LoadPdf != nullptr;
}

PdfImage::PdfImage( FileWrapper& file )
    : m_pdf( nullptr )
    , m_page( nullptr )
{
    fseek( file, 0, SEEK_SET );
    uint8_t hdr[5];
    if( fread( hdr, 1, 5, file ) == 5 && memcmp( hdr, "%PDF-", 5 ) == 0 )
    {
        EnsurePdfLibrary();
        if( LoadPdf )
        {
            m_pdf = LoadPdf( fileno( file ), nullptr, nullptr );
            if( m_pdf )
            {
                file.Release();

                m_page = GetPage( m_pdf, 0 );
                CheckPanic( m_page, "Failed to load PDF page" );

                double w, h;
                GetPageSize( m_page, &w, &h );
                if( w > 0 && h > 0 )
                {
                    m_width = w >= double( INT_MAX ) ? INT_MAX : int( w );
                    m_height = h >= double( INT_MAX ) ? INT_MAX : int( h );
                }
            }
        }
    }
}

PdfImage::~PdfImage()
{
    if( m_page ) g_object_unref( m_page );
    if( m_pdf ) g_object_unref( m_pdf );
}

bool PdfImage::IsValid() const
{
    return m_pdf != nullptr;
}

std::unique_ptr<Bitmap> PdfImage::Rasterize( int width, int height ) const
{
    CheckPanic( m_page, "Invalid PDF image" );
    if( width <= 0 || height <= 0 || width > INT_MAX / 4 || m_width <= 0 || m_height <= 0 ) return nullptr;

    const int stride = cairo_format_stride_for_width( CAIRO_FORMAT_ARGB32, width );
    if( stride <= 0 || size_t( height ) > SIZE_MAX / size_t( stride ) ) return nullptr;
    const size_t bytes = size_t( height ) * size_t( stride );
    auto data = new uint8_t[bytes];
    memset( data, 0, bytes );
    auto surface = cairo_image_surface_create_for_data( data, CAIRO_FORMAT_ARGB32, width, height, stride );
    auto cr = cairo_create( surface );
    cairo_scale( cr, float( width ) / m_width, float( height ) / m_height );

    RenderPage( m_page, cr );

    auto img = CairoToBitmap( surface );

    cairo_destroy( cr );
    cairo_surface_destroy( surface );
    delete[] data;

    return img;
}
