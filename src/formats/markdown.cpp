#include "syntwine/detail/formats/markdown.hpp"
#include "syntwine/detail/telemetry/telemetry.hpp"

#include <cmark.h>
#include <parser.h>

#include <algorithm>
#include <bit>
#include <cstdint>
#include <limits>
#include <mutex>
#include <optional>
#include <unordered_map>

#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#endif

namespace syntwine {
namespace {

using Tree = std::unique_ptr<cmark_node, decltype(&cmark_node_free)>;

enum class Projection { blocks, outline, all };

struct Syntax {
    Tree tree{nullptr, cmark_node_free};
    bool complete = true;
};

bool
blank(std::string_view line) {
    return line.find_first_not_of(" \t\r\n") == std::string_view::npos;
}

#if defined(__SSE2__) || defined(_M_X64)
struct LineChunk {
    // The byte after the chunk disambiguates a final CR from the start of CRLF.
    explicit LineChunk(const char* data) {
        const auto bytes = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data));
        const auto next = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + 1));
        auto is = [&](char ch) { return _mm_cmpeq_epi8(bytes, _mm_set1_epi8(ch)); };
        const auto cr = is('\r'), lf = is('\n');
        const auto next_lf = _mm_cmpeq_epi8(next, _mm_set1_epi8('\n'));
        const auto breaks = _mm_or_si128(lf, _mm_andnot_si128(next_lf, cr));
        // A control byte can only admit an extra candidate. The block walk
        // checks the original gap with blank() before it removes anything.
        const auto blanks = _mm_cmpeq_epi8(bytes, _mm_min_epu8(bytes, _mm_set1_epi8(' ')));
        endings = static_cast<unsigned>(_mm_movemask_epi8(breaks));
        spaces = static_cast<unsigned>(_mm_movemask_epi8(blanks));
    }

    unsigned endings, spaces;
};
#endif

struct Lines {
    std::string_view source;
    std::vector<std::size_t> starts;

    explicit Lines(std::string_view source)
        : source(source),
          starts{0} {
        std::size_t p = 0;
#if defined(__SSE2__) || defined(_M_X64)
        for (; source.size() - p > 16; p += 16) {
            auto ends = LineChunk(source.data() + p).endings;
            for (; ends; ends &= ends - 1)
                starts.push_back(p + std::countr_zero(ends) + 1);
        }
#endif
        for (; p < source.size(); ++p) {
            if (source[p] != '\r' && source[p] != '\n')
                continue;
            if (source[p] == '\r' && p + 1 < source.size() && source[p + 1] == '\n')
                ++p;
            starts.push_back(p + 1);
        }
    }

    std::size_t
    at(std::size_t i) const {
        return i < starts.size() ? starts[i] : source.size();
    }

    std::string_view
    line(std::size_t i) const {
        return source.substr(at(i), at(i + 1) - at(i));
    }
};

std::string_view
trim_inline(std::string_view text) {
    auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos)
        return {};
    return text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
}

enum class Walk { tree, blocks };

template <Walk mode = Walk::tree, class Fn>
void
walk(cmark_node* root, Fn fn) {
    std::unique_ptr<cmark_iter, decltype(&cmark_iter_free)> iter(
        cmark_iter_new(root),
        cmark_iter_free
    );
    for (auto event = cmark_iter_next(iter.get()); event != CMARK_EVENT_DONE;
         event = cmark_iter_next(iter.get())) {
        if (event != CMARK_EVENT_ENTER)
            continue;
        auto* node = cmark_iter_get_node(iter.get());
        fn(node);
        if constexpr (mode == Walk::blocks) {
            const auto type = cmark_node_get_type(node);
            if (type == CMARK_NODE_PARAGRAPH || type == CMARK_NODE_HEADING)
                cmark_iter_reset(iter.get(), node, CMARK_EVENT_EXIT);
        }
    }
}

Syntax
complete_tree(std::string_view source) {
    Tree tree(
        cmark_parse_document(source.data(), source.size(), CMARK_OPT_DEFAULT),
        cmark_node_free
    );
    if (!tree)
        throw Error(ErrorCode::parse, "could not parse CommonMark");
    return {std::move(tree)};
}

bool
list_marker(char ch) {
    return ch == '-' || ch == '+' || ch == '*' || (ch >= '0' && ch <= '9');
}

bool
may_span_blank(std::string_view text) {
    if (text.front() != '<')
        return text.starts_with("~~~") || text.starts_with("```");
    // Only HTML block types 1–5 can continue after a blank (CommonMark §4.6).
    return text.size() > 1
           && std::string_view("!?pPsStT").contains(text[1])
           && !(text.starts_with("<!--") && text.find("-->", 4) != std::string_view::npos);
}

