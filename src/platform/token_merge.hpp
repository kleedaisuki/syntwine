#pragma once

namespace token_merge {
struct Link {
    std::uint8_t previous = 1, next = 1;
};

// Long pieces use a tournament tree. Each leaf holds the rank of one edge
// or the sentinel for a deleted edge; ties always descend to the left.
class LongRanks {
public:
    LongRanks(std::string_view piece, const auto& vocabulary)
        : leaves_(std::bit_ceil(piece.size())),
          ranks_(leaves_ * 2, unranked) {
        for (std::size_t i = 0; i + 1 < piece.size(); ++i)
            ranks_[leaves_ + i] = vocabulary.pair(piece.data() + i);
        for (std::size_t i = leaves_ - 1; i; --i)
            ranks_[i] = std::min(ranks_[2 * i], ranks_[2 * i + 1]);
    }

    void
    set(std::size_t at, Rank rank) noexcept {
        auto i = leaves_ + at;
        ranks_[i] = rank;
        for (i /= 2; i; i /= 2) {
            const auto best = std::min(ranks_[2 * i], ranks_[2 * i + 1]);
            if (best == ranks_[i])
                return;
            ranks_[i] = best;
        }
    }

    std::optional<std::size_t>
    first() const noexcept {
        if (ranks_[1] == unranked)
            return std::nullopt;
        std::size_t i = 1;
        while (i < leaves_)
            i = 2 * i + (ranks_[2 * i] != ranks_[1]);
        return i - leaves_;
    }

private:
    std::size_t leaves_;
    std::vector<Rank> ranks_;
};

template <class V>
std::size_t
merge_long(std::string_view piece, const V& vocabulary) {
    std::vector<Link> links(piece.size() + 1);
    LongRanks ranks(piece, vocabulary);
    auto update = [&](std::size_t left) {
        const auto mid = left + links[left].next;
        Rank rank = unranked;
        if (mid < piece.size())
            rank = vocabulary.rank_of(piece.substr(left, mid + links[mid].next - left));
        ranks.set(left, rank);
    };
    auto count = piece.size();
    while (const auto best = ranks.first()) {
        const auto left = *best;
        const auto right = left + links[left].next;
        const auto end = right + links[right].next;
        links[left].next = links[end].previous = static_cast<std::uint8_t>(end - left);
        ranks.set(right, unranked);
        if (left)
            update(left - links[left].previous);
        update(left);
        --count;
    }
    return count;
}

// Short pieces keep byte offsets and links between active units. Only
// adjacent ranks change after a merge. The low byte breaks equal ranks
// left-to-right, so one integer minimum suffices.
struct Unit {
    std::uint8_t start, prev, next, extensions;

