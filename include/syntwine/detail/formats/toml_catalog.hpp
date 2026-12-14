#pragma once

#include "syntwine/detail/formats/byte_run.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <string_view>
#include <vector>

namespace syntwine {

// Flat TOML catalogs have one namespace of root keys and section names.
// Simple keys, scalar values and scalar-only inline tables make each section
// self-contained. The caller owns and validates the UTF-8 bytes. Anything
// outside this grammar, including all diagnostics, belongs to toml++.
class TomlCatalog {
    using Size = std::uint32_t;

    struct Row {
        Size key, length, first, last;
    };

    struct Declaration {
        std::string_view key, prefix;
    };

    struct Cursor;

    class Fields {
        std::array<Declaration, 8> small_;
        std::size_t n_ = 0;
        std::vector<std::string_view> extra_;

    public:
        bool
        start(Cursor& in) {
            const auto previous = n_;
            if (!finish())
                return false;
            extra_.clear();
            n_ = 0;
            // Each prefix contains a previously validated key and '='.
            // Their order guarantees uniqueness while the schema matches.
            while (n_ < previous && in.take(small_[n_].prefix)) {
                if (!in.value())
                    return false;
                ++n_;
            }
            return true;
        }

        bool
        add(std::string_view key, std::string_view prefix = {}) {
            for (std::size_t i = 0; i < n_; ++i)
                if (key == small_[i].key)
                    return false;
            if (n_ < small_.size()) {
                small_[n_++] = {key, prefix};
                return true;
            }
            extra_.push_back(key);
            return true;
        }

        bool
        finish() {
            return unique(extra_, [](std::string_view key) { return key; });
        }
    };

public:
    static std::optional<TomlCatalog>
    read(std::string_view data) {
        if (data.size() > std::numeric_limits<Size>::max())
            return {};
        TomlCatalog result(data);
        if (!result.scan())
            return {};
        return result;
    }

    struct Section {
        Size offset, length;
    };

    std::optional<Section>
    section(std::string_view key) const {
        auto it = std::ranges::lower_bound(entries_, key, before, [this](const Row& row) {
            return name(row);
        });
        if (it == entries_.end() || name(*it) != key)
            return {};
        const auto& row = *it;
        if (!row.first)
            return {};
        return Section{row.first, row.last - row.first};
    }

private:
    explicit TomlCatalog(std::string_view text)
        : text_(text) {}

    static inline constexpr auto bare = [] {
        std::array<bool, 256> result{};
        for (auto c :
             std::string_view("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-"))
            result[static_cast<unsigned char>(c)] = true;
        return result;
    }();

    struct Cursor {
        const char* p;
        const char* end;

        char
        peek() const {
            return p == end ? '\0' : *p;
        }

        bool
        take(char c) {
            if (peek() != c)
                return false;
            ++p;
            return true;
        }

        bool
        take(std::string_view s) {
            if (!std::string_view(p, end).starts_with(s))
                return false;
            p += s.size();
            return true;
        }

        void
        space() {
            while (p < end && (*p == ' ' || *p == '\t'))
                ++p;
        }

        static bool
        control(unsigned char c) {
            return (c < 32 && c != '\t') || c == 127;
        }

        bool
        quoted(bool value) {
            const auto quote = *p++;
            const bool multi = value && end - p >= 2 && p[0] == quote && p[1] == quote;
            if (multi)
                p += 2;
            while (p != end) {
                const auto c = *p++;
                if (c == quote)
                    return !multi || (take(quote) && take(quote));
                if (c == '\\' && quote == '"') {
                    if (!value)
                        return false;
                    if (std::string_view("\"\\btnfr").find(peek()) == std::string_view::npos)
                        return false;
                    ++p;
                } else if (control(c)) {
                    if (!multi || !(c == '\n' || (c == '\r' && take('\n'))))
                        return false;
                }
            }
            return false;
        }

        std::string_view
        key() {
            const auto start = p;
            while (p < end && bare[static_cast<unsigned char>(*p)])
                ++p;
            if (p != start)
                return {start, p};
            if ((peek() == '"' || peek() == '\'') && quoted(false))
                return {start + 1, p - 1};
            return {};
        }

        std::string_view
        assignment() {
            auto name = key();
            space();
            if (!name.data() || !take('='))
                return {};
            space();
            return name;
        }