// An isolated, flush-left fence with no possible intermediate closer
// contains neither headings nor gaps between top-level blocks.
bool
isolated_fence(const Lines& lines, std::size_t first, std::size_t stop) {
    if (stop - first < 3 || stop == lines.starts.size())
        return false;
    const auto opening = lines.line(first);
    const auto marker = opening.substr(0, 3);
    if ((marker != "```" && marker != "~~~")
        || opening.find(marker.front(), 3) != std::string_view::npos)
        return false;
    const auto closing = lines.line(stop - 2);
    if (!closing.starts_with(marker) || !blank(closing.substr(3)))
        return false;
    const auto body = lines.at(first + 1);
    return !lines.source.substr(body, lines.at(stop - 2) - body).contains(marker);
}

// A single blank followed by an unindented, non-list block resets every
// container except top-level fences and HTML. Keep their possible openers
// and let cmark extend each window until all its containers have closed.
bool
feed_windows(cmark_parser* parser, const Lines& lines, Projection projection) {
    std::size_t first = 0, blanks = 0;
    bool skipped = false, needed = lines.source.starts_with("\xef\xbb\xbf");
    auto flush = [&](std::size_t stop) {
        const auto* last = parser->root->last_child;
        if ((last && (last->flags & CMARK_NODE__OPEN))
            || (needed && !isolated_fence(lines, first, stop))) {
            parser->line_number = static_cast<int>(first);
            auto input = lines.source.substr(lines.at(first), lines.at(stop) - lines.at(first));
            cmark_parser_feed(parser, input.data(), input.size());
        } else {
            skipped = true;
        }
        first = stop;
        needed = false;
    };
    for (std::size_t i = 0; i < lines.starts.size(); ++i) {
        auto text = lines.line(i);
        std::size_t indent = 0;
        while (indent < text.size() && (text[indent] == ' ' || text[indent] == '\t'))
            ++indent;
        text.remove_prefix(indent);
        if (text.empty() || text.front() == '\r' || text.front() == '\n') {
            if (++blanks == 2 && projection == Projection::blocks)
                needed = true;
            continue;
        }
        const auto ch = text.front();
        if (blanks == 1 && !indent && !list_marker(ch) && ch != '>')
            flush(i);
        blanks = 0;
        if (may_span_blank(text))
            needed = true;
        if (projection == Projection::outline
            && (list_marker(ch) || ch == '>' || ch == '#' || ch == '=' || ch == '['))
            needed = true;
    }
    flush(lines.starts.size());
    return skipped;
}

Syntax
project_tree(const Lines& lines, Projection projection) {
    static_assert(CMARK_VERSION == ((31 << 8) | 2));
    std::unique_ptr<cmark_parser, decltype(&cmark_parser_free)> parser(
        cmark_parser_new(CMARK_OPT_DEFAULT),
        cmark_parser_free
    );
    bool pruned = feed_windows(parser.get(), lines, projection);
    // cmark 0.31.2 resolves reference definitions while closing blocks.
    // Only the inline pass reads the remaining length. Leave open blocks
    // to finish normally, and retain every pointer for cmark to release.
    walk(parser->root, [&](cmark_node* node) {
        if (!node->len || (node->flags & CMARK_NODE__OPEN))
            return;
        if (node->type == CMARK_NODE_PARAGRAPH
            || (projection == Projection::blocks && node->type == CMARK_NODE_HEADING)) {
            node->len = 0;
            pruned = true;
        }
    });
    parser->total_size = static_cast<unsigned>(
        std::min<std::size_t>(lines.source.size(), std::numeric_limits<unsigned>::max())
    );
    Tree tree(cmark_parser_finish(parser.get()), cmark_node_free);
    // Paragraph links and heading links spend a common expansion budget.
    // If a remaining inline used it, replay in the original document order.
    if (projection == Projection::outline && pruned && parser->refmap->ref_size) {
        tree.reset();
        parser.reset();
        return complete_tree(lines.source);
    }
    return {std::move(tree), !pruned};
}

using Section = std::pair<std::size_t, std::size_t>;
using SectionIndex = std::unordered_map<std::string, std::vector<Section>>;

struct Parsed {
    explicit Parsed(std::string_view text, Projection projection)
        : primary(
              projection == Projection::all || text.size() < 128
                  ? complete_tree(text)
                  : project_tree(lines(text), projection)
          ) {}

    const Lines&
    lines(std::string_view text) {
        std::call_once(lines_once, [&] { index = std::make_unique<Lines>(text); });
        return *index;
    }

