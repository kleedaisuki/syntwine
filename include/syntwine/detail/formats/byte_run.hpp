#pragma once

#if defined(__SSE2__) || defined(_M_X64)
#if (defined(__GNUC__) || defined(__clang__)) && !defined(_MSC_VER)
#include <immintrin.h>
#define SYNTWINE_RUN_AVX2
#else
#include <emmintrin.h>
#endif
#define SYNTWINE_BYTE_RUN
#elif defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#define SYNTWINE_BYTE_RUN
#endif

#ifdef SYNTWINE_BYTE_RUN
#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace syntwine::detail {

// A verified sample provides literals. The grammar may relax individual
// positions to closed byte intervals. An unrecognized row is left untouched
// for the ordinary parser, including a partial row at the end of the input.
class ByteRun {
#if defined(__SSE2__) || defined(_M_X64)
    struct Chunk {
        __m128i offset, width, text;

        Chunk(const char* lo, const char* hi, const char* mask) {
            offset = _mm_sub_epi8(
                _mm_set1_epi8(-128),
                _mm_loadu_si128(reinterpret_cast<const __m128i*>(lo))
            );
            width = _mm_add_epi8(offset, _mm_loadu_si128(reinterpret_cast<const __m128i*>(hi)));
            text = _mm_loadu_si128(reinterpret_cast<const __m128i*>(mask));
        }

        template <bool strings>
        __m128i
        check(const char* p) const {
            const auto v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
            // Translate each allowed byte interval to [-128, bound] modulo
            // 256. A single signed comparison now rejects both sides.
            const auto bad = _mm_cmpgt_epi8(_mm_add_epi8(v, offset), width);
            if constexpr (!strings)
                return bad;
            const auto special = _mm_or_si128(
                _mm_cmpeq_epi8(v, _mm_set1_epi8('"')),
                _mm_cmpeq_epi8(v, _mm_set1_epi8('\\'))
            );
            return _mm_or_si128(bad, _mm_and_si128(special, text));
        }
    };

    static __m128i
    combine(__m128i a, __m128i b) noexcept {
        return _mm_or_si128(a, b);
    }

    static bool
    any(__m128i a) noexcept {
        return _mm_movemask_epi8(a) != 0;
    }
#else
    struct Chunk {
        uint8x16_t lower, upper, text;

        static uint8x16_t
        load(const char* p) noexcept {
            return vld1q_u8(reinterpret_cast<const unsigned char*>(p));
        }

        Chunk(const char* lo, const char* hi, const char* mask)
            : lower(load(lo)),
              upper(load(hi)),
              text(load(mask)) {}

        template <bool strings>
        uint8x16_t
        check(const char* p) const noexcept {
            const auto v = load(p);
            const auto bad = vorrq_u8(vcltq_u8(v, lower), vcgtq_u8(v, upper));
            if constexpr (!strings)
                return bad;
            const auto special =
                vorrq_u8(vceqq_u8(v, vdupq_n_u8('"')), vceqq_u8(v, vdupq_n_u8('\\')));
            return vorrq_u8(bad, vandq_u8(special, text));
        }
    };

    static uint8x16_t
    combine(uint8x16_t a, uint8x16_t b) noexcept {
        return vorrq_u8(a, b);
    }

    static bool
    any(uint8x16_t a) noexcept {
        return vmaxvq_u8(a) != 0;
    }
#endif

    std::vector<Chunk> chunks;
    std::size_t width = 0;
    bool strings = false;
    std::string lo, hi, str;

public:
    bool
    prepare(std::string_view sample, auto constrain) {
        if (sample.size() < 16 || sample.size() > 4096)
            return false;
        width = sample.size();
        lo.assign(sample);
        hi = lo;
        str.assign(width, 0);
        if (!constrain(lo, hi, str))
            return false;
        strings = str.find_first_not_of(char{0}) != std::string::npos;
        compile();
        return true;
    }

    const char*
    skip(const char* p, const char* end) {
        return consume(p, end, [](const char*) {});
    }

