#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include <array>
#include <atomic>
#include <barrier>
#include <cstdio>
#include <latch>
#include <stdexcept>
#include <thread>

#include "common/thread_pool.hpp"

using traffic::core::ThreadPool;

TEST_CASE("ThreadPool closes admission before accepting another task") {
    ThreadPool pool(1);
    std::latch started(1);
    std::latch release(1);
    std::atomic<int> ran{0};
    std::atomic<int> cancelled{0};

    REQUIRE(pool.Enqueue([&] {
        started.count_down();
        release.wait();
        ++ran;
    }, [&] { ++cancelled; }));
    started.wait();
    CHECK(pool.PendingTasks() == 1);

    std::thread stopper([&] { pool.Stop(); });
    pool.WaitUntilClosed();
    CHECK_FALSE(pool.Enqueue([&] { ran += 100; }, [&] { cancelled += 100; }));
    CHECK(pool.PendingTasks() == 1);
    release.count_down();
    stopper.join();

    CHECK(ran.load() == 1);
    CHECK(cancelled.load() == 0);
    CHECK(pool.PendingTasks() == 0);
    pool.Stop();
    CHECK(pool.PendingTasks() == 0);
}

TEST_CASE("ThreadPool resolves a queued task exactly once when stopping a paused pool") {
    ThreadPool pool(1);
    std::latch started(1);
    std::latch release(1);
    std::atomic<int> ran{0};
    std::atomic<int> cancelled{0};

    REQUIRE(pool.Enqueue([&] {
        started.count_down();
        release.wait();
    }));
    started.wait();
    // Единственный рабочий поток удерживается на первой задаче: вторая точно в очереди.
    pool.SetPaused(true);
    CHECK(pool.Enqueue([&] { ++ran; }, [&] { ++cancelled; }));
    CHECK(pool.PendingTasks() == 2);

    std::thread stopper([&] { pool.Stop(); });
    pool.WaitUntilClosed();
    CHECK_FALSE(pool.Enqueue([&] { ran += 100; }, [&] { cancelled += 100; }));
    // Отмена второй задачи уже могла завершиться, но первая ещё работает.
    CHECK(pool.PendingTasks() >= 1);
    release.count_down();
    stopper.join();

    CHECK(ran.load() == 0);
    CHECK(cancelled.load() == 1);
    CHECK(pool.PendingTasks() == 0);
    pool.Stop();
    CHECK(ran.load() == 0);
    CHECK(cancelled.load() == 1);
    CHECK(pool.PendingTasks() == 0);
}

TEST_CASE("ThreadPool resolves exactly the tasks accepted during Stop") {
    for (int iteration = 0; iteration < 16; ++iteration) {
        CAPTURE(iteration);
        ThreadPool pool(1);
        std::barrier gate(3);
        std::atomic<int> ran{0};
        std::atomic<int> cancelled{0};
        bool accepted = false;

        std::thread submitter([&] {
            gate.arrive_and_wait();
            accepted = pool.Enqueue([&] { ++ran; }, [&] { ++cancelled; });
        });
        std::thread stopper([&] {
            gate.arrive_and_wait();
            pool.Stop();
        });
        gate.arrive_and_wait();
        submitter.join();
        stopper.join();

        CHECK(ran.load() + cancelled.load() == static_cast<int>(accepted));
        CHECK(pool.PendingTasks() == 0);
    }
}

TEST_CASE("ThreadPool destructor resolves work while paused") {
    std::atomic<int> ran{0};
    std::atomic<int> cancelled{0};
    {
        ThreadPool pool(1);
        pool.SetPaused(true);
        // Здесь нужен только итог разрушения; до Stop задача уже могла выполниться.
        REQUIRE(pool.Enqueue([&] { ++ran; }, [&] { ++cancelled; }));
    }
    CHECK(ran.load() + cancelled.load() == 1);
}

TEST_CASE("ThreadPool ClearTasks cancels only queued work") {
    ThreadPool pool(1);
    std::latch started(1);
    std::latch release(1);
    std::atomic<int> running{0};
    std::atomic<int> queued{0};
    std::atomic<int> cancelled{0};

    REQUIRE(pool.Enqueue([&] {
        started.count_down();
        release.wait();
        ++running;
    }));
    started.wait();
    CHECK(pool.Enqueue([&] { ++queued; }, [&] { ++cancelled; }));
    CHECK(pool.PendingTasks() == 2);

    pool.ClearTasks();
    CHECK(cancelled.load() == 1);
    CHECK(queued.load() == 0);
    CHECK(running.load() == 0);
    CHECK(pool.PendingTasks() == 1);

    release.count_down();
    pool.WaitForAll();
    CHECK(running.load() == 1);
    CHECK(queued.load() == 0);
    CHECK(cancelled.load() == 1);
    CHECK(pool.PendingTasks() == 0);
}

