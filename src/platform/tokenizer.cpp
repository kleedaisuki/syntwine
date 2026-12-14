#include "syntwine/detail/platform/tokenizer.hpp"
#include "syntwine/detail/platform/parallel.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

#if defined(__SSE2__) || defined(_M_X64)
#include <immintrin.h>
#elif defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace syntwine {
namespace {

using Rank = std::uint32_t;
constexpr Rank unranked = std::numeric_limits<Rank>::max();

std::filesystem::path tokenizer_directory;
std::mutex tokenizer_directory_lock;

std::filesystem::path::string_type
vocabulary_path(std::string_view name) {
    const std::lock_guard lock(tokenizer_directory_lock);
    const auto& base = tokenizer_directory.native();
    constexpr std::string_view suffix = ".bin";
    std::filesystem::path::string_type file;
    file.reserve(base.size() + name.size() + suffix.size());
    file.append(base);
    file.append(name.begin(), name.end());
    file.append(suffix.begin(), suffix.end());
    return file;
}

// Installed indexes are immutable. Let the OS share their pages between
// processes and fault in only those consulted by the requested encoding.
struct IndexFile {
    const char* data;
    std::size_t size;

    IndexFile(const IndexFile&) = delete;
    IndexFile& operator=(const IndexFile&) = delete;

    explicit IndexFile(std::string_view name) {
        const auto path = vocabulary_path(name);
#ifdef _WIN32
        const auto file = CreateFileW(
            path.c_str(),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr
        );
        if (file == INVALID_HANDLE_VALUE)
            throw std::runtime_error(
                "cannot open installed tokenizer vocabulary: " + std::string(name)
            );
        LARGE_INTEGER length;
        if (!GetFileSizeEx(file, &length)
            || length.QuadPart <= 0
            || length.QuadPart > std::numeric_limits<std::uint32_t>::max()) {
            CloseHandle(file);
            throw std::runtime_error(
                "invalid installed tokenizer vocabulary size: " + std::string(name)
            );
        }
        size = static_cast<std::size_t>(length.QuadPart);
        const auto mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
        CloseHandle(file);
        if (mapping) {
            data = static_cast<const char*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, size));
            CloseHandle(mapping);
            if (data)
                return;
        }
#else
        int file;
        do {
            file = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        } while (file < 0 && errno == EINTR);
        if (file < 0)
            throw std::runtime_error(
                "cannot open installed tokenizer vocabulary: " + std::string(name)
            );
        struct stat status;
        if (::fstat(file, &status)
            || status.st_size <= 0
            || status.st_size > std::numeric_limits<std::uint32_t>::max()) {
            ::close(file);
            throw std::runtime_error(
                "invalid installed tokenizer vocabulary size: " + std::string(name)
            );
        }
        size = static_cast<std::size_t>(status.st_size);
        data = static_cast<const char*>(::mmap(nullptr, size, PROT_READ, MAP_PRIVATE, file, 0));
        ::close(file);
        if (data != MAP_FAILED)
            return;
#endif
        throw std::runtime_error("cannot map installed tokenizer vocabulary: " + std::string(name));
    }

    ~IndexFile() {
#ifdef _WIN32
        UnmapViewOfFile(data);
#else
        ::munmap(const_cast<char*>(data), size);
#endif
    }
};

template <class UInt>
UInt
load_little(const char* data) noexcept {
    UInt word;
    std::memcpy(&word, data, sizeof(word));
    if constexpr (std::endian::native == std::endian::big)
        return std::byteswap(word);
    return word;
}

constexpr std::uint64_t multiplier = 0x9e3779b97f4a7c15ULL;

// A whole-piece lookup can mask off bytes from the next piece. Near the end
// of a stripe, or for a merge candidate, use only bytes inside the key.
std::uint64_t
short_key(std::string_view p) noexcept {
    const auto n = p.size();
    if (n >= 4) {
        const auto lo = load_little<std::uint32_t>(p.data());
        const auto hi = load_little<std::uint32_t>(p.data() + n - 4);
        return lo | (static_cast<std::uint64_t>(hi) << (8 * (n - 4)));
    }
    if (n < 2)
        return static_cast<unsigned char>(p.front());
    const auto lo = load_little<std::uint16_t>(p.data());
    return n == 2 ? lo : lo | (std::uint64_t(static_cast<unsigned char>(p[2])) << 16);
}

