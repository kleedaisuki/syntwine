#include "syntwine/detail/core/program.hpp"

#include "layout.hpp"
#include "syntwine/detail/formats/markdown.hpp"
#include "syntwine/detail/formats/text.hpp"
#include "syntwine/detail/formats/text_algorithms.hpp"
#include "syntwine/detail/platform/pages.hpp"
#include "syntwine/detail/platform/parallel.hpp"

#include <algorithm>
#include <cstring>

namespace syntwine {
namespace {
using namespace document;

std::size_t
trim(std::span<std::string_view> spans, bool utf8) {
    std::size_t removed = 0;
    for (auto& part : spans) {
        const auto trimmed = strings::strip(part, strings::Side::left, utf8);
        removed += strings::count(part.substr(0, part.size() - trimmed.size()));
        part = trimmed;
        if (!part.empty())
            break;
    }
    for (auto it = spans.rbegin(); it != spans.rend(); ++it) {
        const auto trimmed = strings::strip(*it, strings::Side::right, utf8);
        removed += strings::count(it->substr(trimmed.size()));
        *it = trimmed;
        if (!it->empty())
            break;
    }
    return removed;
}

bool
matches(std::span<const std::string_view> spans, std::string_view expected, bool front) {
    while (!spans.empty() && !expected.empty()) {
        const auto part = front ? spans.front() : spans.back();
        const auto n = std::min(part.size(), expected.size());
        if (front) {
            if (!part.starts_with(expected.substr(0, n)))
                return false;
            expected.remove_prefix(n);
            spans = spans.subspan(1);
        } else {
            if (!part.ends_with(expected.substr(expected.size() - n)))
                return false;
            expected.remove_suffix(n);
            spans = spans.first(spans.size() - 1);
        }
    }
    return expected.empty();
}

struct Lowering {
    Program& code;

    bool
    emit(const Node& node, std::vector<std::string_view>& spans, std::size_t depth) {
        auto count = literal(node, spans, depth > 1);
        if (!count)
            return false;
        code.characters += *count;
        // The only non-leaf instruction here is a format of a direct Text.
        // Counting uses instead of distinct nodes is a conservative bound.
        const auto cost = 1 + node.dependencies.size();
        code.depth = std::max(code.depth, depth + cost - 1);
        code.visits += cost;
        return code.visits <= BuildOptions{}.max_nodes && spans.size() <= BuildOptions{}.max_nodes;
    }

    std::optional<std::size_t>
    literal(const Node& node, std::vector<std::string_view>& spans, bool joined) {
        if (node.kind != Kind::md || !joined)
            return emit_literal(node, code, spans, joined);
        auto value = markdown_literal(node);
        if (!value || !PyUnicode_CheckExact(value.ptr()))
            return {};
        spans.push_back(python_utf8(value));
        return PyUnicode_GET_LENGTH(value.ptr());
    }

    struct Visit {
        const Node* node;
        std::size_t depth;
    };

    struct Finish {
        const Layout* doc;
        std::size_t first, depth;
    };

    struct Paragraph {};

    using Task = std::variant<Visit, Finish, Paragraph>;
    std::vector<Task> work = {};

    bool
    enqueue(const Layout& doc, std::size_t depth) {
        if (doc.part_steps.length()
            || doc.posts.length() > 32
            || (doc.format != Format::raw
                && doc.format != Format::text
                && doc.format != Format::md))
            return false;
        const auto size = doc.parts->size();
        if (depth > 256
            || size > BuildOptions{}.max_nodes
            || work.size() > BuildOptions{}.max_nodes)
            return false;
        if (depth > 1 && doc.budget)
            return false;
        code.depth = std::max(code.depth, depth);
        if (++code.visits > BuildOptions{}.max_nodes)
            return false;
        if (doc.posts.length())
            work.emplace_back(Finish{&doc, code.spans.size(), depth + 1});
        const auto first = work.size();
        const bool gaps = doc.separator || doc.format != Format::raw;
        doc.parts->visit([&](const NodePtr& part) {
            if (gaps && work.size() != first) {
                if (doc.separator)
                    work.emplace_back(Visit{doc.separator.get(), depth + 1});
                else
                    work.emplace_back(Paragraph{});
            }
            work.emplace_back(Visit{part.get(), depth + 1});
        });
        std::reverse(work.begin() + first, work.end());
        return true;
    }

    bool
    edit(const Finish& current, const Post& post) {
        using Action = Post::Action;
        auto& spans = code.spans;
        const auto body = std::span(spans).subspan(current.first);
        if (post.action == Action::compute)
            return false;
        if (post.action == Action::strip) {
            code.characters -= trim(body, current.doc->format != Format::raw);
            return true;
        }
        std::vector<std::string_view> edge;
        const auto before = code.characters;
        if (!emit(*post.dependencies.front(), edge, current.depth))
            return false;
        const bool front = post.action != Action::suffix;
        if (post.action == Action::wrap) {
            if (!emit(*post.dependencies.back(), spans, current.depth))
                return false;
        } else if (edge.size() > 1) {
            return false;
        } else if (edge.empty() || matches(body, edge.front(), front)) {
            code.characters = before;
            return true;
        }
        spans.insert(front ? spans.begin() + current.first : spans.end(), edge.begin(), edge.end());
        return true;
    }