        // Longer decimals need a signed range check; let toml++ do it.
        bool
        integer() {
            const auto start = p;
            while (p < end && static_cast<unsigned>(*p - '0') < 10)
                ++p;
            const auto length = p - start;
            return length == 1 || (length > 1 && *start != '0' && length <= 18);
        }

        bool
        scalar() {
            const auto c = peek();
            if (static_cast<unsigned>(c - '0') < 10)
                return integer();
            return tagged_scalar();
        }

        bool
        tagged_scalar() {
            const auto c = peek();
            if (c == '\'' || c == '"')
                return quoted(true);
            if (c == 't')
                return take("true");
            if (c == 'f')
                return take("false");
            return (take('+') || take('-')) && integer();
        }

        bool
        inline_table() {
            Fields fields;
            space();
            if (take('}'))
                return true;
            do {
                space();
                auto k = assignment();
                if (!k.data() || !fields.add(k) || !scalar())
                    return false;
                space();
            } while (take(','));
            return take('}') && fields.finish();
        }

        bool
        value() {
            if (static_cast<unsigned>(peek() - '0') < 10) {
                if (!integer())
                    return false;
            } else if (!(take('{') ? inline_table() : tagged_scalar()))
                return false;
            return take('\n') || finish();
        }

        const char*
        body() {
            if (take("]\n"))
                return p;
            space();
            if (!take(']'))
                return nullptr;
            space();
            const auto* comment = peek() == '#' ? p : nullptr;
            if (!finish())
                return nullptr;
            return comment ? comment : p;
        }

        bool
        finish() {
            space();
            if (take('#'))
                while (p < end && !control(*p))
                    ++p;
            return p == end || take('\n') || (take('\r') && take('\n'));
        }
    };

    Size
    pos(const char* p) const {
        return static_cast<Size>(p - text_.data());
    }

    std::string_view
    name(const Row& row) const {
        return {text_.data() + row.key, row.length};
    }

    // Length-first order keeps numbered or fixed-width catalogs sorted.
    static bool
    before(std::string_view a, std::string_view b) {

        if (a.size() != b.size())
            return a.size() < b.size();
        if (a.size() < 8)
            return a < b;
        // An unsigned big-endian word compares in byte order. The last
        // eight bytes may overlap the already-equal first word.
        auto word = [](const char* q) {
            std::uint64_t x;
            std::memcpy(&x, q, sizeof(x));
            if constexpr (std::endian::native == std::endian::little)
                return std::byteswap(x);
            return x;
        };
        const auto first = word(a.data()), other = word(b.data());
        if (first != other)
            return first < other;
        if (a.size() <= 16)
            return word(a.data() + a.size() - 8) < word(b.data() + b.size() - 8);
        return a.substr(8) < b.substr(8);
    }

    void
    insert(std::string_view key, Size first) {
        entries_.push_back(
            {pos(key.data()), static_cast<Size>(key.size()), first, static_cast<Size>(text_.size())}
        );
    }

#ifdef SYNTWINE_BYTE_RUN
    // Sample complete sections only after their field declarations have
    // been checked. Assignment keys, escapes, delimiters and whitespace
    // stay literal. Root names still pass the ordinary uniqueness check.
    struct Pattern {
        std::string_view sample;
        std::string& lo;
        std::string& hi;
        std::string& text;

        void
        alphanumeric(std::string_view part) {
            const auto start = part.data() - sample.data();
            for (std::size_t i = 0; i < part.size(); ++i) {
                const auto c = part[i];
                if (c >= '0' && c <= '9') {
                    lo[start + i] = '0';
                    hi[start + i] = '9';
                } else if (c >= 'a' && c <= 'z') {
                    lo[start + i] = 'a';
                    hi[start + i] = 'z';
                } else if (c >= 'A' && c <= 'Z') {
                    lo[start + i] = 'A';
                    hi[start + i] = 'Z';
                }
            }
        }

        void
        basic_string(std::string_view field) {
            const auto end = field.find('"', 1);
            if (end == field.npos || field.substr(0, end).contains('\\'))
                return;
            // Printable ASCII excluding quote and escape. TOML also
            // excludes DEL, so retain non-ASCII bytes literally.
            const auto start = field.data() - sample.data();
            for (std::size_t i = 1; i < end; ++i) {
                if (field[i] < 32 || static_cast<unsigned char>(field[i]) > 126)
                    continue;
                lo[start + i] = 32;
                hi[start + i] = 126;
                text[start + i] = static_cast<char>(255);
            }
        }