    std::once_flag lines_once, links_once, sections_once;
    std::unique_ptr<Lines> index;
    Syntax primary;
    Tree links{nullptr, cmark_node_free};
    std::unique_ptr<const SectionIndex> sections;
};

class MarkdownValue final : public FormatValue, public std::enable_shared_from_this<MarkdownValue> {
public:
    explicit MarkdownValue(Bytes source)
        : source_(std::move(source)) {}

    Kind
    kind() const noexcept override {
        return Kind::md;
    }

    std::string
    serialize() const override {
        return std::string(source());
    }

    Bytes
    serialize_bytes() const override {
        return source_;
    }

    py::object to_python() const override;

    std::string_view
    source() const {
        return source_.view();
    }

    Section find_section(const std::string& title, std::ptrdiff_t occurrence) const;

    cmark_node*
    tree(Session* session = nullptr, Projection projection = Projection::outline) const {
        auto parse = [&](auto fn) {
            auto* trace = session ? session->trace() : nullptr;
            auto* node = trace ? session->active() : nullptr;
            telemetry::Span span(
                trace,
                "parse.md",
                telemetry::Level::operations,
                node ? node->id : 0,
                node ? std::string_view(node->source_id) : "",
                node ? std::string_view(node->name) : ""
            );
            if (trace)
                span.input_bytes(source_.size());
            return fn(source());
        };
        std::call_once(once_, [&] {
            parsed_ = parse([&](auto text) { return std::make_unique<Parsed>(text, projection); });
        });
        if (projection != Projection::all || parsed_->primary.complete)
            return parsed_->primary.tree.get();
        // Published outlines can be read concurrently. A link query needs
        // paragraph children, so keep its expanded tree separate.
        std::call_once(parsed_->links_once, [&] { parsed_->links = parse(complete_tree).tree; });
        return parsed_->links.get();
    }

    const Lines&
    lines() const {
        (void)tree();
        return parsed_->lines(source());
    }

private:
    Bytes source_;
    mutable std::once_flag once_;
    mutable std::unique_ptr<Parsed> parsed_;
};

using MarkdownPtr = std::shared_ptr<MarkdownValue>;

py::object
MarkdownValue::to_python() const {
    // A Python callback can retain this value beyond the owning evaluation.
    (void)source_.view();
    return py::cast(std::const_pointer_cast<MarkdownValue>(shared_from_this()));
}

const MarkdownValue&
markdown(const Value& value) {
    return static_cast<const MarkdownValue&>(*std::get<std::shared_ptr<const FormatValue>>(value));
}

Value
markdown_value(std::string source) {
    return std::make_shared<MarkdownValue>(Bytes{std::move(source)});
}

Value
parse_markdown(const Bytes& source) {
    py::gil_scoped_release release;
    if (!source.characters())
        throw Error(ErrorCode::decode, "Markdown source must be UTF-8");
    return std::make_shared<MarkdownValue>(source);
}

Value
markdown_from_python(py::handle object) {
    if (py::isinstance<MarkdownValue>(object))
        return py::cast<MarkdownPtr>(object);
    if (py::isinstance<py::str>(object)) {
        auto text = from_python(object, Kind::text);
        return std::make_shared<MarkdownValue>(Bytes{std::get<Utf8>(text)});
    }
    throw Error(ErrorCode::type, "expected MarkdownValue or str");
}

struct MarkdownLeaf {
    py::str source;

    Value
    operator()(Session&) const {
        return markdown_from_python(source);
    }
};

std::string
label(cmark_node* root) {
    std::string text;
    walk(root, [&](cmark_node* node) {
        switch (cmark_node_get_type(node)) {
        case CMARK_NODE_TEXT:
        case CMARK_NODE_CODE:
            text += cmark_node_get_literal(node);
            break;
        case CMARK_NODE_SOFTBREAK:
        case CMARK_NODE_LINEBREAK:
            text += ' ';
            break;
        default:
            break;
        }
    });
    return text;
}

struct Heading {
    cmark_node* node;
    std::string title;
    std::size_t first_line;
    std::size_t section_end;
    int level;
};

std::vector<Heading>
headings(const MarkdownValue& value) {
    std::vector<Heading> result;
    auto tree = value.tree();
    walk<Walk::blocks>(tree, [&](cmark_node* node) {
        if (cmark_node_get_type(node) != CMARK_NODE_HEADING)
            return;
        auto parent = cmark_node_parent(node);
        const auto first = static_cast<std::size_t>(cmark_node_get_start_line(node) - 1);
        const auto end = parent != tree ? static_cast<std::size_t>(cmark_node_get_end_line(parent))
                                        : std::numeric_limits<std::size_t>::max();
        result.push_back({node, label(node), first, end, cmark_node_get_heading_level(node)});
    });

    // Each container has at most six open sections. A sibling's heading
    // closes higher or equal levels without scanning the rest of the source.
    std::unordered_map<cmark_node*, std::vector<Heading*>> open;
    for (auto& heading : result) {
        auto& stack = open[cmark_node_parent(heading.node)];
        while (!stack.empty() && stack.back()->level >= heading.level) {
            stack.back()->section_end = heading.first_line;
            stack.pop_back();
        }
        stack.push_back(&heading);
    }
    return result;
}

