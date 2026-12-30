#pragma once

#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "util/NoCopy.hpp"

class TaskDispatch
{
public:
    TaskDispatch( size_t workers, const char* name, size_t numQueues = 1 );
    ~TaskDispatch();

    NoCopy( TaskDispatch );

    void WaitInit();

    void Queue( const std::function<void(void)>& f, size_t queue = 0 );
    void Queue( std::function<void(void)>&& f, size_t queue = 0 );

    void Sync( size_t queue = 0 );

    [[nodiscard]] size_t NumWorkers() const { return m_numWorkers; }
    [[nodiscard]] size_t NumQueues() const { return m_queues.size(); }

private:
    struct QueueControl
    {
        std::vector<std::function<void(void)>> tasks;
        std::mutex lock;
        std::condition_variable cv;
        size_t jobs = 0;
    };

    void Worker( size_t workerId );
    void SetName( const char* name, size_t num );

    std::vector<QueueControl> m_queues;
    std::atomic<size_t> m_pendingTasks;
    std::atomic<bool> m_exit;

    std::vector<std::thread> m_workers;
    size_t m_numWorkers;

    std::thread m_init;
    std::mutex m_initLock;
    std::atomic<bool> m_initDone;
};
