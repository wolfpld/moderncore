#include <algorithm>
#include <tracy/Tracy.hpp>

#include "ImageProvider.hpp"
#include "ChunkSink.hpp"
#include "Orientation.hpp"
#include "image/ImageLoader.hpp"
#include "image/PngLoader.hpp"
#include "util/Bitmap.hpp"
#include "util/BitmapAnim.hpp"
#include "contrib/half.hpp"
#include "util/BitmapHdr.hpp"
#include "util/Logs.hpp"
#include "util/MemoryBuffer.hpp"
#include "util/TaskDispatch.hpp"
#include "util/Colorspace.hpp"
#include "util/VectorImage.hpp"

struct ImageProvider::Job
{
    int64_t id;
    std::string path;
    int fd;
    bool hdr;
    Callback callback;
    void* userData;
    Flags flags;
    std::shared_ptr<Bitmap> prepared;
    std::shared_ptr<BitmapHdr> preparedHdr;
    std::shared_ptr<BitmapAnim> preparedAnim;
    uint64_t generation = 0;
    ChunkSinkFactory chunkSink;
};

ImageProvider::ImageProvider( TaskDispatch& td )
    : m_shutdown( false )
    , m_currentJob( -1 )
    , m_nextId( 0 )
    , m_thread( [this] { Worker(); } )
    , m_td( td )
{
}

ImageProvider::~ImageProvider()
{
    {
        std::lock_guard lock( m_lock );
        m_shutdown.store( true, std::memory_order_release );
        m_cv.notify_all();
    }
    m_thread.join();
}

int64_t ImageProvider::LoadImage( const char* path, bool hdr, Callback callback, void* userData, Flags flags, ChunkSinkFactory chunkSink )
{
    ZoneScoped;
    const auto id = m_nextId++;
    std::lock_guard lock( m_lock );
    m_jobs.emplace_back( Job {
        .id = id,
        .path = path,
        .fd = -1,
        .hdr = hdr,
        .callback = callback,
        .userData = userData,
        .flags = flags,
        .chunkSink = std::move( chunkSink )
    } );
    m_cv.notify_one();
    return id;
}

int64_t ImageProvider::LoadImage( int fd, bool hdr, Callback callback, void* userData, const char* origin, Flags flags, ChunkSinkFactory chunkSink )
{
    ZoneScoped;
    const auto id = m_nextId++;
    std::lock_guard lock( m_lock );
    m_jobs.emplace_back( Job {
        .id = id,
        .path = origin,
        .fd = fd,
        .hdr = hdr,
        .callback = callback,
        .userData = userData,
        .flags = flags,
        .chunkSink = std::move( chunkSink )
    } );
    m_cv.notify_one();
    return id;
}

int64_t ImageProvider::UpdateBitmap( std::shared_ptr<Bitmap> bitmap, uint64_t generation, Callback callback, void* userData )
{
    ZoneScoped;
    const auto id = m_nextId++;
    std::lock_guard lock( m_lock );
    m_jobs.emplace_back( Job {
        .id = id,
        .path = {},
        .fd = -1,
        .hdr = false,
        .callback = callback,
        .userData = userData,
        .flags = {},
        .prepared = std::move( bitmap ),
        .generation = generation
    } );
    m_cv.notify_one();
    return id;
}

int64_t ImageProvider::UpdateBitmap( std::shared_ptr<BitmapHdr> bitmap, uint64_t generation, Callback callback, void* userData )
{
    ZoneScoped;
    const auto id = m_nextId++;
    std::lock_guard lock( m_lock );
    m_jobs.emplace_back( Job {
        .id = id,
        .path = {},
        .fd = -1,
        .hdr = true,
        .callback = callback,
        .userData = userData,
        .flags = {},
        .preparedHdr = std::move( bitmap ),
        .generation = generation
    } );
    m_cv.notify_one();
    return id;
}

int64_t ImageProvider::UpdateAnimation( std::shared_ptr<BitmapAnim> anim, uint64_t generation, Callback callback, void* userData )
{
    ZoneScoped;
    const auto id = m_nextId++;
    std::lock_guard lock( m_lock );
    m_jobs.emplace_back( Job {
        .id = id,
        .path = {},
        .fd = -1,
        .hdr = false,
        .callback = callback,
        .userData = userData,
        .flags = {},
        .preparedAnim = std::move( anim ),
        .generation = generation
    } );
    m_cv.notify_one();
    return id;
}

