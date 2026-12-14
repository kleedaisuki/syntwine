#pragma once

#include "token_categories.hpp"

constexpr bool
digit(unsigned char c) noexcept {
    return c >= '0' && c <= '9';
}

constexpr bool
letter(unsigned char c) noexcept {
    return (c | 32) >= 'a' && (c | 32) <= 'z';
}

constexpr bool
newline(unsigned char c) noexcept {
    return c == '\n' || c == '\r';
}

constexpr bool
space(unsigned char c) noexcept {
    return c == ' ' || (c >= '\t' && c <= '\r');
}

namespace token_scan {

struct Scalar {
    TokenTag tag;
    unsigned width;
};

inline TokenTag
category(char32_t code) noexcept {
    const auto offset = 128u * token_pages[code >> 7] + (code & 127);
    return TokenTag{token_tags[offset]};
}

// The caller has validated the whole buffer. Never read a partial next scalar.
inline Scalar
read(const unsigned char* p) noexcept {
    const auto first = *p;
    if (first < 128)
        return {TokenTag{token_tags[first]}, 1};
    unsigned code = p[1] & 63;
    unsigned width;
    if (first < 0xe0) {
        code |= (first & 31u) << 6;
        width = 2;
    } else if (first < 0xf0) {
        code = ((first & 15u) << 12) | (code << 6) | (p[2] & 63);
        width = 3;
    } else {
        code = ((first & 7u) << 18) | (code << 12) | ((p[2] & 63u) << 6) | (p[3] & 63);
        width = 4;
    }
    return {category(code), width};
}

inline std::size_t
contraction(const unsigned char* p, std::size_t n, bool legacy) noexcept {
    if (n < 2 || *p != '\'')
        return 0;
    const auto fold = legacy ? 0u : 32u;
    const auto c = p[1] | fold;
    if (c == 's' || c == 't' || c == 'd' || c == 'm')
        return 2;
    if (n < 3)
        return 0;
    const auto d = p[2] | fold;
    // Long s is the only non-ASCII member of these Unicode case-fold classes.
    if ((!legacy && p[1] == 0xc5 && p[2] == 0xbf)
        || ((c == 'r' || c == 'v') && d == 'e')
        || (c == 'l' && d == 'l'))
        return 3;
    return 0;
}

inline std::size_t
word(const unsigned char* p, std::size_t n, std::size_t i, Family family) noexcept {
    if (family != Family::o200k) {
        while (i < n) {
            const auto c = read(p + i);
            if (c.tag > TokenTag::dual)
                break;
            i += c.width;
        }
        return i;
    }
    // A lower-case run may contain marks, uncased or modifier letters.
    // These can also finish the greedy upper-case prefix. Without any Ll,
    // the first pattern wins through the *last* such dual character.
    std::size_t dual = 0;
    bool lower = false;
    while (i < n) {
        const auto c = read(p + i);
        if (c.tag > TokenTag::mark || (lower && c.tag == TokenTag::upper))
            break;
        i += c.width;
        lower |= c.tag == TokenTag::lower;
        if (c.tag >= TokenTag::dual)
            dual = i;
    }
    if (!lower && dual)
        i = dual;
    return i + contraction(p + i, n - i, false);
}

inline std::size_t
whitespace(const unsigned char* p, std::size_t n, Family family) noexcept {
    std::size_t i = 0, line = 0, last = 0;
    while (i < n) {
        const auto c = read(p + i);
        if (c.tag != TokenTag::blank && c.tag != TokenTag::line)
            break;
        last = i;
        i += c.width;
        if (c.tag == TokenTag::line)
            line = i;
    }
    if (line && family != Family::gpt2 && (i < n || family == Family::o200k))
        return line;
    return i == n || !last ? i : last;
}

inline bool
punct(TokenTag c) noexcept {
    return c == TokenTag::other || c == TokenTag::mark;
}

} // namespace token_scan