        void
        value(std::string_view field) {
            if (field.front() == '"')
                return basic_string(field);
            if (field.front() == '+' || field.front() == '-')
                field.remove_prefix(1);
            const auto n = field.find_first_not_of("0123456789");
            const auto digits = field.substr(0, n);
            alphanumeric(digits);
            if (digits.size() > 1)
                lo[digits.data() - sample.data()] = '1';
        }

        bool
        describe(std::string_view key, const char* body) {
            alphanumeric(key);
            Cursor in{body, sample.data() + sample.size()};
            if (in.peek() == '#') {
                if (!in.finish())
                    return false;
                alphanumeric({body, in.p});
            }
            while (in.p != in.end) {
                if (in.take('\n') || in.take("\r\n"))
                    continue;
                if (!in.assignment().data())
                    return false;
                const auto* begin = in.p;
                if (!in.value())
                    return false;
                value({begin, in.p});
            }
            return true;
        }
    };

    struct Sections {
        detail::ByteRun layout;
        std::size_t width = 0, repeated = 0;

        void
        consume(
            TomlCatalog& table,
            Cursor& in,
            const char* start,
            std::string_view key,
            const char* body
        ) {
            while (in.take('\n') || in.take("\r\n")) {}
            const std::string_view sample(start, in.p);
            repeated = width == sample.size() ? repeated + 1 : 1;
            width = sample.size();
            if (repeated < 4 || in.peek() != '[')
                return;
            repeated = 0;
            if (!layout.prepare(sample, [&](auto& lo, auto& hi, auto& text) {
                    return Pattern{sample, lo, hi, text}.describe(key, body);
                }))
                return;
            in.p = layout.consume(in.p, in.end, [&](const char* section) {
                table.entries_.back().last = table.pos(section);
                table.insert(
                    {section + (key.data() - start), key.size()},
                    table.pos(section + (body - start))
                );
            });
        }
    };
#endif

    // Keep sorted input linear. On disorder, sorting both finds duplicates
    // and prepares the same compact index for section lookups.
    static bool
    unique(auto& entries, auto key) {
        auto compare = [&](const auto& a, const auto& b) { return before(key(a), key(b)); };
        auto equal = [&](const auto& a, const auto& b) { return key(a) == key(b); };
        for (std::size_t i = 1; i < entries.size(); ++i) {
            if (compare(entries[i - 1], entries[i]))
                continue;
            std::ranges::sort(entries, compare);
            return std::ranges::adjacent_find(entries, equal) == entries.end();
        }
        return true;
    }

    bool
    scan() {
        entries_.reserve(std::min<std::size_t>(32768u, text_.size() / 20 + 1));
        Fields fields;
        Cursor in{text_.data(), text_.data() + text_.size()};
        bool header = false;
#ifdef SYNTWINE_BYTE_RUN
        Sections sections;
#endif
        while (in.p < in.end) {
            const auto* start = in.p;
            in.space();
            if (in.take('[')) {
                in.space();
                const auto key = in.key();
                const auto* body = in.body();
                if (!key.data() || !body)
                    return false;
                if (header)
                    entries_.back().last = pos(start);
                insert(key, pos(body));
                if (!fields.start(in))
                    return false;
#ifdef SYNTWINE_BYTE_RUN
                sections.consume(*this, in, start, key, body);
#endif
                header = true;
                continue;
            }
            if (bare[static_cast<unsigned char>(in.peek())]
                || in.peek() == '"'
                || in.peek() == '\'') {
                const auto* begin = in.p;
                auto k = in.assignment();
                if (!k.data())
                    return false;
                if (!header)
                    insert(k, 0);
                else if (!fields.add(k, {begin, in.p}))
                    return false;
                if (!in.value())
                    return false;
            } else if (!in.finish())
                return false;
        }
        return fields.finish() && unique(entries_, [this](const Row& row) { return name(row); });
    }

    std::string_view text_;
    std::vector<Row> entries_;
};
} // namespace syntwine