    bool
    step(const Task& task) {
        if (const auto* visit = std::get_if<Visit>(&task)) {
            const auto& node = *visit->node;
            if (const auto* doc = dynamic_cast<const Layout*>(node.metadata.get()))
                return enqueue(*doc, visit->depth);
            return emit(node, code.spans, visit->depth);
        }
        if (const auto* finish = std::get_if<Finish>(&task)) {
            for (const auto* post : finish->doc->posts.ordered())
                if (!edit(*finish, *post))
                    return false;
        } else {
            code.spans.emplace_back("\n\n");
            code.characters += 2;
        }
        return true;
    }

    bool
    compose(const Layout& doc) {
        const auto size = doc.parts->size();
        if (size > BuildOptions{}.max_nodes)
            return false;
        work.reserve(size * 2 + 1);
        if (!enqueue(doc, 1))
            return false;
        code.spans.reserve(size * 2);
        while (!work.empty()) {
            auto task = work.back();
            work.pop_back();
            if (!step(task))
                return false;
        }
        return true;
    }

    bool
    compile(const Node& root) {
        const auto* doc = dynamic_cast<const Layout*>(root.metadata.get());
        if (doc ? !compose(*doc) : !emit(root, code.spans, 1))
            return false;
        // The general evaluator owns deep stack limits, including Windows'
        // lower unwinding ceiling, and preserves single-buffer aliases.
        if (code.depth > 256)
            return false;
        std::erase(code.spans, std::string_view{});
        for (const auto part : code.spans) {
            if (part.size() > std::string{}.max_size() - code.bytes)
                return false;
            code.bytes += part.size();
        }
        if (code.bytes >= 16384 && code.spans.size() == 1)
            return false;
        if (code.bytes >= (2u << 20)) {
            code.offsets.reserve(code.spans.size() + 1);
            code.offsets.push_back(0);
            for (const auto part : code.spans)
                code.offsets.push_back(code.offsets.back() + part.size());
        }
        return !doc || !doc->budget || code.fits(*doc->budget);
    }
};

Py_NO_INLINE void
pack(const Program& code, char* out) {
    py::gil_scoped_release release;
    const auto cold = detail::cold_pages({out, code.bytes});
    const auto lanes =
        !cold && !code.offsets.empty() && detail::pool_ready() ? detail::parallelism() : 1u;
    if (lanes < 2) {
        for (const auto span : code.spans) {
            std::memcpy(out, span.data(), span.size());
            out += span.size();
        }
        return;
    }

    // Reuse a resident pool only. Split by output position, not source
    // count: one large operand can dominate a document of short fragments.
    const auto n = lanes * 2;
    const auto size = code.bytes / n;
    detail::parallel_for(n, [&](unsigned i) {
        auto pos = i * size;
        const auto end = i + 1 == n ? code.bytes : pos + size;
        auto index = std::upper_bound(code.offsets.begin(), code.offsets.end(), pos)
                     - code.offsets.begin()
                     - 1;
        while (pos < end) {
            const auto used = std::min(code.offsets[index + 1], end) - pos;
            const auto skip = pos - code.offsets[index];
            std::memcpy(out + pos, code.spans[index].data() + skip, used);
            ++index;
            pos += used;
        }
    });
}

} // namespace

const Program&
lower(const Node& root, bool counting) {
    // Called with the GIL, at the terminal only. An unsuccessful lowering is
    // also a property of the declaration, never an error or failed build.
    static const auto general = std::make_shared<const Program>();
    // Let the counting kernel see the original scalars. Asking CPython for
    // a span here would encode them once before the native transcoder runs.
    // A later plain delivery is still eligible for a copy program.
    if (counting && wide_text_input(root))
        return *general;
    auto code = std::make_shared<Program>();
    try {
        if (Lowering{*code}.compile(root)) {
            root.program = std::move(code);
            return *root.program;
        }
    } catch (const std::exception&) {
        // The graph interpreter attaches the original exception, failing
        // node, operation and dependency path, in evaluation order.
    }
    root.program = general;
    return *general;
}

py::bytes
LinearSession::run() const {
    auto bytes = py::reinterpret_steal<py::bytes>(
        PyBytes_FromStringAndSize(nullptr, static_cast<Py_ssize_t>(code_.bytes))
    );
    if (!bytes)
        throw py::error_already_set();
    auto* out = PyBytes_AS_STRING(bytes.ptr());
    if (code_.bytes >= 16384) {
        pack(code_, out);
        return bytes;
    }
    for (const auto span : code_.spans) {
        const auto n = span.size();
        if (n == 1)
            *out = span.front();
        else if (n == 2)
            std::memcpy(out, span.data(), 2);
        else if (n == 3)
            std::memcpy(out, span.data(), 3);
        else if (n <= 8) {
            std::memcpy(out, span.data(), 4);
            std::memcpy(out + n - 4, span.data() + n - 4, 4);
        } else if (n <= 16) {
            std::memcpy(out, span.data(), 8);
            std::memcpy(out + n - 8, span.data() + n - 8, 8);
        } else {
            std::memcpy(out, span.data(), n);
        }
        out += n;
    }
    return bytes;
}

} // namespace syntwine
