#pragma once

#include "syntwine/detail/formats/byte_run.hpp"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <vector>
#include <yyjson.h>
#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#endif

namespace syntwine::records {

// Accept only a complete array of flat objects on already validated UTF-8.
// The first object supplies literal runs (including keys, delimiters and
// whitespace) separated by scalar fields. Each later object must match every
// literal byte and the full grammar of each field. On any miss the caller
// parses the original input with its ordinary diagnostics and depth policy.
inline constexpr std::size_t sample_limit = 4096;

enum class Hole { text, number, literal };

struct Field {
    std::string_view name;
    std::string_view prefix;
    Hole type;
    std::string_view value;
};

inline const char*
unquoted(const char* p, const char* end) noexcept {
#if defined(__SSE2__) || defined(_M_X64)
    const auto quote = _mm_set1_epi8('"');
    const auto slash = _mm_set1_epi8('\\');
    const auto low = _mm_set1_epi8(31);
    while (end - p >= 16) {
        const auto v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
        const auto special = _mm_or_si128(_mm_cmpeq_epi8(v, quote), _mm_cmpeq_epi8(v, slash));
        const auto controls = _mm_cmpeq_epi8(_mm_min_epu8(v, low), v);
        const auto bits = static_cast<unsigned>(_mm_movemask_epi8(_mm_or_si128(special, controls)));
        if (bits)
            return p + std::countr_zero(bits);
        p += 16;
    }
#endif
    while (p != end && *p != '"' && *p != '\\' && static_cast<unsigned char>(*p) >= 32)
        ++p;
    return p;
}

inline bool
digit(unsigned char c) noexcept {
    return static_cast<unsigned>(c - '0') < 10;
}

inline const char*
number(const char* p, const char* end) noexcept {
    if (p != end && *p == '-')
        ++p;
    if (p == end || !digit(*p))
        return end;
    if (*p++ != '0')
        while (p != end && digit(*p))
            ++p;
    if (p != end && *p == '.') {
        ++p;
        if (p == end || !digit(*p))
            return end;
        do
            ++p;
        while (p != end && digit(*p));
    }
    if (p != end && (*p == 'e' || *p == 'E')) {
        ++p;
        if (p != end && (*p == '-' || *p == '+'))
            ++p;
        if (p == end || !digit(*p))
            return end;
        do
            ++p;
        while (p != end && digit(*p));
    }
    return p;
}

inline const char*
whitespace(const char* p, const char* end) noexcept {
    while (p != end && (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t'))
        ++p;
    return p;
}

inline const char*
scan(Hole kind, const char* p, const char* end) noexcept {
    if (kind == Hole::text)
        return unquoted(p, end);
    if (kind == Hole::number)
        return number(p, end);
    const std::string_view s(p, end);
    if (s.starts_with("true") || s.starts_with("null"))
        return p + 4;
    if (s.starts_with("false"))
        return p + 5;
    return end;
}

struct Row {
    std::vector<Field> fields;
    std::string_view tail;

    std::size_t
    sample(std::string_view data) {
        const auto n = std::min<std::size_t>(data.size(), sample_limit);
        // In-situ strings give byte offsets in this private, padded copy.
        // Excluding escapes makes all key lengths equal to their source widths.
        std::string input(data.substr(0, n));
        input.resize(n + YYJSON_PADDING_SIZE);
        std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)> doc(
            yyjson_read_opts(
                input.data(),
                n,
                YYJSON_READ_INSITU | YYJSON_READ_STOP_WHEN_DONE | YYJSON_READ_NUMBER_AS_RAW,
                nullptr,
                nullptr
            ),
            yyjson_doc_free
        );
        if (!doc)
            return 0;
        auto* root = yyjson_doc_get_root(doc.get());
        const auto length = yyjson_doc_get_read_size(doc.get());
        if (!yyjson_is_obj(root) || data.substr(0, length).find('\\') != std::string_view::npos)
            return 0;
        fields.reserve(yyjson_get_len(root));
        std::size_t pos = 0;
        auto it = yyjson_obj_iter_with(root);
        while (auto* key = yyjson_obj_iter_next(&it)) {
            auto* val = yyjson_obj_iter_get_val(key);
            if (yyjson_is_ctn(val))
                return 0;
            const auto key_at = static_cast<std::size_t>(yyjson_get_str(key) - input.data());
            const auto name = data.substr(key_at, yyjson_get_len(key));
            auto* p = whitespace(name.data() + name.size() + 1, data.data() + length);
            p = whitespace(p + 1, data.data() + length);
            const auto hole = yyjson_is_str(val)   ? Hole::text
                              : yyjson_is_raw(val) ? Hole::number
                                                   : Hole::literal;
            const auto start = static_cast<std::size_t>(p - data.data()) + (hole == Hole::text);
            fields.push_back({name, data.substr(pos, start - pos), hole, {}});
            pos = hole == Hole::literal ? start + (*p == 'f' ? 5 : 4) : start + yyjson_get_len(val);
        }
        tail = data.substr(pos, length - pos);
        return length;
    }

    const char*
    consume(const char* p, const char* end) noexcept {
        for (auto& part : fields) {
            const auto segment = part.prefix;
            if (static_cast<std::size_t>(end - p) < segment.size()
                || std::memcmp(p, segment.data(), segment.size()))
                return end;
            p += segment.size();
            auto* start = p;
            p = scan(part.type, p, end);
            part.value = {start, static_cast<std::size_t>(p - start)};
        }
        if (static_cast<std::size_t>(end - p) < tail.size()
            || std::memcmp(p, tail.data(), tail.size()))
            return end;
        return p + tail.size();
    }
};

#ifdef SYNTWINE_BYTE_RUN
// Number punctuation stays literal; unescaped string contents admit
// non-control bytes other than quote and backslash.
inline bool
prepare(detail::ByteRun& run, std::string_view s, const Row& r) {
    return run.prepare(s, [&](std::string& lo, std::string& hi, std::string& str) {
        for (const auto& col : r.fields) {
            const auto start = static_cast<std::size_t>(col.value.data() - s.data());
            if (col.type == Hole::text) {
                std::fill_n(lo.data() + start, col.value.size(), 32);
                std::fill_n(hi.data() + start, col.value.size(), static_cast<char>(255));
                std::fill_n(str.data() + start, col.value.size(), static_cast<char>(255));
            } else if (col.type == Hole::number) {
                const auto first = start + (col.value.front() == '-');
                for (auto i = first; i < start + col.value.size(); ++i) {
                    if (!digit(s[i]))
                        continue;
                    // A multi-digit integer part must start with 1..9.
                    lo[i] = (i == first && digit(s[i + 1])) ? '1' : '0';
                    hi[i] = '9';
                }
            }
        }
        return true;
    });
}

#endif

struct Span {
    std::uint32_t start;
    std::uint32_t length;
};

// A verified run repeats the shape of the preceding literal row. Store
// its starting index and step once; variable-width rows retain exact spans.
// The caller bounds both offsets and row counts by the 32-bit input size.
class Index {
    struct Run {
        std::uint32_t first, stride, count, scalar;
    };

    std::vector<Span> rows;
    std::vector<Run> runs;
    std::uint32_t length = 0;

    Span
    row(const Run& g, std::uint32_t n) const {
        auto span = rows[g.scalar - 1];
        span.start += (n + 1) * g.stride;
        return span;
    }

public:
    void
    reserve(std::size_t n) {
        rows.reserve(n);
    }

    bool
    empty() const {
        return !length;
    }

    std::size_t
    size() const {
        return length;
    }

    void
    push_back(Span span) {
        rows.push_back(span);
        ++length;
    }

    void
    repeat(std::uint32_t stride, std::uint32_t count) {
        if (!count)
            return;
        runs.push_back({length, stride, count, static_cast<std::uint32_t>(rows.size())});
        length += count;
    }

    Span
    operator[](std::size_t index) const {
        // A row following a run is in the scalar suffix before the next run.
        auto at = std::upper_bound(runs.begin(), runs.end(), index, [](auto i, const auto& g) {
            return i < g.first;
        });
        if (at == runs.begin())
            return rows[index];
        const auto& g = *std::prev(at);
        const auto n = static_cast<std::uint32_t>(index - g.first);
        return n < g.count ? row(g, n) : rows[g.scalar + (n - g.count)];
    }

    void
    visit(auto emit) const {
        std::size_t i = 0;
        for (const auto& g : runs) {
            while (i < g.scalar)
                emit(rows[i++], false);
            for (std::uint32_t n = 0; n < g.count; ++n)
                emit(row(g, n), true);
        }
        while (i < rows.size())
            emit(rows[i++], false);
    }
};

inline Index
parse(std::string_view s, Row& row) {
    auto* p = s.data();
    const auto* end = p + s.size();
    p = whitespace(p, end);
    if (p == end || *p != '[')
        return {};
    p = whitespace(p + 1, end);
    if (p == end || *p != '{')
        return {};
    auto length = row.sample({p, static_cast<std::size_t>(end - p)});
    if (!length)
        return {};
    Index rows;
    rows.reserve(std::min<std::size_t>(65536, s.size() / length));
#ifdef SYNTWINE_BYTE_RUN
    detail::ByteRun layout;
    std::size_t consecutive = 0;
    const auto* separator = p;
#endif
    for (;;) {
        auto* next = row.consume(p, end);
        if (next == end)
            return {};
        const auto size = static_cast<std::uint32_t>(next - p);
        rows.push_back({static_cast<std::uint32_t>(p - s.data()), size});
#ifdef SYNTWINE_BYTE_RUN
        consecutive = size == length ? consecutive + 1 : 1;
        length = size;
        // The layout includes the preceding comma and whitespace. A
        // scalar row breaks each fixed-width run, so the separator always
        // comes from an already checked pair of records.
        if (consecutive >= 4 && prepare(layout, {separator, next}, row)) {
            const auto gap = p - separator;
            const auto stride = static_cast<std::uint32_t>(size + gap);
            const auto* from = next;
            next = layout.skip(next, end);
            rows.repeat(stride, static_cast<std::uint32_t>((next - from) / stride));
            consecutive = 0;
        }
        separator = next;
#endif
        p = whitespace(next, end);
        if (p == end)
            return {};
        if (*p == ']' && whitespace(p + 1, end) == end)
            return rows;
        if (*p != ',')
            return {};
        p = whitespace(p + 1, end);
    }
}
} // namespace syntwine::records