Section
MarkdownValue::find_section(const std::string& title, std::ptrdiff_t occurrence) const {
    const auto& lines = this->lines();
    std::call_once(parsed_->sections_once, [&] {
        auto index = std::make_unique<SectionIndex>();
        for (auto& heading : headings(*this))
            (*index)[std::move(heading.title)].emplace_back(
                lines.at(heading.first_line),
                lines.at(heading.section_end)
            );
        parsed_->sections = std::move(index);
    });
    const auto found = parsed_->sections->find(title);
    const auto count = found == parsed_->sections->end() ? 0 : found->second.size();
    if (occurrence < 0)
        occurrence += static_cast<std::ptrdiff_t>(count);
    if (occurrence < 0 || static_cast<std::size_t>(occurrence) >= count)
        throw Error(ErrorCode::operation, "Markdown section not found: " + title);
    return found->second[static_cast<std::size_t>(occurrence)];
}

std::string_view
line_ending(std::string_view line) {
    if (line.ends_with("\r\n"))
        return "\r\n";
    if (line.ends_with("\n"))
        return "\n";
    if (line.ends_with("\r"))
        return "\r";
    return {};
}

std::size_t
column_offset(std::string_view line, int column, bool first_line) {
    // cmark reports byte offsets, excluding the optional initial UTF-8 BOM.
    const auto bom = first_line && line.starts_with("\xef\xbb\xbf") ? 3u : 0u;
    return std::min(line.size(), bom + static_cast<std::size_t>(column - 1));
}

std::size_t
quote_prefix(std::string_view line, std::size_t quotes) {
    std::size_t consumed = 0;
    while (quotes--) {
        const auto marker = line.find_first_not_of(" \t", consumed);
        if (marker == std::string_view::npos || line[marker] != '>')
            break;
        consumed = marker + 1;
    }
    return consumed;
}

struct Edit {
    std::size_t first;
    std::size_t last;
    std::string replacement;
};

std::optional<Edit>
shift_heading(const Heading& heading, const Lines& lines, int level) {
    auto start = heading.first_line;
    const auto first = lines.line(start);
    auto marker = column_offset(first, cmark_node_get_start_column(heading.node), start == 0);
    auto end_line = static_cast<std::size_t>(cmark_node_get_end_line(heading.node) - 1);
    if (start == end_line) {
        auto offset = lines.at(start) + marker;
        return Edit{
            offset,
            offset + static_cast<std::size_t>(heading.level),
            std::string(static_cast<std::size_t>(level), '#')
        };
    }

    // cmark can close a setext range on the following block's first line.
    if (auto next = cmark_node_next(heading.node))
        end_line =
            std::min(end_line, static_cast<std::size_t>(cmark_node_get_start_line(next) - 2));
    if (auto parent = cmark_node_parent(heading.node))
        end_line =
            std::min(end_line, static_cast<std::size_t>(cmark_node_get_end_line(parent) - 1));
    std::size_t quotes = 0;
    for (auto parent = cmark_node_parent(heading.node); parent; parent = cmark_node_parent(parent))
        quotes += cmark_node_get_type(parent) == CMARK_NODE_BLOCK_QUOTE;

    auto rule = heading.level == 1 ? '=' : '-';
    std::size_t mark = 0;
    std::size_t length = 0;
    for (; end_line > start; --end_line) {
        auto line = lines.line(end_line);
        auto content = line.substr(quote_prefix(line, quotes));
        auto candidate = trim_inline(content);
        if (!candidate.empty() && candidate.find_first_not_of(rule) == std::string_view::npos) {
            mark = static_cast<std::size_t>(candidate.data() - line.data());
            length = candidate.size();
            break;
        }
    }
    if (!length)
        return std::nullopt;
    if (level <= 2)
        return Edit{
            lines.at(end_line) + mark,
            lines.at(end_line) + mark + length,
            std::string(length, level == 1 ? '=' : '-')
        };

    // A reference definition can precede a setext title's first inline.
    // Relative inline lines survive cmark consuming those definitions.
    if (first.substr(marker).starts_with('[')) {
        int inline_end = 0;
        walk(heading.node, [&](cmark_node* node) {
            if (node != heading.node)
                inline_end = std::max(inline_end, cmark_node_get_end_line(node));
        });
        if (auto inline_lines = inline_end - static_cast<int>(start);
            inline_lines > 0 && static_cast<std::size_t>(inline_lines) < end_line - start) {
            start = end_line - static_cast<std::size_t>(inline_lines);
            auto line = lines.line(start);
            auto content = trim_inline(line.substr(quote_prefix(line, quotes)));
            if (!content.empty())
                marker = static_cast<std::size_t>(content.data() - line.data());
        }
    }

    // Setext has no syntax for H3–H6. Reuse the inline source, folding the
    // setext-only continuation lines into the single-line ATX construct.
    std::string replacement(static_cast<std::size_t>(level), '#');
    for (auto i = start; i < end_line; ++i) {
        const auto line = lines.line(i);
        auto skip = i == start ? marker : quote_prefix(line, quotes);
        replacement += ' ';
        replacement += trim_inline(line.substr(skip));
    }
    // A trailing hash run in setext is inline text, not a closing marker.
    auto end = replacement.find_last_not_of('#');
    if (end != std::string::npos
        && end + 1 < replacement.size()
        && (replacement[end] == ' ' || replacement[end] == '\t'))
        replacement.insert(end + 1, "\\");
    replacement += line_ending(lines.line(end_line));
    return Edit{lines.at(start) + marker, lines.at(end_line + 1), std::move(replacement)};
}

