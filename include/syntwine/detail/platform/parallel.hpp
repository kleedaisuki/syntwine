#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <exception>
#include <functional>
#include <memory>
#include <new>
#include <system_error>
#include <thread>

#if defined(__linux__)
#include <sched.h>
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <dispatch/dispatch.h>
#endif
#ifndef _WIN32
#include <unistd.h>
#endif

namespace syntwine::detail {
namespace dispatch {

constexpr unsigned max_lanes = 16;

struct CPUs {
    unsigned size = 1;
#if defined(__linux__)
    cpu_set_t mask{};

    CPUs() noexcept {
        if (sched_getaffinity(0, sizeof(mask), &mask) == 0)
            size = std::min(max_lanes, static_cast<unsigned>(CPU_COUNT(&mask)));
    }

    // A caller can narrow its affinity after a previous parallel operation.
    bool
    bind(const CPUs& requested) noexcept {
        if (CPU_EQUAL(&mask, &requested.mask))
            return true;
        if (sched_setaffinity(0, sizeof(mask), &requested.mask))
            return false;
        *this = requested;
        return true;
    }
#elif defined(_WIN32)
    GROUP_AFFINITY group{};

    CPUs() noexcept {
        if (GetThreadGroupAffinity(GetCurrentThread(), &group))
            size = std::min(max_lanes, static_cast<unsigned>(std::popcount(group.Mask)));
    }
#else
    CPUs() noexcept
        : size(std::min(std::thread::hardware_concurrency(), max_lanes)) {}

    bool
    bind(const CPUs&) noexcept {
        return true;
    }
#endif
};

struct Work {
    const CPUs& cpus;
    unsigned size;
    std::function<void(unsigned)> task;
    std::array<std::exception_ptr, max_lanes> errors{};
    std::atomic<std::size_t> next{};

    void
    consume(unsigned lane, const std::atomic<unsigned>& clients) noexcept {
        try {
            // Lane zero is the calling thread. Yield helpers as other clients arrive.
            while (!lane || lane + clients.load(std::memory_order_relaxed) <= cpus.size) {
                const auto n = next.fetch_add(1, std::memory_order_relaxed);
                if (n >= size)
                    return;
                task(static_cast<unsigned>(n));
            }
        } catch (...) {
            next.store(size, std::memory_order_relaxed);
            errors[lane] = std::current_exception();
        }
    }
};

class Team {
    std::atomic_flag active_;
    std::atomic<unsigned> clients_{0};

#if defined(_WIN32)
    // Let Windows own worker lifetimes: joining native threads during DLL
    // detach would require waiting while holding the loader lock.
    struct Request {
        Work& work;
        const std::atomic<unsigned>& clients;
        std::atomic<unsigned> next{1};
    };

    static void CALLBACK
    run(PTP_CALLBACK_INSTANCE, void* context, PTP_WORK) noexcept {
        auto& request = *static_cast<Request*>(context);
        const auto lane = request.next.fetch_add(1, std::memory_order_relaxed);
        GROUP_AFFINITY saved;
        if (SetThreadGroupAffinity(GetCurrentThread(), &request.work.cpus.group, &saved)) {
            request.work.consume(lane, request.clients);
            SetThreadGroupAffinity(GetCurrentThread(), &saved, nullptr);
        }
    }

    void
    help(Work& work, unsigned offers) noexcept {
        Request request{work, clients_};
        const auto item = CreateThreadpoolWork(run, &request, nullptr);
        if (item)
            for (unsigned i = 0; i < offers; ++i)
                SubmitThreadpoolWork(item);
        work.consume(0, clients_);
        if (item) {
            WaitForThreadpoolWorkCallbacks(item, TRUE);
            CloseThreadpoolWork(item);
        }
    }
#elif defined(__APPLE__)
    void
    help(Work& work, unsigned offers) noexcept {
        struct Request {
            Work& work;
            const std::atomic<unsigned>& clients;
        } request{work, clients_};

        dispatch_apply_f(offers + 1, DISPATCH_APPLY_AUTO, &request, [](void* p, std::size_t i) {
            auto& job = *static_cast<Request*>(p);
            job.work.consume(static_cast<unsigned>(i), job.clients);
        });
    }
#else
    using Clock = std::chrono::steady_clock;
    static constexpr unsigned stop = max_lanes;
    std::array<std::thread, max_lanes - 1> workers_;
    std::atomic<unsigned> started_{0};
    alignas(64) std::atomic<unsigned> tickets_{0};
    alignas(64) std::atomic<unsigned> pending_{0};
    Work* current_ = nullptr;

