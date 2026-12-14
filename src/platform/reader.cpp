#include "syntwine/detail/platform/reader.hpp"

#include "syntwine/detail/platform/parallel.hpp"
#include "syntwine/detail/platform/utf8.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

namespace syntwine {
namespace {
constexpr std::size_t hint_limit = 64u << 20;

#if defined(__linux__)
struct Stripe {
    std::size_t start, end;
    std::optional<std::size_t> characters;
};

Stripe
scan(std::string_view input, std::size_t first, std::size_t last) {
    // A worker can only inspect bytes in its own completed read. Defer the
    // last scalar and up to three leading continuation bytes to the join.
    const auto continuation = [&](std::size_t pos) {
        return (static_cast<unsigned char>(input[pos]) & 0xc0) == 0x80;
    };
    auto start = first;
    while (start < first + 3 && continuation(start))
        ++start;
    auto end = last - 1;
    while (end > last - 4 && continuation(end))
        --end;
    return {start, end, utf8_characters(input.substr(start, end - start))};
}

std::optional<std::size_t>
join(std::string_view input, std::span<const Stripe> stripes) {
    std::size_t total = 0, pos = 0;
    for (const auto& stripe : stripes) {
        const auto seam = utf8_characters(input.substr(pos, stripe.start - pos));
        if (!seam || !stripe.characters)
            return {};
        total += *seam + *stripe.characters;
        pos = stripe.end;
    }
    const auto end = utf8_characters(input.substr(pos));
    if (!end)
        return {};
    return total + *end;
}

bool
read_stripes(int fd, std::span<char> data, std::optional<std::size_t>& characters) {
    const auto cpus = detail::parallelism();
    if (cpus < 2)
        return false;
    struct stat before{}, after{};
    const auto length = static_cast<off_t>(data.size());
    if (::fstat(fd, &before)
        || !S_ISREG(before.st_mode)
        || before.st_blocks == 0
        || before.st_size != length
        || ::lseek(fd, 0, SEEK_CUR) != 0)
        return false;

    constexpr unsigned max_tasks = 32;
    // Let a cold pool grow with the amount of work. Once workers are
    // resident, finer stripes balance page faults and UTF-8 validation.
    const auto grain = detail::pool_ready() ? 32u << 10 : 224u << 10;
    const auto tasks = std::min({max_tasks, cpus * 2, static_cast<unsigned>(data.size() / grain)});
    std::array<Stripe, max_tasks> stripes{};
    const std::string_view input(data.data(), data.size());
    detail::parallel_for(tasks, [&](unsigned i) {
        const auto start = data.size() * i / tasks;
        const auto end = data.size() * (i + 1) / tasks;
        const auto n = ::pread(fd, data.data() + start, end - start, static_cast<off_t>(start));
        if (n == static_cast<ssize_t>(end - start))
            stripes[i] = scan(input, start, end);
    });

    // pread leaves the offset untouched. On a short read, an unsupported
    // descriptor or a concurrent change, retry in order on this same handle.
    const auto parts = std::span(stripes).first(tasks);
    if (std::ranges::any_of(parts, [](const Stripe& s) { return !s.end; })
        || ::fstat(fd, &after)
        || after.st_size != length
        || before.st_ctim.tv_sec != after.st_ctim.tv_sec
        || before.st_ctim.tv_nsec != after.st_ctim.tv_nsec
        || before.st_mtim.tv_sec != after.st_mtim.tv_sec
        || before.st_mtim.tv_nsec != after.st_mtim.tv_nsec
        || ::lseek(fd, length, SEEK_SET) != length)
        return false;
    characters = join(input, parts);
    return true;
}
#endif
} // namespace

InputFile::InputFile(const std::filesystem::path& path) {
    do {
#ifdef _WIN32
        handle_ = _wopen(path.c_str(), _O_RDONLY | _O_BINARY | _O_NOINHERIT);
#else
        handle_ = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
#endif
    } while (handle_ == -1 && errno == EINTR);
    if (handle_ == -1)
        throw SourceReadError("open", errno);
}

InputFile::~InputFile() {
#ifdef _WIN32
    _close(handle_);
#else
    ::close(handle_);
#endif
}

std::size_t
InputFile::size_hint() const noexcept {
    // A concurrent replacement can change what the path names. Ask the
    // opened file, and treat its length as a reservation rather than EOF.
#ifdef _WIN32
    struct _stat64 info{};
    if (_fstat64(handle_, &info) || (info.st_mode & _S_IFMT) != _S_IFREG)
        return 0;
#else
    struct stat info{};
    if (::fstat(handle_, &info) || !S_ISREG(info.st_mode))
        return 0;
#endif
    if (info.st_size <= 0)
        return 0;
    // Bound the first allocation for sparse files and synthetic filesystems.
    return static_cast<std::size_t>(std::min<std::uintmax_t>(info.st_size, hint_limit));
}

std::size_t
InputFile::read(std::span<char> destination, std::optional<std::size_t>& characters) const {
    characters.reset();
#if defined(__linux__)
    if (destination.size() > (512u << 10)
        && destination.size() <= hint_limit + 1
        && read_stripes(handle_, destination.first(destination.size() - 1), characters)) {
        const auto extra = read(destination.last(1));
        if (extra)
            characters.reset();
        return destination.size() - 1 + extra;
    }
#endif
    return read(destination);
}

std::size_t
InputFile::read(std::span<char> destination) const {
    std::size_t used = 0;
    while (used < destination.size()) {
        const auto size = std::min<std::size_t>(destination.size() - used, 1u << 30);
#ifdef _WIN32
        const auto n = _read(handle_, destination.data() + used, static_cast<unsigned>(size));
#else
        const auto n = ::read(handle_, destination.data() + used, size);
#endif
        if (n == 0)
            break;
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0)
            throw SourceReadError("read", errno);
        used += static_cast<std::size_t>(n);
    }
    return used;
}

} // namespace syntwine
