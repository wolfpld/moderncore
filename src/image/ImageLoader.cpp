#include <algorithm>
#include <cmath>
#include <concepts>
#include <stdint.h>
#include <sys/stat.h>
#include <tracy/Tracy.hpp>

#include "DdsLoader.hpp"
#include "DicomLoader.hpp"
#include "ExrLoader.hpp"
#include "GifLoader.hpp"
#include "HeifLoader.hpp"
#include "ImageLoader.hpp"
#include "RowSink.hpp"
#include "JpgLoader.hpp"
#include "JxlLoader.hpp"
#include "KtxLoader.hpp"
#include "PcxLoader.hpp"
#include "PngLoader.hpp"
#include "PvrLoader.hpp"
#include "RawLoader.hpp"
#include "StbImageLoader.hpp"
#include "TiffLoader.hpp"
#include "WebpLoader.hpp"
#include "WinCursorLoader.hpp"
#include "XCursorLoader.hpp"
#include "util/Bitmap.hpp"
#include "util/BitmapAnim.hpp"
#include "util/BitmapHdr.hpp"
#include "util/DataBuffer.hpp"
#include "util/FileWrapper.hpp"
#include "util/Logs.hpp"
#include "util/VectorImage.hpp"
#include "vector/PdfImage.hpp"
#include "vector/SvgImage.hpp"

template<typename T>
concept ImageLoaderConcept = requires( T loader, const std::shared_ptr<FileWrapper>& file )
{
    { loader.IsValid() } -> std::convertible_to<bool>;
    { loader.Load() } -> std::convertible_to<std::unique_ptr<Bitmap>>;
};

template<ImageLoaderConcept T, typename... Args>
static inline std::unique_ptr<ImageLoader> CheckImageLoader( const std::shared_ptr<FileWrapper>& file, Args&&... args )
{
    auto loader = std::make_unique<T>( file, std::forward<Args>( args )... );
    if( loader->IsValid() ) return loader;
    return nullptr;
}

template<ImageLoaderConcept T, typename... Args>
static inline std::unique_ptr<ImageLoader> CheckImageLoader( const uint8_t* buf, size_t size, const std::shared_ptr<FileWrapper>& file, Args&&... args )
{
    if( !T::IsValidSignature( buf, size ) ) return nullptr;
    auto loader = std::make_unique<T>( file, std::forward<Args>( args )... );
    if( loader->IsValid() ) return loader;
    return nullptr;
}

template<ImageLoaderConcept T, typename... Args>
static inline std::unique_ptr<ImageLoader> CheckImageLoader( const std::shared_ptr<DataBuffer>& buffer, Args&&... args )
{
    auto loader = std::make_unique<T>( buffer, std::forward<Args>( args )... );
    if( loader->IsValid() ) return loader;
    return nullptr;
}

std::unique_ptr<BitmapAnim> ImageLoader::LoadAnim()
{
    return nullptr;
}

std::unique_ptr<BitmapHdr> ImageLoader::LoadHdr( Colorspace colorspace )
{
    return nullptr;
}

bool ImageLoader::LoadChunks( RowSink& sink )
{
    auto bmp = Load();
    if( !bmp ) return false;
    if( !sink.Begin( bmp->Width(), bmp->Height(), Colorspace::BT709, bmp->Orientation(), false ) )
    {
        sink.Abort();
        return false;
    }
    sink.Push( bmp->Data(), bmp->Height() );
    sink.Finish();
    return true;
}

bool ImageLoader::LoadChunksHdr( RowSink& sink, Colorspace colorspace )
{
    auto hdr = LoadHdr( colorspace );
    if( !hdr ) return false;
    if( !sink.Begin( hdr->Width(), hdr->Height(), hdr->GetColorspace(), hdr->Orientation(), true ) )
    {
        sink.Abort();
        return false;
    }
    sink.Push( hdr->Data(), hdr->Height() );
    sink.Finish();
    return true;
}