std::uint64_t
long_hash(std::string_view token) noexcept {
    const auto left = load_little<std::uint64_t>(token.data());
    const auto right = load_little<std::uint64_t>(token.data() + token.size() - 8);
    return (left ^ std::rotl(right, 17) ^ token.size()) * multiplier;
}

class Vocabulary {
public:
    explicit Vocabulary(std::string_view name)
        : mapped_(name) {
        constexpr std::size_t header_size = 40;
        constexpr std::size_t direct_size = 65536 * (4 + 4 + 2);
        const auto* header = mapped_.data;
        if (mapped_.size < header_size || std::string_view(header, 8) != "SVOCAB02")
            throw std::runtime_error("unsupported tokenizer vocabulary header");
        const auto short_slots = load_little<std::uint32_t>(header + 8);
        const auto long_slots = load_little<std::uint32_t>(header + 12);
        max_length_ = load_little<std::uint32_t>(header + 16);
        payload_size_ = load_little<std::uint32_t>(header + 20);
        short_hops_ = load_little<std::uint32_t>(header + 24);
        long_hops_ = load_little<std::uint32_t>(header + 28);
        const auto scalar_slots = load_little<std::uint32_t>(header + 32);
        const auto buckets = load_little<std::uint32_t>(header + 36);
        const auto scalar_size = scalar_slots * 8ULL + buckets * 2ULL;
        const auto expected = header_size
                              + direct_size
                              + scalar_size
                              + short_slots / 2
                              + short_slots * 12ULL
                              + long_slots * 8ULL
                              + payload_size_;
        const auto capacity = [](std::uint32_t n) { return n >= 2 && std::has_single_bit(n); };
        if (!capacity(short_slots)
            || !capacity(long_slots)
            || !capacity(scalar_slots)
            || !capacity(buckets)
            || mapped_.size != expected
            || max_length_ == 0
            || max_length_ > 255
            || short_hops_ >= short_slots
            || long_hops_ >= long_slots)
            throw std::runtime_error("invalid tokenizer vocabulary dimensions");

        pairs_ = header + header_size;
        triples_ = pairs_ + 65536 * 4;
        successors_ = triples_ + 65536 * 4;
        salts_ = pairs_ + direct_size;
        scalars_ = salts_ + buckets * 2ULL;
        presence_ = scalars_ + scalar_slots * 8ULL;
        keys_ = presence_ + short_slots / 2;
        bucket_shift_ = 32 - std::countr_zero(buckets);
        scalar_shift_ = 32 - std::countr_zero(scalar_slots);
        presence_mask_ = short_slots * 4 - 1;
        ranks_ = keys_ + short_slots * 8ULL;
        descriptors_ = ranks_ + short_slots * 4ULL;
        payload_ = descriptors_ + long_slots * 8ULL;
        small_mask_ = short_slots - 1;
        large_mask_ = long_slots - 1;
        small_shift_ = 64 - std::countr_zero(short_slots);
        large_shift_ = 64 - std::countr_zero(long_slots);
    }

    Rank
    pair(const char* token) const noexcept {
        return load_little<std::uint32_t>(pairs_ + 4 * load_little<std::uint16_t>(token));
    }

    std::uint32_t
    triple(std::uint16_t code) const noexcept {
        return load_little<std::uint32_t>(triples_ + 4 * code);
    }

    std::uint16_t
    successors(std::uint16_t code) const noexcept {
        return load_little<std::uint16_t>(successors_ + 2 * code);
    }

    Rank
    hanpair(std::uint16_t left, std::uint16_t right) const noexcept {
        const auto key = (Rank(left) << 16) | right;
        const auto bucket = (key * 0x9e3779b9U) >> bucket_shift_;
        const auto salt = load_little<std::uint16_t>(salts_ + 2 * bucket);
        const auto i = ((key ^ (salt * 0x45d9f3bU)) * 0x9e3779b9U) >> scalar_shift_;
        const auto value = load_little<std::uint64_t>(scalars_ + 8 * i);
        return (value >> 32) == key ? Rank(value) : unranked;
    }