    void
    park(Clock::time_point& last) noexcept {
        // A kernel wakeup can cost as much as the next short job. Poll only
        // between closely spaced jobs; isolated work goes straight to sleep.
        const auto now = Clock::now();
        if (now - last < std::chrono::milliseconds(1)
            && clients_.load(std::memory_order_relaxed) < 2) {
            const auto deadline = now + std::chrono::microseconds(80);
            while (!tickets_.load(std::memory_order_relaxed) && Clock::now() < deadline) {}
        }
        last = now;
        tickets_.wait(0, std::memory_order_relaxed);
    }

    void
    run(CPUs cpus) noexcept {
        Clock::time_point idle{};
        for (;;) {
            auto lane = tickets_.load(std::memory_order_relaxed);
            if (lane == stop)
                return;
            if (!lane) {
                park(idle);
                continue;
            }
            if (!tickets_.compare_exchange_weak(lane, lane - 1, std::memory_order_acquire))
                continue;
            if (cpus.bind(current_->cpus))
                current_->consume(lane, clients_);
            if (pending_.fetch_sub(1, std::memory_order_acq_rel) == 1)
                pending_.notify_one();
        }
    }

    void
    grow(const Work& work, unsigned size) noexcept {
        // Let the first workers drain short jobs during startup. The caller
        // also finishes any remaining tasks if the OS denies a new thread.
        auto started = started_.load(std::memory_order_relaxed);
        try {
            while (started < size && work.next.load(std::memory_order_relaxed) < work.size) {
                workers_[started] = std::thread([this, cpus = work.cpus] { run(cpus); });
                started_.store(++started, std::memory_order_relaxed);
            }
        } catch (const std::system_error&) {
        } catch (const std::bad_alloc&) {}
    }

    void
    help(Work& work, unsigned offers) noexcept {
        current_ = &work;
        pending_.store(offers, std::memory_order_relaxed);
        tickets_.store(offers, std::memory_order_release);
        if (ready())
            tickets_.notify_all();
        grow(work, offers);
        work.consume(0, clients_);
        // Each acquired ticket pins this stack-owned job until its release.
        // Withdraw unclaimed ones rather than waiting on a descheduled worker.
        const auto unused = tickets_.exchange(0, std::memory_order_acq_rel);
        auto live = pending_.fetch_sub(unused, std::memory_order_acq_rel) - unused;
        if (live && clients_.load(std::memory_order_relaxed) == 1) {
            const auto deadline = Clock::now() + std::chrono::microseconds(15);
            while (live && Clock::now() < deadline)
                live = pending_.load(std::memory_order_acquire);
        }
        while (live) {
            pending_.wait(live, std::memory_order_relaxed);
            live = pending_.load(std::memory_order_acquire);
        }
        current_ = nullptr;
    }

public:
    bool
    ready() const noexcept {
        return started_.load(std::memory_order_relaxed) != 0;
    }

    ~Team() {
        tickets_.store(stop, std::memory_order_release);
        tickets_.notify_all();
        for (unsigned i = 0; i < started_; ++i)
            workers_[i].join();
    }
#endif

public:
    void
    execute(Work& work) noexcept {
        const auto others = clients_.fetch_add(1, std::memory_order_relaxed);
        if (others + 1 >= work.cpus.size || active_.test_and_set(std::memory_order_acquire)) {
            work.consume(0, clients_);
        } else {
            help(work, std::min(work.cpus.size - others, work.size) - 1);
            active_.clear(std::memory_order_release);
        }
        clients_.fetch_sub(1, std::memory_order_relaxed);
    }
};

struct Process {
#ifndef _WIN32
    const pid_t owner = getpid();

    bool
    local() const noexcept {
        return owner == getpid();
    }
#else
    bool
    local() const noexcept {
        return true;
    }
#endif
    std::unique_ptr<Team> team{new (std::nothrow) Team};

    ~Process() {
        // fork() replicates memory but only the calling thread. The child
        // neither waits for nor tries to join the parent's workers.
        if (!local())
            (void)team.release();
    }
};

inline Team*
pool() noexcept {
    static Process process;
    return process.local() ? process.team.get() : nullptr;
}

} // namespace dispatch

inline unsigned
parallelism() noexcept {
    return dispatch::CPUs{}.size;
}

inline bool
pool_ready() noexcept {
#if defined(_WIN32) || defined(__APPLE__)
    return true;
#else
    auto* team = dispatch::pool();
    return team && team->ready();
#endif
}

template <class F>
void
parallel_for(unsigned tasks, F&& fn) {
    const dispatch::CPUs cpus;
    auto* team = tasks > 1 && cpus.size > 1 ? dispatch::pool() : nullptr;
    if (!team) {
        for (unsigned i = 0; i < tasks; ++i)
            fn(i);
        return;
    }
    dispatch::Work work{cpus, tasks, std::ref(fn)};
    team->execute(work);
    for (const auto& error : work.errors)
        if (error)
            std::rethrow_exception(error);
}

} // namespace syntwine::detail
