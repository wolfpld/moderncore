#include <stdio.h>
#include <tracy/Tracy.hpp>

#include "TaskDispatch.hpp"
#include "util/Logs.hpp"

TaskDispatch::TaskDispatch( size_t workers, const char* name, size_t numQueues )
    : m_queues( numQueues )
    , m_pendingTasks( 0 )
    , m_exit( false )
    , m_numWorkers( workers )
    , m_initDone( false )
{
    ZoneScoped;

    m_init = std::thread( [this, workers, name] {
        mclog( LogLevel::Info, "Creating %zu worker threads named '%s'", workers, name );

        m_workers.reserve( workers );
        for( size_t i=0; i<workers; i++ )
        {
            m_workers.emplace_back( [this, name, i]{ SetName( name, i ); Worker( i ); } );
        }
    } );
}

TaskDispatch::~TaskDispatch()
{
    WaitInit();

    m_exit.store( true, std::memory_order_release );
    m_pendingTasks.fetch_add( 1, std::memory_order_release );
    m_pendingTasks.notify_all();

    for( auto& worker : m_workers )
    {
        worker.join();
    }
}

void TaskDispatch::WaitInit()
{
    if( m_initDone.load( std::memory_order_relaxed ) ) return;

    std::lock_guard lock( m_initLock );
    if( !m_initDone.load( std::memory_order_acquire ) )
    {
        m_init.join();
        m_initDone.store( true, std::memory_order_release );
    }
}

void TaskDispatch::Queue( const std::function<void(void)>& f, size_t queue )
{
    QueueControl& q = m_queues[queue];
    {
        std::lock_guard lock( q.lock );
        q.tasks.emplace_back( f );
        m_pendingTasks.fetch_add( 1, std::memory_order_release );
    }
    m_pendingTasks.notify_one();
}

void TaskDispatch::Queue( std::function<void(void)>&& f, size_t queue )
{
    QueueControl& q = m_queues[queue];
    {
        std::lock_guard lock( q.lock );
        q.tasks.emplace_back( std::move( f ) );
        m_pendingTasks.fetch_add( 1, std::memory_order_release );
    }
    m_pendingTasks.notify_one();
}

void TaskDispatch::Sync( size_t queue )
{
    QueueControl& q = m_queues[queue];
    std::unique_lock lock( q.lock );
    while( !q.tasks.empty() )
    {
        auto f = std::move( q.tasks.back() );
        q.tasks.pop_back();
        q.jobs++;
        m_pendingTasks.fetch_sub( 1, std::memory_order_relaxed );
        lock.unlock();
        f();
        lock.lock();
        q.jobs--;
        if( q.jobs == 0 && q.tasks.empty() ) q.cv.notify_all();
    }
    q.cv.wait( lock, [&q]{ return q.jobs == 0 && q.tasks.empty(); } );
}

void TaskDispatch::Worker( size_t workerId )
{
    const size_t numQueues = m_queues.size();
    size_t nextQueue = workerId % numQueues;
    for(;;)
    {
        if( m_exit.load( std::memory_order_acquire ) ) return;
        if( m_pendingTasks.load( std::memory_order_acquire ) == 0 )
        {
            m_pendingTasks.wait( 0, std::memory_order_acquire );
            continue;
        }

        bool ran = false;
        for( size_t n=0; n<numQueues; n++ )
        {
            const size_t qi = ( nextQueue + n ) % numQueues;
            QueueControl& q = m_queues[qi];
            std::unique_lock lock( q.lock, std::try_to_lock );
            if( !lock.owns_lock() || q.tasks.empty() ) continue;

            auto f = std::move( q.tasks.back() );
            q.tasks.pop_back();
            q.jobs++;
            m_pendingTasks.fetch_sub( 1, std::memory_order_relaxed );
            lock.unlock();
            nextQueue = ( qi + 1 ) % numQueues;
            f();
            lock.lock();
            q.jobs--;
            if( q.jobs == 0 && q.tasks.empty() ) q.cv.notify_all();
            ran = true;
            break;
        }
        if( !ran ) std::this_thread::yield();
    }
}

void TaskDispatch::SetName( const char* name, size_t num )
{
    char tmp[128];
    snprintf( tmp, sizeof( tmp ), "%s #%zu", name, num );
    tracy::SetThreadName( tmp );
}