    // The rank array is cold on a whole-piece hit: the key alone proves
    // that the piece counts as one ordinary token.
    template <bool NeedRank>
    Rank
    find_short(std::uint64_t word, std::uint64_t hash) const noexcept {
        if constexpr (NeedRank) {
            const unsigned bit = (hash >> 20) & presence_mask_;
            if (!(static_cast<unsigned char>(presence_[bit >> 3]) & (1u << (bit & 7))))
                return unranked;
        }
        auto i = hash >> small_shift_;
        for (unsigned j = 0; j <= short_hops_; ++j) {
            const auto v = load_little<std::uint64_t>(keys_ + 8 * i);
            if (v == word)
                return NeedRank ? load_little<std::uint32_t>(ranks_ + 4 * i) : 0;
            if (!v)
                break;
            i = (i + 1) & small_mask_;
        }
        return unranked;
    }

    Rank
    find_long(std::string_view token, std::uint64_t hash) const noexcept {
        auto i = hash >> large_shift_;
        for (unsigned j = 0; j <= long_hops_; ++j) {
            const auto v = load_little<std::uint64_t>(descriptors_ + 8 * i);
            if (!v)
                break;
            if ((v >> 56) == token.size()) {
                const auto offset = std::uint32_t(v);
                if (offset + token.size() <= payload_size_
                    && std::string_view(payload_ + offset, token.size()) == token)
                    return Rank(v >> 32) & 0xffffffU;
            }
            i = (i + 1) & large_mask_;
        }
        return unranked;
    }

    Rank
    rank_of(std::string_view p) const noexcept {
        if (p.size() <= 8) {
            if (p.size() == 2)
                return pair(p.data());
            auto word = short_key(p);
            if (p.back() == 0)
                return find_long(p, word * multiplier);
            return find_short<true>(word, word * multiplier);
        }
        if (p.size() > max_length_)
            return unranked;
        return find_long(p, long_hash(p));
    }

private:
    IndexFile mapped_;
    const char *salts_, *scalars_, *presence_;
    unsigned scalar_shift_, bucket_shift_, presence_mask_;
    const char *pairs_, *triples_, *successors_, *keys_, *ranks_, *descriptors_, *payload_;
    std::size_t max_length_, payload_size_, small_mask_, large_mask_;
    unsigned small_shift_, large_shift_, short_hops_, long_hops_;
};

enum class Family { gpt2, cl100k, o200k };

#include "token_scan.hpp"

// Parallel cuts use the scanner's Unicode categories.
#include "token_parallel.hpp"

struct Position {
    std::size_t offset = 0, tokens = 0;
};

class Repetitions {
public:
    void
    skip(std::string_view input, Position& pos) noexcept {
        const auto start = pos.offset;
        if (start < next_ || input.size() - start < 8 || !cut(input[start - 1], input[start]))
            return;
        next_ = start + 64;

        // Sample actual piece boundaries. A hash proposes a period; only equality
        // of the full period AND its right-context byte admits a repetition.
        const auto index = (load_little<std::uint64_t>(input.data() + start) * multiplier) >> 56;
        const auto previous = std::exchange(seen_[index], pos);
        if (!previous.offset)
            return;

        const auto width = start - previous.offset;
        const auto tokens = pos.tokens - previous.tokens;
        const auto block = input.substr(previous.offset, width + 1);
        while (input.size() - pos.offset > width && input.substr(pos.offset, width + 1) == block) {
            pos.offset += width;
            pos.tokens += tokens;
        }
    }

private:
    static bool
    cut(unsigned char left, unsigned char right) noexcept {
        // At a known boundary these contexts close every earlier match. A digit
        // stops word/whitespace lookahead. LF may absorb more whitespace or
        // o200k's slash; the last UTF-8 White_Space is U+3000 (E3 80 80).
        return digit(right)
               || ((letter(left) || digit(left)) && space(right))
               || (left == '\n' && ((right > ' ' && right < 128 && right != '/') || right >= 0xe4));
    }

    std::array<Position, 256> seen_{};
    std::size_t next_ = 1;
};

struct Piece {
    std::string_view bytes;
    std::size_t tokens;
};

#include "token_merge.hpp"

class Encoding {
    using PieceCache = std::array<Piece, 512>;

public:
    Encoding(std::string_view name, Family family)
        : family_(family),
          vocabulary_(name) {}