std::unique_ptr<ImageLoader> GetImageLoader( const char* path, ToneMap::Operator tonemap, TaskDispatch* td, struct timespec* mtime )
{
    ZoneScoped;

    auto file = std::make_shared<FileWrapper>( path, "rb" );
    if( !*file )
    {
        mclog( LogLevel::Error, "Image %s does not exist.", path );
        return nullptr;
    }

    uint8_t buf[12];       // Loaders test at most 12 bytes.
    const size_t sz = fread( buf, 1, sizeof( buf ), *file );
    if( sz == 0 )
    {
        mclog( LogLevel::Error, "Image %s is empty.", path );
        return nullptr;
    }

    if( mtime )
    {
        struct stat st;
        if( fstat( fileno( *file ), &st ) == 0 )
        {
#ifdef __APPLE__
            *mtime = st.st_mtimespec;
#else
            *mtime = st.st_mtim;
#endif
        }
    }

    if( auto loader = CheckImageLoader<PngLoader>( buf, sz, file, tonemap, td ); loader ) return loader;
    if( auto loader = CheckImageLoader<JpgLoader>( buf, sz, file, td ); loader ) return loader;
    if( auto loader = CheckImageLoader<JxlLoader>( buf, sz, file, td ); loader ) return loader;
    if( auto loader = CheckImageLoader<WebpLoader>( buf, sz, file ); loader ) return loader;
    if( auto loader = CheckImageLoader<HeifLoader>( buf, sz, file, tonemap, td ); loader ) return loader;
    if( auto loader = CheckImageLoader<PvrLoader>( buf, sz, file, tonemap, td ); loader ) return loader;
    if( auto loader = CheckImageLoader<DdsLoader>( buf, sz, file, tonemap, td ); loader ) return loader;
    if( auto loader = CheckImageLoader<KtxLoader>( buf, sz, file, tonemap, td ); loader ) return loader;
    if( auto loader = CheckImageLoader<PcxLoader>( buf, sz, file ); loader ) return loader;
    if( auto loader = CheckImageLoader<DicomLoader>( file ); loader ) return loader;
    if( auto loader = CheckImageLoader<GifLoader>( buf, sz, file ); loader ) return loader;
    if( auto loader = CheckImageLoader<WinCursorLoader>( buf, sz, file ); loader ) return loader;
    if( auto loader = CheckImageLoader<StbImageLoader>( file ); loader ) return loader;
    if( auto loader = CheckImageLoader<ExrLoader>( buf, sz, file, tonemap, td ); loader ) return loader;
    if( auto loader = CheckImageLoader<RawLoader>( file, td ); loader ) return loader;
    if( auto loader = CheckImageLoader<TiffLoader>( buf, sz, file ); loader ) return loader;
    if( auto loader = CheckImageLoader<XCursorLoader>( buf, sz, file ); loader ) return loader;

    mclog( LogLevel::Debug, "Raster image loaders can't open %s", path );
    return nullptr;
}

std::unique_ptr<ImageLoader> GetImageLoader( const std::shared_ptr<DataBuffer>& buffer, ToneMap::Operator tonemap, TaskDispatch* td )
{
    ZoneScoped;

    if( auto loader = CheckImageLoader<PngLoader>( buffer, tonemap, td ); loader ) return loader;
    if( auto loader = CheckImageLoader<ExrLoader>( buffer, tonemap, td ); loader ) return loader;

    return nullptr;
}

std::unique_ptr<Bitmap> LoadImage( const char* path )
{
    ZoneScoped;
    mclog( LogLevel::Info, "Loading image %s", path );

    auto loader = GetImageLoader( path, ToneMap::Operator::PbrNeutral );
    if( loader ) return loader->Load();
    return nullptr;
}

std::unique_ptr<VectorImage> LoadVectorImage( const char* path )
{
    ZoneScoped;

    FileWrapper file( path, "rb" );
    if( !file )
    {
        mclog( LogLevel::Error, "Vector image %s does not exist.", path );
        return nullptr;
    }

    mclog( LogLevel::Info, "Loading vector image %s", path );

    if( auto img = std::make_unique<SvgImage>( file ); img->IsValid() ) return img;
    if( auto img = std::make_unique<PdfImage>( file ); img->IsValid() ) return img;

    mclog( LogLevel::Info, "Vector loaders can't open %s", path );
    return nullptr;
}

bool IsVectorImage( const char* path )
{
    FileWrapper file( path, "rb" );
    if( !file ) return false;

    uint8_t buf[4096];
    const size_t sz = fread( buf, 1, sizeof( buf ), file );
    if( PdfImage::IsValidSignature( buf, sz ) && PdfImage::IsSupported() ) return true;
    return SvgImage::IsValidSignature( buf, sz );
}

std::unique_ptr<Bitmap> RasterizeVectorImage( const VectorImage& image, int targetWidth, int targetHeight )
{
    int width = image.Width();
    int height = image.Height();
    if( width <= 0 || height <= 0 )
    {
        width = targetWidth;
        height = targetHeight;
    }
    if( width <= 0 || height <= 0 ) return nullptr;

    const uint64_t pixels = uint64_t( width ) * uint64_t( height );
    if( width > int( MaxVectorImageDimension ) || height > int( MaxVectorImageDimension ) || pixels > MaxVectorImagePixels )
    {
        const int sourceWidth = width;
        const int sourceHeight = height;
        const double dimensionScale = std::min(
            double( MaxVectorImageDimension ) / double( width ),
            double( MaxVectorImageDimension ) / double( height )
        );
        const double pixelScale = std::sqrt( double( MaxVectorImagePixels ) / double( pixels ) );
        const double scale = std::min( dimensionScale, pixelScale );
        width = std::max( 1, int( double( width ) * scale ) );
        height = std::max( 1, int( double( height ) * scale ) );
        mclog( LogLevel::Warning, "Vector image %dx%d exceeds raster limit, rasterizing at %dx%d", sourceWidth, sourceHeight, width, height );
    }

    return image.Rasterize( width, height );
}