inline std::size_t
next_piece(std::string_view text, Family family) noexcept {
    using namespace token_scan;
    const auto* p = reinterpret_cast<const unsigned char*>(text.data());
    const auto n = text.size();
    const auto first = token_scan::read(p);
    const bool legacy = family == Family::gpt2;
    const bool modern = family == Family::o200k;
    if (!modern && *p == '\'') {
        if (auto len = contraction(p, n, legacy))
            return len;
    }
    const auto top = modern ? TokenTag::mark : TokenTag::dual;
    if (first.tag <= top)
        return word(p, n, 0, family);
    auto c = first;
    std::size_t i = 0;
    const bool prefix =
        legacy ? *p == ' ' : first.tag != TokenTag::line && first.tag != TokenTag::number;
    if (prefix && first.width < n) {
        auto after = token_scan::read(p + first.width);
        if (after.tag <= top)
            return word(p, n, first.width, family);
        if (*p == ' ') {
            c = after;
            i = 1;
        }
    }
    if (c.tag == TokenTag::number && (!i || legacy)) {
        auto count = 0u;
        do {
            i += c.width;
            if (i == n || (!legacy && ++count == 3))
                return i;
            c = token_scan::read(p + i);
        } while (c.tag == TokenTag::number);
        return i;
    }
    if (!punct(c.tag))
        return whitespace(p, n, family);
    do {
        i += c.width;
        if (i == n)
            return i;
        c = token_scan::read(p + i);
    } while (punct(c.tag));
    if (!legacy)
        while (i < n && (newline(p[i]) || (modern && p[i] == '/')))
            ++i;
    return i;
}