void ImageProvider::Cancel( int64_t id )
{
    ZoneScoped;
    std::unique_lock lock( m_lock );
    if( m_currentJob == id )
    {
        m_currentJob = -1;
    }
    else
    {
        auto it = std::ranges::find_if( m_jobs, [id]( const auto& job ) { return job.id == id; } );
        if( it != m_jobs.end() )
        {
            auto job = std::move( *it );
            m_jobs.erase( it );
            lock.unlock();
            job.callback( job.userData, job.id, Result::Cancelled, { .flags = job.flags } );
        }
    }
}

void ImageProvider::CancelAll()
{
    ZoneScoped;
    std::vector<Job> tmp;

    m_lock.lock();
    std::swap( tmp, m_jobs );
    m_currentJob = -1;
    m_lock.unlock();

    for( auto& job : tmp )
    {
        job.callback( job.userData, job.id, Result::Cancelled, { .flags = job.flags } );
    }
}

void ImageProvider::Worker()
{
    ZoneScoped;
    std::unique_lock lock( m_lock );
    while( !m_shutdown.load( std::memory_order_acquire ) )
    {
        m_currentJob = -1;
        m_cv.wait( lock, [this] { return !m_jobs.empty() || m_shutdown.load( std::memory_order_acquire ); } );
        if( m_shutdown.load( std::memory_order_acquire ) ) return;

        auto job = std::move( m_jobs.back() );
        m_jobs.pop_back();
        m_currentJob = job.id;
        lock.unlock();

        if( job.prepared || job.preparedHdr || job.preparedAnim )
        {
            lock.lock();
            const bool cancelled = m_currentJob == -1;
            lock.unlock();
            if( cancelled )
            {
                job.callback( job.userData, job.id, Result::Cancelled, { .flags = job.flags } );
            }
            else
            {
                job.callback( job.userData, job.id, Result::Success, {
                    .bitmap = std::move( job.prepared ),
                    .bitmapHdr = std::move( job.preparedHdr ),
                    .anim = std::move( job.preparedAnim ),
                    .flags = job.flags,
                    .mtime = {},
                    .generation = job.generation
                } );
            }
            lock.lock();
            continue;
        }

        ZoneScopedN( "Image load" );
        std::unique_ptr<Bitmap> bitmap;
        std::unique_ptr<BitmapHdr> bitmapHdr;
        std::unique_ptr<BitmapAnim> anim;
        struct timespec mtime = {};

        std::shared_ptr<DataBuffer> buffer;
        auto makeLoader = [&]() -> std::unique_ptr<ImageLoader>
        {
            if( job.fd >= 0 )
            {
                mclog( LogLevel::Info, "Loading image from file descriptor" );
                if( !buffer )
                {
                    buffer = job.flags.dndFd == 0 ?
                        std::make_shared<MemoryBuffer>( job.fd ) :
                        std::make_shared<MemoryBuffer>( job.fd, MemoryBuffer::Borrow );
                }
                return GetImageLoader( buffer, ToneMap::Operator::PbrNeutral, &m_td );
            }
            mclog( LogLevel::Info, "Loading image %s", job.path.c_str() );
            return GetImageLoader( job.path.c_str(), ToneMap::Operator::PbrNeutral, &m_td, &mtime );
        };
        std::unique_ptr<ImageLoader> loader;
        std::shared_ptr<Texture> chunkedTex;
        std::vector<std::shared_ptr<VlkFence>> chunkedFences;
        uint32_t chunkedW = 0, chunkedH = 0;
        int chunkedOrientation = 0;

        try
        {
            loader = makeLoader();
            if( !loader && job.fd < 0 )
            {
                auto vector = LoadVectorImage( job.path.c_str() );
                if( vector )
                {
                    bitmap = RasterizeVectorImage( *vector, int( job.flags.targetWidth ), int( job.flags.targetHeight ) );
                    if( bitmap )
                    {
                        mclog( LogLevel::Info, "Vector image rasterized: %ux%u", bitmap->Width(), bitmap->Height() );
                    }
                }
            }
            bool animated = loader && loader->IsAnimated();
            if( loader && !animated && job.chunkSink && loader->SupportsChunks() )
            {
                auto chunkBuf = job.chunkSink();
                if( chunkBuf )
                {
                    const bool hdrPath = loader->IsHdr() && job.hdr;
                    const bool ok = hdrPath ?
                        loader->LoadChunksHdr( *chunkBuf, Colorspace::BT2020 ) :
                        loader->LoadChunks( *chunkBuf );
                    if( ok )
                    {
                        auto taken = chunkBuf->Take();
                        chunkedTex = std::move( taken.texture );
                        chunkedFences = std::move( taken.fences );
                        chunkedW = taken.width;
                        chunkedH = taken.height;
                        chunkedOrientation = taken.orientation;
                    }
                    else
                    {
                        mclog( LogLevel::Debug, "Chunk mode failed, falling back to whole-frame decode" );
                        loader = makeLoader();
                        animated = loader && loader->IsAnimated();
                    }
                }
        }

        if( loader && !chunkedTex )
        {
            if( animated )
            {
                anim = loader->LoadAnim();
                if( anim && anim->FrameCount() > 0 )
                {
                    anim->NormalizeSize();
                }
                else
                {
                    anim.reset();
                }
            }

            if( !anim && loader->IsHdr() && ( job.hdr || loader->PreferHdr() ) )
            {
                bitmapHdr = loader->LoadHdr( job.hdr ? Colorspace::BT2020 : Colorspace::BT709 );
                if( bitmapHdr && !job.hdr )
                {
                    bitmap = std::make_unique<Bitmap>( bitmapHdr->Width(), bitmapHdr->Height(), bitmapHdr->Orientation() );
                    auto src = bitmapHdr->Data();
                    auto dst = bitmap->Data();
                    size_t sz = size_t( bitmapHdr->Width() ) * bitmapHdr->Height();
                    while( sz > 0 )
                    {
                        const auto chunk = std::min( sz, size_t( 16 * 1024 ) );
                        m_td.Queue( [src, dst, chunk] {
                            ToneMap::Process( ToneMap::Operator::PbrNeutral, (uint32_t*)dst, src, chunk );
                        } );
                        src += chunk * 4;
                        dst += chunk * 4;
                        sz -= chunk;
                    }
                    m_td.Sync();
                }
            }
            else if( !anim )
            {
                bitmap = loader->Load();
            }
        }
        }
        catch( const std::exception& e )
        {
            mclog( LogLevel::Error, "Image decode threw: %s", e.what() );
            m_td.Sync(); // drain tasks that may still reference the buffers reset below
            chunkedTex.reset();
            chunkedFences.clear();
            bitmap.reset();
            bitmapHdr.reset();
            anim.reset();
        }

        lock.lock();
        const bool cancelled = m_currentJob == -1;
        lock.unlock();

        if( cancelled )
        {
            job.callback( job.userData, job.id, Result::Cancelled, { .flags = job.flags } );
        }
        else if( chunkedTex )
        {
            mclog( LogLevel::Info, "Image loaded: %ux%u (chunks)", chunkedW, chunkedH );
            job.callback( job.userData, job.id, Result::Success, {
                .origin = job.path,
                .flags = job.flags,
                .mtime = mtime,
                .chunked = std::move( chunkedTex ),
                .chunkedFences = std::move( chunkedFences ),
                .chunkedWidth = chunkedW,
                .chunkedHeight = chunkedH,
                .chunkedOrientation = chunkedOrientation
            } );
        }
        else if( anim )
        {
            const auto& frame = anim->GetFrame( 0 );
            mclog( LogLevel::Info, "Animated image loaded: %ux%u, %zu frames", frame.bmp->Width(), frame.bmp->Height(), anim->FrameCount() );
            job.callback( job.userData, job.id, Result::Success, {
                .anim = std::move( anim ),
                .origin = job.path,
                .flags = job.flags,
                .mtime = mtime
            } );
        }
        else if( bitmap || bitmapHdr )
        {
            const int orientation = Orientation::Normalize( bitmap ? bitmap->Orientation() : bitmapHdr->Orientation() );
            const uint32_t srcW = bitmap ? bitmap->Width() : bitmapHdr->Width();
            const uint32_t srcH = bitmap ? bitmap->Height() : bitmapHdr->Height();
            mclog( LogLevel::Info, "Image loaded: %ux%u", Orientation::DisplayWidth( srcW, srcH, orientation ), Orientation::DisplayHeight( srcW, srcH, orientation ) );
            job.callback( job.userData, job.id, Result::Success, {
                .bitmap = std::move( bitmap ),
                .bitmapHdr = std::move( bitmapHdr ),
                .origin = job.path,
                .flags = job.flags,
                .mtime = mtime
            } );
        }
        else
        {
            mclog( LogLevel::Error, "Failed to load image %s", job.path.c_str() );
            job.callback( job.userData, job.id, Result::Error, { .flags = job.flags } );
        }

        lock.lock();
    }
}
