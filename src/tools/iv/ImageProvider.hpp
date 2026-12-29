#pragma once

#include <atomic>
#include <functional>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <stdint.h>
#include <string>
#include <thread>
#include <time.h>
#include <vector>

class Bitmap;
class BitmapAnim;
class BitmapHdr;
class DataBuffer;
class TaskDispatch;
class Texture;
class TextureChunkSink;
class VlkFence;

class ImageProvider
{
public:
    enum class Result
    {
        Success,
        Error,
        Cancelled
    };

    struct Flags
    {
        int dndFd;
        bool preserveView;
        uint32_t targetWidth;
        uint32_t targetHeight;
    };

    struct ReturnData
    {
        std::shared_ptr<Bitmap> bitmap;
        std::shared_ptr<BitmapHdr> bitmapHdr;
        std::shared_ptr<BitmapAnim> anim;
        std::string origin;
        Flags flags;
        struct timespec mtime;
        uint64_t generation = 0;
        std::shared_ptr<Texture> chunked;
        std::vector<std::shared_ptr<VlkFence>> chunkedFences;
        uint32_t chunkedWidth = 0;
        uint32_t chunkedHeight = 0;
        int chunkedOrientation = 0;
    };

    using Callback = void (*)(void *, int64_t, Result, ReturnData);

    using ChunkSinkFactory = std::function<std::unique_ptr<TextureChunkSink>()>;

    ImageProvider( TaskDispatch& td );
    ~ImageProvider();

    int64_t LoadImage( const char* path, bool hdr, Callback callback, void* userData, Flags flags = {}, ChunkSinkFactory chunkSink = {} );
    int64_t LoadImage( int fd, bool hdr, Callback callback, void* userData, const char* origin, Flags flags = {}, ChunkSinkFactory chunkSink = {} );

    int64_t UpdateBitmap( std::shared_ptr<Bitmap> bitmap, uint64_t generation, Callback callback, void* userData );
    int64_t UpdateBitmap( std::shared_ptr<BitmapHdr> bitmap, uint64_t generation, Callback callback, void* userData );
    int64_t UpdateAnimation( std::shared_ptr<BitmapAnim> anim, uint64_t generation, Callback callback, void* userData );

    void Cancel( int64_t id );
    void CancelAll();

private:
    struct Job;

    void Worker();

    int64_t m_currentJob;
    int64_t m_nextId;
    std::vector<Job> m_jobs;

    std::atomic<bool> m_shutdown;
    std::mutex m_lock;
    std::condition_variable m_cv;
    std::thread m_thread;

    TaskDispatch& m_td;
};
