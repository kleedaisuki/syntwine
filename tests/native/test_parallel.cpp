#include "syntwine/detail/platform/parallel.hpp"

#include <array>
#include <atomic>
#include <future>
#include <iostream>
#include <stdexcept>

#if defined(__linux__)
#include <sys/wait.h>
#endif

namespace {
using namespace syntwine::detail;

void
check(bool condition, const char* message) {
    if (!condition)
        throw std::runtime_error(message);
}

void
count_jobs() {
    for (unsigned n = 0; n < 128; ++n) {
        std::array<std::atomic<unsigned>, 128> seen{};
        parallel_for(n, [&](unsigned i) {
            check(i < n, "task index out of bounds");
            if (i == 0) {
                parallel_for(3, [&](unsigned) { ++seen[i]; });
            } else {
                ++seen[i];
            }
        });
        for (unsigned i = 0; i < n; ++i)
            check(seen[i] == (i ? 1u : 3u), "missing or duplicated task");
    }
}

void
test_submission() {
    struct Failure {};

    try {
        parallel_for(32, [](unsigned i) {
            if (i == 5)
                throw Failure{};
        });
        throw std::runtime_error("task exception was lost");
    } catch (const Failure&) {}

    auto peer = std::async(std::launch::async, count_jobs);
    count_jobs();
    peer.get();
}

#if defined(__linux__)
void
test_affinity() {
    cpu_set_t saved;
    if (sched_getaffinity(0, sizeof(saved), &saved))
        return;
    cpu_set_t selected;
    CPU_ZERO(&selected);
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (!CPU_ISSET(cpu, &saved))
            continue;
        CPU_SET(cpu, &selected);
        if (sched_setaffinity(0, sizeof(selected), &selected))
            break;
        const auto n = static_cast<unsigned>(CPU_COUNT(&selected));
        check(parallelism() == n, "wrong CPU budget");
        parallel_for(32, [&](unsigned) {
            cpu_set_t actual;
            check(!sched_getaffinity(0, sizeof(actual), &actual), "failed to get affinity");
            check(CPU_EQUAL(&selected, &actual), "helper escaped caller affinity");
        });
        if (n == 2)
            break;
    }
    check(!sched_setaffinity(0, sizeof(saved), &saved), "failed to restore affinity");
}

void
test_fork() {
    // The parent has already run parallel jobs. Only the caller survives fork.
    const auto pid = fork();
    check(pid >= 0, "fork failed");
    if (!pid) {
        unsigned sum = 0;
        parallel_for(8, [&](unsigned i) { sum += i; });
        _exit(sum == 28 ? 0 : 1);
    }
    int status = 0;
    check(waitpid(pid, &status, 0) == pid, "failed to wait for child");
    check(WIFEXITED(status) && !WEXITSTATUS(status), "child dispatch failed");
    count_jobs();
}
#endif
} // namespace

int
main() {
    try {
        test_submission();
#if defined(__linux__)
        test_affinity();
        test_fork();
#endif
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
