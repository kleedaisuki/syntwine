#pragma once

#include <cstdint>
#include <span>

#if defined(__linux__)
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace syntwine::detail {

// This buffer is private and about to be written in full. Only touch pages
// wholly inside it. Residency is a scheduling hint, not a precondition.
inline bool
cold_pages(std::span<char> output) noexcept {
#if defined(__linux__) && defined(MADV_POPULATE_WRITE)
    if (output.size() < (512u << 10))
        return false;
    const auto mask = static_cast<std::uintptr_t>(::getpagesize() - 1);
    auto address = reinterpret_cast<std::uintptr_t>(output.data());
    const auto begin = (address + mask) & ~mask;
    const auto end = (address + output.size()) & ~mask;
    const auto sample = (address + output.size() / 2) & ~mask;
    unsigned char resident;
    if (end <= begin
        || ::mincore(reinterpret_cast<void*>(sample), mask + 1, &resident)
        || (resident & 1))
        return false;
    // Batch the write faults for medium allocations. At huge-page sizes
    // the kernel's ordinary first-touch path is already cheaper.
    if (output.size() < (2u << 20))
        (void)::madvise(reinterpret_cast<void*>(begin), end - begin, MADV_POPULATE_WRITE);
    return true;
#else
    (void)output;
    return false;
#endif
}

} // namespace syntwine::detail