Bytes
shift_headings(const MarkdownValue& value, int levels) {
    const auto entries = headings(value);
    const auto& lines = value.lines();
    std::string output;
    std::size_t from = 0;
    for (const auto& heading : entries) {
        auto level = std::clamp(heading.level + std::clamp(levels, -5, 5), 1, 6);
        if (level == heading.level)
            continue;
        auto edit = shift_heading(heading, lines, level);
        if (!edit)
            continue;
        if (!from)
            output.reserve(lines.source.size());
        output += lines.source.substr(from, edit->first - from);
        output += edit->replacement;
        from = edit->last;
    }
    if (!from)
        return value.serialize_bytes();
    output += lines.source.substr(from);
    return Bytes(std::move(output));
}

std::optional<Bytes>
block_gap(std::string_view left, std::string_view right) {
    const auto original_right = right;
    auto ending = line_ending(left);
    auto trailing = ending.empty() ? 0 : 1;
    if (!ending.empty() && !line_ending(left.substr(0, left.size() - ending.size())).empty())
        ++trailing;
    while (trailing < 2 && !right.empty()) {
        auto begin = right.starts_with("\r\n")
                         ? 2u
                         : (right.front() == '\r' || right.front() == '\n' ? 1u : 0u);
        if (begin == 0)
            break;
        ++trailing;
        if (ending.empty())
            ending = right.substr(0, begin);
        right.remove_prefix(begin);
    }
    auto missing = 2 - trailing;
    if (ending.empty() || ending == "\r")
        ending = ending == "\r" ? "\r\n" : "\n";
    if (left.back() == '\r' && original_right.front() == '\n')
        missing = std::max(1, missing + 1);
    if (!missing)
        return std::nullopt;
    static const Bytes lf("\n", 1), crlf("\r\n", 2), paragraph("\n\n", 2), pair("\r\n\r\n", 4);
    if (ending == "\n")
        return missing == 1 ? lf : paragraph;
    return missing == 1 ? crlf : pair;
}

void
append_block(std::vector<Bytes>& parts, Bytes block) {
    if (!block.size())
        return;
    if (!parts.empty()) {
        // Two line endings occupy at most four bytes. A CRLF can straddle
        // two fragments, including a separator inserted by the previous edit.
        constexpr std::size_t width = 4;
        std::string tail;
        for (auto i = parts.rbegin(); i != parts.rend() && tail.size() < width; ++i)
            tail.insert(0, i->edge(Edge::suffix, width - tail.size()));
        if (auto gap = block_gap(tail, block.edge(Edge::prefix, width)))
            parts.push_back(std::move(*gap));
    }
    parts.push_back(std::move(block));
}

template <class Fn>
NodePtr
md_node(
    const MD& source,
    std::string name,
    Kind type,
    Fn fn,
    Projection projection = Projection::outline
) {
    auto root = source.node;
    return make_node(
        std::move(name),
        type,
        {root},
        [root, fn = std::move(fn), projection](Session& session) {
            auto value = session.eval(root);
            const auto& md = markdown(value);
            {
                py::gil_scoped_release release;
                (void)md.tree(&session, projection);
            }
            return fn(md);
        }
    );
}

