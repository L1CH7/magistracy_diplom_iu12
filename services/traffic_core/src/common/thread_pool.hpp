#pragma once

#include "concurrentqueue/concurrentqueue.h"
#include <thread>
#include <vector>
#include <functional>
#include <atomic>
#include <print>
#include <semaphore>
#include <mutex>

#ifdef __linux__
#include <pthread.h>
#include <sched.h>
#include <immintrin.h>
#endif

namespace traffic::core
{
inline thread_local int g_worker_id = -1;

class ThreadPool
{
public:
    // avoid_os_cores - если true, потоки не будут привязываться к 0-му и 1-му ядру
    explicit ThreadPool( unsigned num_threads = 0, bool use_affinity = false, bool avoid_os_cores = true )
    :   stop_( false ),
        active_tasks_( 0 )
    {
        if( num_threads == 0 )
        {
            num_threads = std::thread::hardware_concurrency();
            if( avoid_os_cores && num_threads > 2 )
            {
                num_threads -= 2;
            }
        }

        for( unsigned i = 0; i < num_threads; ++i )
        {
            workers_.emplace_back( [this, i, use_affinity, avoid_os_cores, num_threads]() {
                g_worker_id = static_cast<int>(i);
#ifdef __linux__
                if( use_affinity )
                {
                    unsigned hw_threads = std::thread::hardware_concurrency();
                    unsigned phys_cores = hw_threads > 1 ? hw_threads / 2 : 1; 
                    unsigned core_id = 0;

                    if (avoid_os_cores && phys_cores > 2 && num_threads <= phys_cores - 1) {
                        core_id = (i % (phys_cores - 1)) + 1;
                    } 
                    else if (num_threads <= phys_cores) {
                        core_id = i % phys_cores;
                    } 
                    else {
                        core_id = i % hw_threads;
                    }
                    
                    SetAffinity( core_id );
                }
#endif
                WorkerLoop();
            } );
        }
    }

    /**
     * @brief Constructor for explicit CPU core mapping.
     * @param core_ids List of CPU core IDs to bind threads to.
     */
    explicit ThreadPool( const std::vector< int > & core_ids )
    :   stop_( false ),
        active_tasks_( 0 )
    {
        for( size_t i = 0; i < core_ids.size(); ++i )
        {
            int target_core = core_ids[ i ];
            workers_.emplace_back( [this, i, target_core]() {
                g_worker_id = static_cast< int >( i );
#ifdef __linux__
                SetAffinity( target_core );
#endif
                WorkerLoop();
            } );
        }
    }

    ~ThreadPool()
    {
        Stop();
    }

    template< class F >
    bool Enqueue( F && f )
    {
        return Enqueue(std::forward<F>(f), [] {});
    }

    template< class F, class C >
    bool Enqueue( F && f, C && on_cancel )
    {
        WorkItem item;
        try {
            item.run = std::forward<F>(f);
            item.cancel = std::forward<C>(on_cancel);
        } catch (...) {
            return false;
        }
        std::lock_guard<std::mutex> lock(admission_mutex_);
        if (stop_.load(std::memory_order_acquire)) return false;
        active_tasks_.fetch_add( 1, std::memory_order_relaxed );
        try {
            const bool enqueued = tasks_.enqueue(WorkItem{
                [this, task = std::move(item.run)]() mutable {
                    try { task(); } catch (...) {}
                    FinishTask();
                },
                [this, cancel = std::move(item.cancel)]() mutable {
                    try { cancel(); } catch (...) {}
                    FinishTask();
                }});
            if (!enqueued) {
                FinishTask();
                return false;
            }
        } catch (...) {
            FinishTask();
            return false;
        }
        task_sem_.release();
        return true;
    }

    [[nodiscard]] int PendingTasks() const noexcept
    {
        return active_tasks_.load(std::memory_order_acquire);
    }

    void WaitUntilClosed() const noexcept
    {
        while (!stop_.load(std::memory_order_acquire)) {
            stop_.wait(false, std::memory_order_acquire);
        }
    }

    void WaitForAll()
    {
        int current;
        while( ( current = active_tasks_.load( std::memory_order_acquire ) ) > 0 )
        {
            active_tasks_.wait( current, std::memory_order_acquire );
        }
    }

    void Stop()
    {
        {
            std::lock_guard<std::mutex> lock(admission_mutex_);
            stop_.store(true, std::memory_order_release);
            stop_.notify_all();
        }
        paused_.store(false, std::memory_order_release);
        task_sem_.release(static_cast<std::ptrdiff_t>(workers_.size()));
        for (auto& worker : workers_) {
            if (worker.joinable()) worker.join();
        }
        ClearTasks();
    }

    void ClearTasks()
    {
        WorkItem item;
        while (tasks_.try_dequeue(item)) {
            try { item.cancel(); } catch (...) {}
        }
    }

    void SetPaused(bool paused)
    {
        paused_.store(paused, std::memory_order_release);
        if(!paused) {
            // Wake up any workers that might be sleeping 
            task_sem_.release(static_cast<std::ptrdiff_t>(workers_.size()));
        }
    }

    static int GetWorkerId() { return g_worker_id; }

private:
    struct WorkItem {
        std::function<void()> run;
        std::function<void()> cancel;
    };

    void FinishTask() noexcept
    {
        auto prev = active_tasks_.fetch_sub(1, std::memory_order_release);
        if (prev == 1) active_tasks_.notify_all();
    }

    void SetAffinity( int core_id )
    {
#ifdef __linux__
        cpu_set_t cpuset;
        CPU_ZERO( &cpuset );
        CPU_SET( core_id, &cpuset );
        pthread_setaffinity_np( pthread_self(), sizeof( cpu_set_t ), &cpuset );
#else
        (void)core_id;
#endif
    }

    void WorkerLoop()
    {
        while( true )
        {
            if (paused_.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                continue;
            }

            WorkItem task;
            if( tasks_.try_dequeue( task ) )
            {
                try { task.run(); } catch (...) {}
            }
            else if( stop_.load( std::memory_order_acquire ) )
            {
                break;
            }
            else
            {
                task_sem_.acquire();
            }
        }
    }

private:
    std::vector< std::thread > workers_;
    moodycamel::ConcurrentQueue< WorkItem > tasks_;
    std::atomic< bool > stop_{ false };
    std::atomic< bool > paused_{ false };
    std::atomic< int > active_tasks_{ 0 };
    std::mutex admission_mutex_;
    std::counting_semaphore< 1000000 > task_sem_{ 0 };
};

} // namespace traffic::core
