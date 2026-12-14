#pragma once

#include <libxml/parserInternals.h>

#include <array>
#include <cstddef>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>

namespace syntwine {

// Positive recognizer for XML 1.0 documents with one root, ASCII unqualified
// names, plain character data and quoted attributes. No references, DTDs or
// namespace bindings. The caller checks Unicode separately. A miss always
// runs the full libxml2 parser, even when it looks like a syntax error.
class PlainXml {
    using Byte = unsigned char;

    enum : Byte {
        first = 1,
        name = 2,
        space = 4,
        single_quoted = 8,
        double_quoted = 16,
        text = 32
    };

    static constexpr auto table = [] {
        std::array<Byte, 256> entries{};
        for (unsigned c = 0; c < entries.size(); ++c) {
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_')
                entries[c] |= first | name;
            if ((c >= '0' && c <= '9') || c == '-' || c == '.')
                entries[c] |= name;
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
                entries[c] |= space;
            if ((c < 32 && !(entries[c] & space)) || c == '<' || c == '&')
                continue;
            if (c != '\'')
                entries[c] |= single_quoted;
            if (c != '"')
                entries[c] |= double_quoted;
            // Keep the entire "]]>" production out of character data.
            if (c != ']')
                entries[c] |= text;
        }
        return entries;
    }();

    const char* p;
    const char* end;

    bool
    has(Byte mask) const noexcept {
        return p != end && (table[static_cast<Byte>(*p)] & mask);
    }

    bool
    skip(Byte mask) noexcept {
        auto* start = p;
        while (has(mask))
            ++p;
        return p != start;
    }

    bool
    take(char c) noexcept {
        if (p == end || *p != c)
            return false;
        ++p;
        return true;
    }

    bool
    take(std::string_view literal) noexcept {
        if (!std::string_view(p, end).starts_with(literal))
            return false;
        p += literal.size();
        return true;
    }

    std::string_view
    identifier() noexcept {
        if (!has(first))
            return {};
        const auto* start = p;
        skip(name);
        if (p - start > XML_MAX_NAME_LENGTH)
            return {};
        return {start, p};
    }

    static Byte
    attribute(char quote) noexcept {
        return quote == '\'' ? single_quoted : double_quoted;
    }

    std::optional<std::string_view>
    value() noexcept {
        skip(space);
        if (!take('='))
            return {};
        skip(space);
        if (p == end || (*p != '\'' && *p != '"'))
            return {};
        const auto quote = *p++;
        const auto* start = p;
        skip(attribute(quote));
        const std::string_view result(start, p);
        if (!take(quote))
            return {};
        return result;
    }

    bool
    declaration() noexcept {
        if (!take("<?xml"))
            return true;
        if (!skip(space) || !take("version") || value() != "1.0")
            return false;
        bool separated = skip(space);
        if (separated && take("encoding")) {
            const auto encoding = value();
            if (encoding != "UTF-8" && encoding != "utf-8")
                return false;
            separated = skip(space);
        }
        if (separated && take("standalone")) {
            const auto mode = value();
            if (mode != "yes" && mode != "no")
                return false;
            skip(space);
        }
        return take("?>");
    }

    bool
    attributes() noexcept {
        std::array<std::string_view, 16> seen;
        std::size_t n = 0;
        while (skip(space)) {
            if (p == end || *p == '>' || *p == '/')
                break;
            auto key = identifier();
            if (key.empty() || key == "xmlns" || n == seen.size())
                return false;
            for (std::size_t i = 0; i < n; ++i)
                if (seen[i] == key)
                    return false;
            seen[n++] = key;
            if (!value())
                return false;
        }
        return true;
    }

    // Every literal includes the delimiter of the previous field. Replaying
    // this sequence preserves all names, nesting, quotes and attribute sets;
    // only the bytes authorized by the field's character class may vary.
    struct Field {
        std::string_view literal;
        Byte mask;
    };

    bool
    match(std::span<const Field> fields) noexcept {
        for (const auto& field : fields) {
            if (!take(field.literal))
                return false;
            skip(field.mask);
        }
        return true;
    }

    void
    same_shape(std::string_view element) noexcept {
        std::array<Field, 16> fields;
        std::size_t n = 0;
        std::size_t i = 0;
        while (i < element.size()) {
            auto delimiter = element[i++];
            if (delimiter != '>' && delimiter != '\'' && delimiter != '"')
                continue;
            if (delimiter == '>' && (i == element.size() || element[i] == '<'))
                continue;
            if (n == fields.size() - 1)
                return;
            if (delimiter == '>')
                delimiter = '<';
            const auto stop = element.find(delimiter, i);
            if (stop == element.npos)
                break;
            fields[n++] = {
                element.substr(0, i),
                delimiter == '<' ? Byte(text) : attribute(delimiter)
            };
            element.remove_prefix(stop);
            i = delimiter == '<' ? 0 : 1;
        }
        fields[n++] = {element, 0};

        auto trial = *this;
        while (trial.match({fields.data(), n}))
            p = trial.p;
    }

    void
    siblings(const char* start) noexcept {
        if (end - p < 2 || *p != '<' || p[1] != start[1])
            return;
        // Only a balanced subtree at this very depth can be repeated.
        // Double the already verified span for runs of identical elements.
        const auto* next = p;
        while (take(std::string_view(start, p))) {}
        if (p == next)
            same_shape({start, p});
    }

public:
    explicit PlainXml(std::string_view input)
        : p(input.data()),
          end(p + input.size()) {}

    template <class Emit = std::nullptr_t>
    bool
    scan(Emit emit = nullptr) {
        if (end - p > XML_MAX_TEXT_LENGTH)
            return false;
        std::array<std::string_view, 64> parents;
        std::size_t depth = 0;
        take("\xef\xbb\xbf");
        if (!declaration())
            return false;
        skip(space);
        while (take('<')) {
            const auto* start = p - 1;
            if (take('/')) {
                if (!depth)
                    return false;
                const auto parent = parents[--depth];
                start = parent.data() - 1;
                if (!take(parent))
                    return false;
                skip(space);
                if (!take('>'))
                    return false;
            } else {
                const auto element = identifier();
                if (element.empty() || depth == parents.size() || !attributes())
                    return false;
                if (take('>')) {
                    parents[depth++] = element;
                    start = nullptr;
                } else if (!take("/>"))
                    return false;
            }
            if (!depth) {
                skip(space);
                return p == end;
            }
            if constexpr (std::is_null_pointer_v<Emit>) {
                if (start) {
                    skip(space);
                    siblings(start);
                }
                skip(text);
            } else {
                const auto* from = p;
                skip(text);
                if (p != from)
                    emit(std::string_view(from, p));
            }
        }
        return false;
    }
};

} // namespace syntwine