Bytes
operand_text(Session& session, const Value& value) {
    if (auto text = std::get_if<Utf8>(&value))
        return Bytes(*text);
    if (auto fmt = std::get_if<std::shared_ptr<const FormatValue>>(&value);
        fmt && (*fmt)->kind() == Kind::md)
        return (*fmt)->serialize_bytes();
    return Bytes(std::get<Utf8>(parse(Kind::text, session.serialize_bytes(value))));
}

MD
append_content(const MD& source, py::args fragments, bool prepend) {
    std::vector<NodePtr> deps;
    deps.reserve(fragments.size() + 1);
    deps.push_back(source.node);
    bool direct = true;
    for (auto part : fragments) {
        if (!py::isinstance<Source>(part)) {
            direct = false;
            deps = dependencies(fragments);
            deps.insert(deps.begin(), source.node);
            break;
        }
        deps.push_back(py::cast<const Source&>(part).node);
    }
    return MD(make_node(
        prepend ? "md.prepend" : "md.append",
        Kind::md,
        std::move(deps),
        [direct, fragments = py::tuple(fragments), prepend](Session& session) -> Value {
            const auto& operands = session.active()->dependencies;
            auto base = markdown(session.eval(operands.front())).serialize_bytes();
            std::vector<Bytes> parts;
            parts.reserve(1 + 2 * fragments.size());
            if (!prepend)
                append_block(parts, std::move(base));
            for (std::size_t i = 0; i < fragments.size(); ++i) {
                auto value = direct ? session.eval(operands[i + 1]) : session.resolve(fragments[i]);
                append_block(parts, operand_text(session, value));
            }
            if (prepend)
                append_block(parts, std::move(base));
            return std::make_shared<MarkdownValue>(join_bytes(std::move(parts), std::nullopt));
        }
    ));
}

void
append_line(std::vector<Bytes>& parts, Bytes line) {
    if (!line.size())
        return;
    if (!parts.empty()
        && line_ending(parts.back().edge(Edge::suffix, 1)).empty()
        && line_ending(line.edge(Edge::prefix, 1)).empty()) {
        static const Bytes lf("\n", 1);
        parts.push_back(lf);
    }
    parts.push_back(std::move(line));
}

enum class SectionEdit { before, after, replace, remove };

MD
edit_section(
    const MD& source,
    std::string title,
    py::object content,
    std::ptrdiff_t occurrence,
    SectionEdit edit,
    std::string name
) {
    auto deps = dependencies(content);
    auto root = source.node;
    deps.insert(deps.begin(), root);
    return MD(make_node(
        std::move(name),
        Kind::md,
        std::move(deps),
        [root, title = std::move(title), content = std::move(content), occurrence, edit](
            Session& session
        ) {
            auto base = session.eval(root);
            auto& value = markdown(base);
            auto [first, last] = [&] {
                py::gil_scoped_release release;
                (void)value.tree(&session);
                return value.find_section(title, occurrence);
            }();
            if (edit == SectionEdit::before)
                last = first;
            if (edit == SectionEdit::after)
                first = last;

            const auto text = value.serialize_bytes();
            std::vector<Bytes> parts;
            parts.reserve(5);
            if (first)
                parts.push_back(text.slice(0, first));
            auto suffix = text.slice(last, text.size() - last);
            if (edit == SectionEdit::remove) {
                parts.push_back(std::move(suffix));
            } else {
                append_line(parts, operand_text(session, session.resolve(content)));
                append_line(parts, std::move(suffix));
            }
            return std::make_shared<MarkdownValue>(join_bytes(std::move(parts), std::nullopt));
        }
    ));
}

Value
heading_details(const MarkdownValue& value, bool sections) {
    const auto entries = [&] {
        py::gil_scoped_release release;
        return headings(value);
    }();
    py::list result;
    const auto* lines = sections ? &value.lines() : nullptr;
    for (const auto& heading : entries) {
        py::dict entry;
        entry["title"] = heading.title;
        entry["level"] = heading.level;
        entry["line"] = heading.first_line + 1;
        if (sections) {
            const auto first = lines->at(heading.first_line);
            entry["source"] =
                py::str(lines->source.substr(first, lines->at(heading.section_end) - first));
        }
        result.append(std::move(entry));
    }
    return result;
}

Value
link_details(const MarkdownValue& value) {
    py::list result;
    walk(value.tree(nullptr, Projection::all), [&](cmark_node* node) {
        auto type = cmark_node_get_type(node);
        if (type != CMARK_NODE_LINK && type != CMARK_NODE_IMAGE)
            return;
        py::dict link;
        link["label"] = label(node);
        link["url"] = cmark_node_get_url(node);
        link["title"] = cmark_node_get_title(node);
        link["image"] = type == CMARK_NODE_IMAGE;
        result.append(std::move(link));
    });
    return result;
}