namespace token_scan {
#if (defined(__SSE2__) || defined(_M_X64))                                                         \
    && (defined(__GNUC__) || defined(__clang__))                                                   \
    && !defined(_MSC_VER)
#define SYNTWINE_TOKEN_AVX2
#endif
#if defined(__aarch64__) && defined(__ARM_NEON) && !defined(__AARCH64EB__)
#define SYNTWINE_TOKEN_NEON
#endif
#if defined(__SSE2__) || defined(_M_X64) || defined(SYNTWINE_TOKEN_NEON)

// One bit per byte, low bit first. For ASCII letters bit 5 identifies lower case.
struct Masks {
    std::uint64_t alpha{}, lowercase{}, numbers{}, spaces{}, breaks{}, white{}, slashes{}, stop{},
        dual{}, trail{}, han{};

#if defined(SYNTWINE_TOKEN_NEON)
    void
    classify(const unsigned char* text) noexcept {
        const auto block = vld1q_u8_x4(text);
        // Apply weights before the pairwise additions; each sum groups
        // eight disjoint bits into a byte, in increasing address order.
        const uint8x16_t weights = {1, 2, 4, 8, 16, 32, 64, 128, 1, 2, 4, 8, 16, 32, 64, 128};
        auto bits = [&](auto match) {
            auto lane = [&](int i) { return vandq_u8(weights, match(block.val[i])); };
            const auto lo = vpaddq_u8(lane(0), lane(1));
            const auto hi = vpaddq_u8(lane(2), lane(3));
            const auto groups = vpaddq_u8(lo, hi);
            return vgetq_lane_u64(vreinterpretq_u64_u8(vpaddq_u8(groups, groups)), 0);
        };
        auto eq = [](uint8x16_t c, unsigned char value) { return vceqq_u8(c, vdupq_n_u8(value)); };
        auto range = [](uint8x16_t c, unsigned char lo, unsigned char hi) {
            return vcleq_u8(vsubq_u8(c, vdupq_n_u8(lo)), vdupq_n_u8(hi - lo));
        };
        alpha = bits([&](auto v) { return range(vorrq_u8(v, vdupq_n_u8(32)), 'a', 'z'); });
        lowercase = bits([](auto v) { return vtstq_u8(v, vdupq_n_u8(32)); });
        numbers = bits([&](auto v) { return range(v, '0', '9'); });
        spaces = bits([&](auto v) { return eq(v, ' '); });
        white = bits([&](auto v) { return range(v, 9, 13); });
        breaks = bits([&](auto v) { return vorrq_u8(eq(v, '\n'), eq(v, '\r')); });
        slashes = bits([&](auto v) { return eq(v, '/'); });
        han = bits([&](auto v) { return range(v, 0xe5, 0xe9); });
        stop = bits([&](auto v) { return vorrq_u8(vcgtq_u8(v, vdupq_n_u8(127)), eq(v, '\'')); });
    }
#else
    // x86 range checks add 128-lo modulo 256 before a signed comparison,
    // mapping [lo, hi] to [-128, hi-lo-128].
    inline void
    append(const char* p, unsigned shift) noexcept {
        const auto v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
        auto bits = [shift](__m128i m) { return std::uint64_t(_mm_movemask_epi8(m)) << shift; };
        auto eq = [v](char c) { return _mm_cmpeq_epi8(v, _mm_set1_epi8(c)); };
        auto range = [](__m128i c, int lo, int hi) {
            return _mm_cmpgt_epi8(
                _mm_set1_epi8(static_cast<char>(hi - lo - 127)),
                _mm_add_epi8(c, _mm_set1_epi8(static_cast<char>(128 - lo)))
            );
        };
        alpha |= bits(range(_mm_or_si128(v, _mm_set1_epi8(32)), 'a', 'z'));
        lowercase |= bits(_mm_slli_epi16(v, 2));
        numbers |= bits(range(v, '0', '9'));
        spaces |= bits(eq(' '));
        white |= bits(range(v, 9, 13));
        breaks |= bits(_mm_or_si128(eq('\n'), eq('\r')));
        slashes |= bits(eq('/'));
        han |= bits(range(v, 0xe5, 0xe9));
        stop |= bits(_mm_or_si128(v, eq('\'')));
    }

#if defined(SYNTWINE_TOKEN_AVX2)
    [[gnu::target("avx2")]] inline void
    append32(const char* p, unsigned shift) noexcept {
        const auto v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p));
        auto bits = [shift](__m256i m) __attribute__((target("avx2"))) {
            return std::uint64_t(static_cast<std::uint32_t>(_mm256_movemask_epi8(m))) << shift;
        };
        auto eq = [v](char c) __attribute__((target("avx2"))) {
            return _mm256_cmpeq_epi8(v, _mm256_set1_epi8(c));
        };
        auto range = [&](__m256i c, int lo, int hi) __attribute__((target("avx2"))) {
            return _mm256_cmpgt_epi8(
                _mm256_set1_epi8(static_cast<char>(hi - lo - 127)),
                _mm256_add_epi8(c, _mm256_set1_epi8(static_cast<char>(128 - lo)))
            );
        };
        alpha |= bits(range(_mm256_or_si256(v, _mm256_set1_epi8(32)), 'a', 'z'));
        lowercase |= bits(_mm256_slli_epi16(v, 2));
        numbers |= bits(range(v, '0', '9'));
        spaces |= bits(eq(' '));
        white |= bits(range(v, 9, 13));
        breaks |= bits(_mm256_or_si256(eq('\n'), eq('\r')));
        slashes |= bits(eq('/'));
        han |= bits(range(v, 0xe5, 0xe9));
        stop |= bits(_mm256_or_si256(v, eq('\'')));
    }
#endif
#endif

    void
    expand(const unsigned char* text) noexcept {
        lowercase &= ~stop;
        auto starts = stop;
        // Every E5..E9 sequence is an uncased letter (U+5000..9FFF).
        // Broadcast its class across all three bytes; expand other Unicode
        // scalars using the same two-level category table as next_piece.
        trail = (han << 1) | (han << 2);
        dual = han | trail;
        alpha |= dual;
        starts &= ~dual;
        while (starts) {
            const auto i = std::countr_zero(starts);
            if (text[i] == '\'')
                break;
            auto [tag, width] = read(text + i);
            if (tag >= TokenTag::mark && tag != TokenTag::other)
                break;
            auto bytes = ((std::uint64_t{1} << width) - 1) << i;
            trail |= bytes & (starts - 1);
            if (tag != TokenTag::other)
                alpha |= bytes;
            if (tag == TokenTag::lower)
                lowercase |= bytes;
            if (tag == TokenTag::dual)
                dual |= bytes;
            starts &= ~bytes;
        }
        stop = starts;
    }
};

inline std::uint64_t
before(std::uint64_t x) noexcept {
    return (x & -x) - 1;
}