    std::size_t
    count(std::string_view input) const {
        if (input.size() < 64)
            return count_short(input);
        return count_range(input);
    }

private:
    // Below one scanner window the per-range tables cost more than a
    // direct lookup, especially on the first invocation on a fresh stack.
    std::size_t
    count_short(std::string_view input) const {
        std::size_t total = 0;
        while (!input.empty()) {
            const auto width = next_piece(input, family_);
            const auto piece = input.substr(0, width);
            input.remove_prefix(width);
            if (width == 1 || vocabulary_.rank_of(piece) != unranked)
                ++total;
            else
                total += width == 2 ? 2 : count_merges(piece, vocabulary_);
        }
        return total;
    }

    std::size_t
    count_range(std::string_view input) const {
        Repetitions repetitions;

        PieceCache cache{};
        Position pos;
        while (pos.offset < input.size()) {
            repetitions.skip(input, pos);
            const auto remaining = input.substr(pos.offset);
            auto starts = piece_starts(remaining, family_);
            if (starts) {
                unsigned begin = 0;
                do {
                    const unsigned end = std::countr_zero(starts);
                    pos.tokens += count_piece(remaining.substr(begin), end - begin, cache);
                    begin = end;
                    starts &= starts - 1;
                } while (starts);
                pos.offset += begin;
                continue;
            }
            const auto width = next_piece(remaining, family_);
            pos.tokens += count_piece(remaining, width, cache);
            pos.offset += width;
        }
        return pos.tokens;
    }

    std::size_t
    count_piece(std::string_view remaining, std::size_t n, PieceCache& cache) const {
        auto piece = remaining.substr(0, n);
        std::uint64_t hash;
        if (n <= 8) {
            auto key = remaining.size() >= 8
                           ? load_little<std::uint64_t>(remaining.data()) & (~0ULL >> (64 - 8 * n))
                           : short_key(piece);
            hash = key * multiplier;
            if ((piece.back() ? vocabulary_.find_short<false>(key, hash)
                              : vocabulary_.find_long(piece, hash))
                != unranked)
                return 1;
            if (n <= 2)
                return 1 + (n == 2 && vocabulary_.pair(piece.data()) == unranked);
        } else {
            hash = long_hash(piece);
            if (vocabulary_.find_long(piece, hash) != unranked)
                return 1;
        }
        auto& slot = cache[(hash >> 32) % cache.size()];
        if (slot.bytes == piece)
            return slot.tokens;
        const auto tokens = count_merges(piece, vocabulary_);
        slot = {piece, tokens};
        return tokens;
    }

    Family family_;

    Vocabulary vocabulary_;
};

const Encoding&
select_encoding(std::string_view name) {
    if (name == "o200k_base" || name == "o200k_harmony") {
        static const Encoding encoding("o200k_base", Family::o200k);
        return encoding;
    }
    if (name == "cl100k_base") {
        static const Encoding encoding("cl100k_base", Family::cl100k);
        return encoding;
    }
    if (name == "p50k_base" || name == "p50k_edit") {
        static const Encoding encoding("p50k_base", Family::gpt2);
        return encoding;
    }
    if (name == "r50k_base" || name == "gpt2") {
        static const Encoding encoding("r50k_base", Family::gpt2);
        return encoding;
    }
    throw std::invalid_argument("unknown tokenizer encoding: " + std::string(name));
}

} // namespace

void
set_tokenizer_data_dir(std::filesystem::path directory) {
    // Resolve the platform separator once, before appending ASCII filenames.
    directory /= "";
    const std::lock_guard lock(tokenizer_directory_lock);
    tokenizer_directory = std::move(directory);
}

std::size_t
token_count(std::string_view input, std::string_view name) {
    const auto& encoding = select_encoding(name);
    return count_parallel(input, [&](std::string_view range) { return encoding.count(range); });
}

std::size_t
token_count_serial(std::string_view input, std::string_view name) {
    return select_encoding(name).count(input);
}

bool
token_boundary(char32_t left, char32_t right) noexcept {
    const auto valid = [](char32_t c) { return c <= 0x10ffff && (c < 0xd800 || c > 0xdfff); };
    if (!valid(left) || !valid(right))
        return false;
    return token_cut(token_scan::category(left), token_scan::category(right), right);
}

} // namespace syntwine