#if defined(__SSE2__) || defined(_M_X64)
// Three 16-byte chunks share one pair of carries. A fourth would
// use every bit of the word, losing the carry out of its last byte.
template <unsigned width>
bool
scan_gap(std::string_view& input, unsigned& first, unsigned& second) {
    static_assert(width > 0 && width < 64 && width % 16 == 0);
    while (input.size() > width) {
        std::uint64_t endings = 0, spaces = 0;
        for (unsigned shift = 0; shift < width; shift += 16) {
            const LineChunk chunk(input.data() + shift);
            endings |= std::uint64_t{chunk.endings} << shift;
            spaces |= std::uint64_t{chunk.spaces} << shift;
        }

        // Adding a mark to a run of set bits carries to the next unset
        // bit. Intersecting the sum with the marks drops the first mark
        // in each run. Repeat to find third endings, carrying across chunks.
        const auto once = spaces + endings + first;
        const auto twice = spaces + (once & endings) + second;
        if (twice & once & endings)
            return true;
        first = static_cast<unsigned>(once >> width);
        second = static_cast<unsigned>(twice >> width);
        input.remove_prefix(width);
    }
    return false;
}
#endif

// Removing a line requires three line endings with only spaces and tabs
// in between. This is a rejection filter: only CommonMark can authorize edits.
bool
has_blank_gap(std::string_view input) {
    unsigned first = 0, second = 0;
#if defined(__SSE2__) || defined(_M_X64)
    if (scan_gap<48>(input, first, second) || scan_gap<16>(input, first, second))
        return true;
#endif
    auto endings = first + second;
    bool previous_cr = false;
    for (const char ch : input) {
        if (ch == '\r' || ch == '\n') {
            if (!(previous_cr && ch == '\n') && ++endings >= 3)
                return true;
        } else if (ch != ' ' && ch != '\t') {
            endings = 0;
        }
        previous_cr = ch == '\r';
    }
    return false;
}

std::size_t
fence_width(std::string_view contents, char marker) {
    std::size_t width = 3;
    auto next = contents.find(marker);
    while (next != std::string_view::npos) {
        auto end = next + 1;
        while (end < contents.size() && contents[end] == marker)
            ++end;
        width = std::max(width, end - next + 1);
        next = contents.find(marker, end);
    }
    return width;
}

} // namespace

Bytes
markdown_squish(const Bytes& input) {
    const std::string_view source = input.view();
    if (!has_blank_gap(source))
        return input;
    Lines lines(source);
    auto tree = project_tree(lines, Projection::blocks).tree;
    std::string result;
    std::size_t emitted = 0;

    // Only gaps between independent top-level blocks are candidates. A
    // reference definition may have no AST node; leave any such gap alone.
    for (auto prev = cmark_node_first_child(tree.get()); prev && cmark_node_next(prev);
         prev = cmark_node_next(prev)) {
        const auto next = cmark_node_next(prev);
        const auto start = static_cast<std::size_t>(cmark_node_get_end_line(prev));
        const auto stop = static_cast<std::size_t>(cmark_node_get_start_line(next) - 1);
        if (stop <= start + 1
            || !blank(source.substr(lines.at(start), lines.at(stop) - lines.at(start))))
            continue;
        const auto keep = lines.at(start + 1);
        if (!emitted)
            result.reserve(source.size());
        result += source.substr(emitted, keep - emitted);
        emitted = lines.at(stop);
    }
    if (emitted == 0)
        return input;
    result += source.substr(emitted);
    auto characters = input.characters();
    if (characters)
        *characters -= source.size() - result.size();
    return Bytes{std::move(result), characters};
}

MD
markdown_codeblock(const Source& source, std::string language) {
    auto root = source.node;
    return MD(make_node(
        "md.codeblock",
        Kind::md,
        {root},
        [root, language = std::move(language)](Session& session) {
            if (language.find_first_of("\r\n") != std::string::npos)
                throw Error(ErrorCode::operation, "code block language must be on one line");
            const auto payload = session.serialize_bytes(session.eval(root));
            py::gil_scoped_release release;
            if (!payload.characters())
                throw Error(ErrorCode::decode, "Markdown code block source must be UTF-8");
            const auto contents = payload.view();
            const auto marker = language.find('`') == std::string::npos ? '`' : '~';
            const auto width = fence_width(contents, marker);
            std::string block;
            block.reserve(2 * width + language.size() + contents.size() + 4);
            block.append(width, marker);
            if (language.starts_with(marker))
                block += ' ';
            block.append(language).append("\n").append(contents);
            if (!contents.empty() && line_ending(contents).empty())
                block += '\n';
            block.append(width, marker).append("\n");
            return markdown_value(std::move(block));
        }
    ));
}