inline std::uint64_t
bound(const Masks& m, Family family) noexcept {
    const bool legacy = family == Family::gpt2;
    const bool modern = family == Family::o200k;
    // Stop before a contraction, slash tail or ambiguous dual-to-upper
    // transition. The final open piece, including any unresolved prefix,
    // is scanned again starting from its own boundary.
    auto stop = m.stop;
    if (modern) {
        stop |= m.slashes & (m.breaks << 1);
        stop |= (m.dual << 1) & m.alpha & ~(m.dual | m.lowercase);
    }
    auto safe = before(stop);
    const auto ws = m.white | m.spaces;
    const auto punct = ~(m.alpha | m.numbers | ws);
    // A standalone punctuation scalar can prefix a word; one inside a
    // longer punctuation run or already paired with a space cannot.
    const auto marks = punct & ~((punct | m.spaces) << 1);
    const auto h = ws & ~m.breaks;
    const auto ext = m.trail & ~(m.trail + ((marks << 1) & m.trail));
    const auto prefixes = legacy ? m.spaces : (h | marks | ext);
    auto words = m.alpha & ~((m.alpha | prefixes) << 1);
    if (modern)
        words |= m.alpha & ~(m.lowercase | m.dual) & ((m.lowercase & m.alpha) << 1);
    auto numbers = m.numbers & ~(m.numbers << 1);
    auto blanks = ws;
    if (legacy) {
        numbers &= ~(m.spaces << 1);
    } else {
        const auto long_runs = m.numbers & (m.numbers << 1) & (m.numbers << 2) & (m.numbers << 3);
        auto triples = numbers;
        while ((triples = (triples << 3) & long_runs))
            numbers |= triples;
        // A carry marks every CR/LF immediately following punctuation.
        const auto f = m.breaks;
        const auto attached = f & ~(f + (f & (punct << 1)));
        blanks &= ~attached;
    }
    auto gaps = blanks & ~(blanks << 1);
    gaps |= (legacy ? ws : h) & ((~ws & safe) >> 1);
    if (!legacy) {
        // A horizontal run after a free CR/LF starts a new piece only
        // when the next non-horizontal character is known and not CR/LF.
        // Carry through each run to inspect its terminator in parallel.
        const auto starts = h & ((blanks & m.breaks) << 1) & safe;
        if (starts) {
            const auto body = h & safe;
            const auto after = body + starts;
            if (after < body || ((after & ~body) & (m.breaks | ~safe)))
                safe &= before(starts);
            gaps |= starts;
        }
    }
    return (words | numbers | marks | gaps) & safe & ~std::uint64_t{1};
}
#if defined(SYNTWINE_TOKEN_AVX2)
[[gnu::target("avx2")]] inline std::uint64_t
piece_starts32(const char* text, Family family) noexcept {
    Masks m;
    m.append32(text, 0);
    m.append32(text + 32, 32);
    if (m.stop)
        m.expand(reinterpret_cast<const unsigned char*>(text));
    return bound(m, family);
}
#endif
#endif
} // namespace token_scan

// All consecutive, confirmed piece starts after offset zero. On an empty
// mask the caller consumes exactly one scalar-scanned piece instead.
inline std::uint64_t
piece_starts([[maybe_unused]] std::string_view text, [[maybe_unused]] Family family) noexcept {
#if defined(__SSE2__) || defined(_M_X64) || defined(SYNTWINE_TOKEN_NEON)
    if (text.size() < 64)
        return 0;
#if defined(SYNTWINE_TOKEN_AVX2)
    if (__builtin_cpu_supports("avx2"))
        return token_scan::piece_starts32(text.data(), family);
#endif
    token_scan::Masks m;
#if defined(SYNTWINE_TOKEN_NEON)
    m.classify(reinterpret_cast<const unsigned char*>(text.data()));
#else
    for (unsigned i = 0; i < 64; i += 16)
        m.append(text.data() + i, i);
#endif
    if (m.stop)
        m.expand(reinterpret_cast<const unsigned char*>(text.data()));
    return token_scan::bound(m, family);
#else
    return 0;
#endif
}

#undef SYNTWINE_TOKEN_NEON
#undef SYNTWINE_TOKEN_AVX2