    static Unit
    at(unsigned offset, unsigned index) noexcept {
        return {
            static_cast<std::uint8_t>(offset),
            static_cast<std::uint8_t>(index - 1),
            static_cast<std::uint8_t>(index + 1),
            255,
        };
    }
};

using Packed = std::uint32_t;
constexpr Packed no_edge = unranked << 8;

template <unsigned width>
std::uint16_t
scalar(const char* p) {
    auto u = reinterpret_cast<const unsigned char*>(p);
    if constexpr (width == 2)
        return ((u[0] & 31) << 6) | (u[1] & 63);
    return ((u[0] & 15) << 12) | ((u[1] & 63) << 6) | (u[2] & 63);
}

template <class V>
std::size_t
merge_few(std::string_view s, const V& v) {
    const auto n = s.size();
    if (n == 3)
        return 2 + (v.pair(s.data()) == unranked && v.pair(s.data() + 1) == unranked);
    const auto x = v.pair(s.data());
    const auto y = v.pair(s.data() + 1);
    const auto z = v.pair(s.data() + 2);
    if (x == unranked && y == unranked && z == unranked)
        return 4;
    if (y < x && y <= z)
        return 2 + (v.rank_of(s.substr(0, 3)) == unranked && v.rank_of(s.substr(1)) == unranked);
    if (x <= z)
        return 2 + (z == unranked && v.rank_of(s.substr(0, 3)) == unranked);
    return 2 + (x == unranked && v.rank_of(s.substr(1)) == unranked);
}

// For a tiny piece the whole frontier fits into two or four SIMD registers.
// Keep its extent fixed so that the minimum reduction stays branch-free.
// Store the last word once; each candidate then needs only a shift and
// mask or a single unaligned load fully inside the piece.
template <unsigned capacity, class V>
std::size_t
tiny(std::string_view piece, const V& vocabulary) {
    constexpr auto initial = [] {
        std::array<std::uint8_t, capacity + 1> next{}, previous{};
        for (unsigned i = 0; i <= capacity; ++i) {
            next[i] = static_cast<std::uint8_t>(i + 1);
            previous[i] = static_cast<std::uint8_t>(i - 1);
        }
        return std::pair{next, previous};
    }();
    const auto n = static_cast<unsigned>(piece.size());
    auto [next, previous] = initial;
    Packed ranks[capacity];
    std::fill_n(ranks, capacity, unranked);
    for (unsigned i = 0; i + 1 < n; ++i)
        ranks[i] = (vocabulary.pair(piece.data() + i) << 8) | i;
    const auto tail =
        capacity == 8 ? short_key(piece) : load_little<std::uint64_t>(piece.data() + n - 8);
    auto edge = [&](unsigned left, unsigned end) {
        const auto size = end - left;
        const auto* data = piece.data() + left;
        if constexpr (capacity > 8) {
            if (size > 8)
                return vocabulary.rank_of(std::string_view(data, size));
        }
        const auto bytes = capacity == 8   ? tail >> (8 * left)
                           : n - left >= 8 ? load_little<std::uint64_t>(data)
                                           : tail >> (8 * (left + 8 - n));
        const auto word = bytes & (~0ULL >> (8 * (8 - size)));
        if (piece[end - 1] == 0)
            return vocabulary.find_long(std::string_view(data, size), word * multiplier);
        return vocabulary.template find_short<true>(word, word * multiplier);
    };

    for (unsigned count = n;; --count) {
        auto best = unranked;
        for (const auto rank : ranks)
            best = std::min(best, rank);
        if (best >= no_edge)
            return count;
        const auto left = best & 255;
        const auto right = next[left];
        const auto end = next[right];
        const auto prev = previous[left];

        // Once three tokens remain, any one remaining edge gives the
        // final count. The caller has already checked the complete key.
        if (count == 4) {
            if (!left && ranks[end] < no_edge)
                return 2;
            if (end == n && ranks[0] < no_edge)
                return 2;
            if (left && edge(prev, end) != unranked)
                return 2;
            return 2 + (end == n || edge(left, next[end]) == unranked);
        }

        next[left] = end;
        previous[end] = static_cast<std::uint8_t>(left);
        ranks[right] = unranked;
        if (left)
            ranks[prev] = (edge(prev, end) << 8) | prev;
        ranks[left] = end < n ? ((edge(left, next[end]) << 8) | left) : unranked;
    }
}

template <class V>
std::size_t
resolve(std::string_view s, const V& v, Unit* units, Packed* ranks, unsigned size, Packed best) {
    units[size].start = static_cast<std::uint8_t>(s.size());
    auto update = [&](unsigned at) {
        const auto right = units[at].next;
        const auto l = units[at].start;
        if (right == size)
            return;
        const auto r = units[units[right].next].start;
        units[at].extensions = 255;
        ranks[at] = (v.rank_of(std::string_view(s.data() + l, r - l)) << 8) | at;
    };
    unsigned count = size;
    while (best < no_edge && count > 2) {
        if (--count == 2)
            break;
        const auto left = best & 255;
        const auto right = units[left].next;
        const auto end = units[right].next;
        units[left].next = end;
        units[end].prev = static_cast<std::uint8_t>(left);
        ranks[right] = no_edge;
        ranks[left] = no_edge;
        // For a known scalar pair, the high and low nibbles identify
        // possible left and right extensions. A missing bit proves
        // this boundary closed, even against a multi-scalar neighbor.
        const auto flags = units[left].extensions;
        if (left) {
            if (flags & (16u << (s[units[left].start - 1] & 3)))
                update(units[left].prev);
            else
                ranks[units[left].prev] = unranked;
        }
        if (end < size && (flags & (1u << (s[units[end].start] & 3))))
            update(left);
        best = no_edge;
        for (unsigned i = 0; i + 1 < size; ++i)
            best = std::min(best, ranks[i]);
    }
    return count;
}

template <class V>
std::size_t bytewise(std::string_view s, const V& v);

// A protected scalar cannot cross either boundary as a fragment of a
// token. Its internal merges therefore commute with all neighboring
// work until the scalar is complete. If it stays fragmented, it is a
// barrier: record its extra tokens but never merge through it.
// An initial space can fold with the scalar under the same argument
// when the right boundary is protected and the first merge involving
// the space precedes completion of the scalar.
template <unsigned width, class V>
std::size_t
scalar_run(std::string_view s, const V& v, unsigned start) {
    const auto n = static_cast<unsigned>(s.size());
    const char* data = s.data();
    Unit units[129];
    Packed ranks[128];
    unsigned size = 0, extra = 0;
    unsigned last = 0;
    Packed best = no_edge;
    auto append = [&](unsigned pos, unsigned len, unsigned tag = 0) {
        units[size] = Unit::at(pos, size);
        if (size) {
            const auto idx = size - 1;
            const auto l = units[idx].start;
            const auto length = pos + len - l;
            const bool pair = len == width && pos - l == width;
            const bool blocked = (last | tag) & (2u << 24);
            const bool possible = (last & (1u << 30)) && (tag & (1u << 31));
            auto edge = unranked;
            if (length == 2)
                edge = v.pair(data + l);
            else if (!blocked && pair && possible && width == 3) {
                edge = v.hanpair(scalar<3>(data + l), scalar<3>(data + pos));
                units[idx].extensions = static_cast<std::uint8_t>(edge >> 24);
            } else if (!blocked && (!pair || possible))
                edge = v.rank_of(std::string_view(data + l, length));
            ranks[idx] = (edge << 8) | idx;
            best = std::min(best, ranks[idx]);
        }
        last = tag;
        ++size;
    };
    unsigned prev = start ? v.successors(static_cast<unsigned char>(s.front())) : 0;
    unsigned u = scalar<width>(data + start);
    unsigned mask = v.successors(u);
    for (unsigned i = start; i < n; i += width) {
        const auto lead = static_cast<unsigned char>(s[i]);
        if ((width == 3 && (lead & 0xf0) != 0xe0) || (width == 2 && (lead & 0xe0) != 0xc0))
            return bytewise(s, v);
        const auto next = (i + width < n) ? scalar<width>(data + i + width) : 0;
        const auto m = (i + width < n) ? v.successors(next) : 0;
        const auto tag = v.triple(u);
        const bool outgoing = m & (256u << (u & 7));
        const bool prefix = i == 1 && s.front() == ' ' && !outgoing;
        if (prefix && ((tag >> 26) & 7)) {
            const auto count = (tag >> 26) & 7;
            append(0, width + 1, (count > 1 ? 2u : 1u) << 24);
            extra += count - 1;
        } else {
            if (i == 1)
                append(0, 1);
            if (!prefix && ((prev & (1u << ((u >> 6) & 7))) || outgoing)) {
                append(i, 1);
                append(i + 1, 1);
                if constexpr (width == 3)
                    append(i + 2, 1);
            } else {
                append(i, width, tag);
                extra += ((tag >> 24) & 3) - 1;
            }
        }
        prev = mask;
        mask = m;
        u = next;
    }
    if (best >= no_edge)
        return size + extra;
    return resolve(s, v, units, ranks, size, best) + extra;
}

template <class V>
std::size_t
bytewise(std::string_view s, const V& v) {
    const auto n = static_cast<unsigned>(s.size());
    Unit units[129];
    Packed ranks[128];
    Packed best = no_edge;
    for (unsigned i = 0; i < n; ++i) {
        units[i] = Unit::at(i, i);
        if (i + 1 < n) {
            const auto val = (v.pair(s.data() + i) << 8) | i;
            ranks[i] = val;
            best = std::min(best, val);
        }
    }
    return resolve(s, v, units, ranks, n, best);
}

template <class V>
std::size_t
short_piece(std::string_view s, const V& v) {
    if (s.size() <= 4)
        return merge_few(s, v);
    const auto start = static_cast<unsigned char>(s.front()) < 128;
    const auto lead = static_cast<unsigned char>(s[start]);
    if ((lead & 0xf0) == 0xe0 && (s.size() - start) % 3 == 0)
        return scalar_run<3>(s, v, start);
    if ((lead & 0xe0) == 0xc0 && (s.size() - start) % 2 == 0)
        return scalar_run<2>(s, v, start);
    if (s.size() <= 8)
        return tiny<8>(s, v);
    if (s.size() <= 16)
        return tiny<16>(s, v);
    return bytewise(s, v);
}

// Even a word with no regex boundary can have a BPE boundary. A
// crossing token must either contain both scalars in full or begin/end
// inside one. The three filters cover these cases independently. The
// window leaves both resulting pieces large enough for ordinary merging.
template <class V>
unsigned
independent_cut(const char* data, const V& v) {
    for (unsigned i = 108; i > 23; --i) {
        const auto lead = static_cast<unsigned char>(data[i]);
        std::uint16_t a, b;
        if ((lead & 0xf0) == 0xe0 && (static_cast<unsigned char>(data[i - 3]) & 0xf0) == 0xe0) {
            a = scalar<3>(data + i - 3);
            b = scalar<3>(data + i);
        } else if (
            (lead & 0xe0) == 0xc0 && (static_cast<unsigned char>(data[i - 2]) & 0xe0) == 0xc0
        ) {
            a = scalar<2>(data + i - 2);
            b = scalar<2>(data + i);
        } else
            continue;
        if ((v.successors(a) & (1u << ((b >> 6) & 7)))
            || (v.successors(b) & (256u << (a & 7)))
            || (v.triple(static_cast<std::uint16_t>(a * 40503U + b)) & (1u << 29)))
            continue;
        return i;
    }
    return 0;
}

template <class V>
std::size_t
long_piece(std::string_view s, const V& v) {
    std::size_t total = 0;
    while (s.size() > 128) {
        const auto cut = independent_cut(s.data(), v);
        if (!cut)
            return total + merge_long(s, v);
        const auto part = s.substr(0, cut);
        total += v.rank_of(part) != unranked ? 1 : short_piece(part, v);
        s.remove_prefix(cut);
    }
    return total + (v.rank_of(s) != unranked ? 1 : short_piece(s, v));
}
} // namespace token_merge

// The caller has already ruled out a single vocabulary entry.
template <class V>
std::size_t
count_merges(std::string_view s, const V& v) {
    return s.size() > 128 ? token_merge::long_piece(s, v) : token_merge::short_piece(s, v);
}