TEST_CASE("ThreadPool releases the counter after an exception in a task") {
    std::atomic<int> successor{0};
    ThreadPool pool(1);
    REQUIRE(pool.Enqueue([] { throw std::runtime_error("проверка"); }));
    CHECK(pool.Enqueue([&] { ++successor; }));
    pool.WaitForAll();
    CHECK(successor.load() == 1);
    CHECK(pool.PendingTasks() == 0);
}

TEST_CASE("ThreadPool rejects a task whose callable cannot be copied") {
    std::atomic<int> ran{0};
    std::atomic<int> cancelled{0};
    ThreadPool pool(1);
    // Пустой указатель и исключение копирования — разные случаи; проверяем второе.
    struct ThrowingCallable {
        explicit ThrowingCallable(std::atomic<int>& calls) : calls(&calls) {}
        ThrowingCallable(const ThrowingCallable&) { throw std::runtime_error("проверка копирования"); }
        void operator()() { ++*calls; }
        std::atomic<int>* calls = nullptr;
    };
    ThrowingCallable task(ran);
    CHECK_FALSE(pool.Enqueue(task, [&] { ++cancelled; }));
    CHECK(pool.PendingTasks() == 0);
    CHECK(ran.load() == 0);
    CHECK(cancelled.load() == 0);
    REQUIRE(pool.Enqueue([&] { ++ran; }));
    pool.WaitForAll();
    CHECK(ran.load() == 1);
}

TEST_CASE("ThreadPool Stop ignores late Pause and waits for concurrent Stop callers") {
    std::latch running(1);
    std::latch release(1);
    std::latch cancelling(1);
    std::atomic<int> ran{0};
    std::atomic<int> cancelled{0};
    std::atomic<int> returns{0};
    ThreadPool pool(1);
    REQUIRE(pool.Enqueue([&] {
        running.count_down();
        release.wait();
        ++ran;
    }));
    running.wait();
    CHECK(pool.Enqueue([&] { ran += 100; }, [&] {
        ++cancelled;
        cancelling.count_down();
        throw std::runtime_error("проверка отмены");
    }));
    std::thread first([&] { pool.Stop(); ++returns; });
    pool.WaitUntilClosed();
    pool.SetPaused(true);
    cancelling.wait();
    std::barrier second_started(2);
    std::thread second([&] {
        second_started.arrive_and_wait();
        pool.Stop();
        CHECK(ran.load() == 1);
        CHECK(pool.PendingTasks() == 0);
        ++returns;
    });
    second_started.arrive_and_wait();
    CHECK_FALSE(pool.Enqueue([&] { ran += 100; }, [&] { cancelled += 100; }));
    CHECK(returns.load() == 0);
    release.count_down();
    first.join();
    second.join();
    CHECK(ran.load() == 1);
    CHECK(cancelled.load() == 1);
    CHECK(returns.load() == 2);
    CHECK(pool.PendingTasks() == 0);
}

TEST_CASE("ThreadPool handles more than one million tasks without accumulating wake signals") {
    constexpr size_t producers = 4;
    constexpr size_t batches = 256;
    constexpr size_t per_producer = 1024;
    std::atomic<size_t> completed{0};
    ThreadPool pool(4);
    for (size_t batch = 0; batch < batches; ++batch) {
        std::atomic<size_t> accepted{0};
        std::array<std::thread, producers> submitters;
        for (auto& submitter : submitters) {
            submitter = std::thread([&] {
                for (size_t i = 0; i < per_producer; ++i) {
                    if (pool.Enqueue([&] { completed.fetch_add(1, std::memory_order_relaxed); })) {
                        accepted.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            });
        }
        for (auto& submitter : submitters) submitter.join();
        pool.WaitForAll();
        REQUIRE(accepted.load() == producers * per_producer);
        REQUIRE(completed.load() == (batch + 1) * producers * per_producer);
        REQUIRE(pool.PendingTasks() == 0);
        if ((batch + 1) % 32 == 0) {
            std::printf("[ThreadPool %zu/%zu] выполнено %zu задач\n", batch + 1, batches, completed.load());
            std::fflush(stdout);
        }
    }
    pool.Stop();
    CHECK(pool.PendingTasks() == 0);
}