    const char*
    consume(const char* p, const char* end, auto emit) {
        if (strings)
            return consume_run<true>(p, end, emit);
        return consume_run<false>(p, end, emit);
    }

private:
#ifdef SYNTWINE_RUN_AVX2
    [[gnu::target("avx2")]] static __m256i
    load(const char* p) {
        return _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p));
    }

    template <bool check_strings>
    [[gnu::target("avx2")]] __m256i
    check(const char* p, std::size_t i) const {
        const auto v = load(p + i);
        const auto shifted = _mm256_add_epi8(v, load(lo.data() + i));
        const auto bad = _mm256_cmpgt_epi8(shifted, load(hi.data() + i));
        if constexpr (!check_strings)
            return bad;
        const auto special = _mm256_or_si256(
            _mm256_cmpeq_epi8(v, _mm256_set1_epi8('"')),
            _mm256_cmpeq_epi8(v, _mm256_set1_epi8('\\'))
        );
        return _mm256_or_si256(bad, _mm256_and_si256(special, load(str.data() + i)));
    }

    template <bool check_strings>
    [[gnu::target("avx2")]] const char*
    wide(const char* p, const char* end) {
        // Bias in place after the probe. Replication guarantees at least
        // 64 bytes, and the final vector stops at the last byte of a batch.
        auto* lower = lo.data();
        auto* upper = hi.data();
        for (std::size_t i = 0; i < width; ++i) {
            lower[i] = static_cast<char>(-128 - lower[i]);
            upper[i] = static_cast<char>(upper[i] + lower[i]);
        }
        while (width <= static_cast<std::size_t>(end - p)) {
            auto all = check<check_strings>(p, width - 32);
            for (std::size_t i = 0; i < width - 32; i += 32)
                all = _mm256_or_si256(all, check<check_strings>(p, i));
            if (_mm256_movemask_epi8(all))
                break;
            p += width;
        }
        return p;
    }
#endif
    void
    compile() {
        // Overlap the last block rather than reading a padded tail.
        chunks.clear();
        for (std::size_t i = 0;; i += 16) {
            i = std::min(i, width - 16);
            chunks.emplace_back(lo.data() + i, hi.data() + i, str.data() + i);
            if (i + 16 == width)
                break;
        }
    }

    template <bool check_strings>
    const char*
    consume_run(const char* p, const char* end, auto emit) {
        // Short runs often change layout at a digit boundary. Confirm a
        // stable stride before grouping four rows under one SIMD tail.
        constexpr std::size_t probe = 12, batch = 4;
        if (static_cast<std::size_t>(end - p) < (probe + batch) * width)
            return scan<check_strings, 1>(p, end, emit);
        const auto* limit = p + probe * width;
        p = scan<check_strings, 1>(p, limit, emit);
        if (p != limit)
            return p;
        for (auto* mask : {&lo, &hi, &str}) {
            mask->reserve(width * batch);
            for (std::size_t i = 1; i < batch; ++i)
                mask->append(*mask, 0, width);
        }
        width *= batch;
#ifdef SYNTWINE_RUN_AVX2
        if (__builtin_cpu_supports("avx2")) {
            const auto* stop = wide<check_strings>(p, end);
            for (auto* at = p; at < stop; at += width / batch)
                emit(at);
            return stop;
        }
#endif
        compile();
        return scan<check_strings, batch>(p, end, emit);
    }

    template <bool check_strings, std::size_t batch>
    const char*
    scan(const char* p, const char* end, auto emit) const {
        const auto stride = width / batch;
        while (width <= static_cast<std::size_t>(end - p)) {
            auto all = chunks.back().check<check_strings>(p + width - 16);
            auto* q = p;
            for (std::size_t i = 0; i < chunks.size() - 1; ++i, q += 16)
                all = combine(all, chunks[i].check<check_strings>(q));
            if (any(all))
                break;
            for (std::size_t i = 0; i < batch; ++i)
                emit(p + i * stride);
            p += width;
        }
        return p;
    }
};

} // namespace syntwine::detail

#undef SYNTWINE_RUN_AVX2
#endif