py::handle
markdown_literal(const Node& node) {
    const auto* leaf = node.compute.target<MarkdownLeaf>();
    return leaf ? leaf->source.ptr() : nullptr;
}

void
bind_markdown(py::module_& module) {
    py::class_<MarkdownValue, MarkdownPtr>(module, "MarkdownValue")
        .def_property_readonly("source", &MarkdownValue::source)
        .def("__str__", &MarkdownValue::source);
    register_format(Kind::md, parse_markdown, markdown_from_python);

    py::class_<MD, Source>(module, "MD")
        .def(
            py::init([](py::str text) {
                return MD(make_node(
                    "md.literal",
                    Kind::md,
                    {},
                    MarkdownLeaf{std::move(text)},
                    true,
                    {},
                    {},
                    "source.decode"
                ));
            }),
            py::arg("source")
        )
        .def(
            "section",
            [](const MD& self, std::string title, std::ptrdiff_t occurrence) {
                return MD(md_node(
                    self,
                    "md.section",
                    Kind::md,
                    [title = std::move(title), occurrence](const auto& value) {
                        py::gil_scoped_release release;
                        const auto [first, last] = value.find_section(title, occurrence);
                        return std::make_shared<MarkdownValue>(
                            value.serialize_bytes().slice(first, last - first)
                        );
                    }
                ));
            },
            py::arg("heading"),
            py::arg("occurrence") = 0
        )
        .def(
            "sections",
            [](const MD& self) {
                return Source(md_node(self, "md.sections", Kind::any, [](const auto& value) {
                    return heading_details(value, true);
                }));
            }
        )
        .def(
            "headings",
            [](const MD& self) {
                return Source(md_node(self, "md.headings", Kind::any, [](const auto& value) {
                    return heading_details(value, false);
                }));
            }
        )
        .def(
            "shift_headings",
            [](const MD& self, int levels) {
                return MD(md_node(self, "md.shift_headings", Kind::md, [levels](const auto& value) {
                    py::gil_scoped_release release;
                    return std::make_shared<MarkdownValue>(shift_headings(value, levels));
                }));
            },
            py::arg("levels")
        )
        .def(
            "insert_before",
            [](const MD& self, std::string title, py::object content, std::ptrdiff_t occurrence) {
                return edit_section(
                    self,
                    std::move(title),
                    std::move(content),
                    occurrence,
                    SectionEdit::before,
                    "md.insert_before"
                );
            },
            py::arg("heading"),
            py::arg("content"),
            py::arg("occurrence") = 0
        )
        .def(
            "insert_after",
            [](const MD& self, std::string title, py::object content, std::ptrdiff_t occurrence) {
                return edit_section(
                    self,
                    std::move(title),
                    std::move(content),
                    occurrence,
                    SectionEdit::after,
                    "md.insert_after"
                );
            },
            py::arg("heading"),
            py::arg("content"),
            py::arg("occurrence") = 0
        )
        .def(
            "append",
            [](const MD& self, py::args content) {
                return append_content(self, std::move(content), false);
            }
        )
        .def(
            "prepend",
            [](const MD& self, py::args content) {
                return append_content(self, std::move(content), true);
            }
        )
        .def(
            "replace_section",
            [](const MD& self, std::string title, py::object content, std::ptrdiff_t occurrence) {
                return edit_section(
                    self,
                    std::move(title),
                    std::move(content),
                    occurrence,
                    SectionEdit::replace,
                    "md.replace_section"
                );
            },
            py::arg("heading"),
            py::arg("content"),
            py::arg("occurrence") = 0
        )
        .def(
            "remove_section",
            [](const MD& self, std::string title, std::ptrdiff_t occurrence) {
                return edit_section(
                    self,
                    std::move(title),
                    py::none(),
                    occurrence,
                    SectionEdit::remove,
                    "md.remove_section"
                );
            },
            py::arg("heading"),
            py::arg("occurrence") = 0
        )
        .def(
            "links",
            [](const MD& self) {
                return Source(md_node(self, "md.links", Kind::any, link_details, Projection::all));
            }
        )
        .def("render", [](const MD& self) {
            return Text(make_node(
                "md.render",
                Kind::text,
                {self.node},
                [root = self.node](Session& session) -> Value {
                    return Utf8{session.serialize_bytes(session.eval(root))};
                }
            ));
        });
}

} // namespace syntwine
