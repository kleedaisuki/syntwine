#include "syntwine/detail/core/document.hpp"

#include "layout.hpp"
#include "syntwine/detail/bindings/dispatch.hpp"
#include "syntwine/detail/core/budget.hpp"
#include "syntwine/detail/core/document_parts.hpp"
#include "syntwine/detail/formats/markdown.hpp"
#include "syntwine/detail/formats/text.hpp"
#include "syntwine/detail/formats/text_algorithms.hpp"
#include "syntwine/detail/formats/xml.hpp"
#include "syntwine/detail/telemetry/telemetry.hpp"

#include <algorithm>
#include <utility>

namespace syntwine {

std::string minify_valid_json(std::string_view source);

namespace {

using namespace document;

Format
format_of(std::string_view name) {
    if (name == "raw")
        return Format::raw;
    if (name == "text")
        return Format::text;
    if (name == "md" || name == "markdown")
        return Format::md;
    if (name == "xml")
        return Format::xml;
    if (name == "json")
        return Format::json;
    if (name == "toml")
        return Format::toml;
    throw py::value_error("unknown document format: " + std::string(name));
}

Kind
kind_of(Format format) {
    switch (format) {
    case Format::md:
        return Kind::md;
    case Format::xml:
        return Kind::xml;
    case Format::json:
        return Kind::json;
    case Format::toml:
        return Kind::toml;
    case Format::raw:
        return Kind::literal;
    case Format::text:
        return Kind::text;
    }
    std::unreachable();
}

NodePtr
part_node(py::handle part, py::handle source_type = py::type::handle_of<Source>()) {
    if (PyUnicode_CheckExact(part.ptr()))
        return text_source(py::reinterpret_borrow<py::str>(part)).node;
    if (PyBytes_CheckExact(part.ptr()))
        return literal_source(py::reinterpret_borrow<py::bytes>(part)).node;
    if (py::isinstance(part, source_type))
        return part.cast<const Source&>().node;
    if (PyUnicode_Check(part.ptr()))
        return text_source(py::reinterpret_borrow<py::str>(part)).node;
    if (PyBytes_Check(part.ptr()))
        return literal_source(py::reinterpret_borrow<py::bytes>(part)).node;
    throw Error(ErrorCode::type, "document parts and operands must be Source, str, or bytes");
}

// Bulk declarations usually supply one homogeneous run. Learn the native
// layout from the first successful cast; proxies and multiple inheritance
// continue through the public Python protocol.
struct PartReader {
    py::handle source = py::type::handle_of<Source>();
    py::object last;

    NodePtr
    operator()(py::handle part) {
        if (const auto* item = binding::exact<Source>(part.ptr(), last))
            return item->node;
        auto keep = py::reinterpret_borrow<py::object>(part);
        if (!PyObject_TypeCheck(part.ptr(), reinterpret_cast<PyTypeObject*>(source.ptr())))
            return part_node(part, source);
        const auto& item = part.cast<const Source&>();
        auto type = py::type::of(part);
        if (binding::exact<Source>(part.ptr(), type) == &item)
            last = std::move(type);
        return item.node;
    }
};

bool
truth(py::handle object) {
    if (py::isinstance<Source>(object))
        throw Error(ErrorCode::operation, "predicate must return a truth value, not a Source");
    const auto value = PyObject_IsTrue(object.ptr());
    if (value == -1)
        throw py::error_already_set();
    return value != 0;
}

const Layout&
layout(const Document& document) {
    return static_cast<const Layout&>(*document.node->metadata);
}

telemetry::Span
span(
    const Session& session,
    std::string_view name,
    telemetry::Level level = telemetry::Level::operations
) {
    const auto* node = session.active();
    return telemetry::Span(
        session.trace(),
        name,
        level,
        node ? node->id : 0,
        node ? std::string_view(node->source_id) : std::string_view{},
        name
    );
}

std::optional<Bytes>
evaluate_part(Session& session, const NodePtr& part, const std::vector<const PartStep*>& steps) {
    auto value = session.eval(part);
    for (auto* step : steps) {
        auto result = session.call_one(
            step->fn,
            to_python(value),
            step->filter ? "document.filter_parts" : "document.map_parts"
        );
        if (!step->filter)
            value = session.resolve(result);
        else if (!truth(result))
            return std::nullopt;
    }

    if (!session.trace())
        return session.serialize_bytes(value);
    telemetry::Span fragment(
        session.trace(),
        "fragment.serialize",
        telemetry::Level::operations,
        part->id,
        part->source_id,
        "fragment.serialize"
    );
    fragment.input_bytes(size_bytes(value));
    auto payload = session.serialize_bytes(value);
    fragment.output_bytes(payload.size());
    return payload;
}

Bytes
compose(Session& session, const Layout& current) {
    auto stage = span(session, "document.compose", telemetry::Level::stages);
    const auto steps = current.part_steps.ordered();
    session.expect(current.parts->size());
    std::vector<Bytes> fragments;
    fragments.reserve(current.parts->size());
    current.parts->visit([&](const NodePtr& part) {
        if (auto item = evaluate_part(session, part, steps))
            fragments.push_back(std::move(*item));
    });

    auto join = span(session, "parts.join");
    std::optional<Bytes> separator;
    if (fragments.size() > 1) {
        static const Bytes paragraph("\n\n", 2);
        if (current.separator)
            separator = session.serialize_bytes(session.eval(current.separator));
        else if (current.format != Format::raw)
            separator = paragraph;
    }

    auto output = join_bytes(std::move(fragments), std::move(separator));
    join.output_bytes(output.size());
    stage.output_bytes(output.size());
    return output;
}

void
require_utf8(const Bytes& input, ErrorCode code) {
    if (!input.characters())
        throw Error(code, "document content is not valid UTF-8");
}

void
validate_document(Session& session, Format format, const Bytes& bytes) {
    auto validation = span(session, "output.validate", telemetry::Level::stages);
    validation.input_bytes(bytes.size());
    try {
        if (format == Format::raw) {
            validation.output_bytes(bytes.size());
            return;
        }
        if (format == Format::text || format == Format::md) {
            // Every UTF-8 input is a CommonMark document; this need not allocate an AST.
            py::gil_scoped_release release;
            require_utf8(bytes, ErrorCode::serialization);
        } else {
            (void)parse(kind_of(format), bytes);
        }
    } catch (Error& error) {
        if (error.code == ErrorCode::decode || error.code == ErrorCode::parse)
            error.code = ErrorCode::serialization;
        validation.fail(kind_name_for_error(error.code));
        throw;
    }
    validation.output_bytes(bytes.size());
}

Value
build(Session& session) {
    const auto& current = static_cast<const Layout&>(*session.active()->metadata);
    auto output = compose(session, current);
    if (current.posts.length()) {
        auto stage = span(session, "document.post", telemetry::Level::stages);
        stage.input_bytes(output.size());
        for (auto* operation : current.posts.ordered()) {
            auto step = span(session, operation->name);
            step.input_bytes(output.size());
            try {
                output = operation->compute(session, output);
                step.output_bytes(output.size());
            } catch (Error& error) {
                step.fail(kind_name_for_error(error.code));
                session.annotate(error);
                if (!error.dependency_path.empty()
                    && error.dependency_path.back().node_id == session.active()->id)
                    error.dependency_path.back().operation = operation->name;
                throw;
            }
        }
        stage.output_bytes(output.size());
    }
    validate_document(session, current.format, output);
    if (current.budget)
        (void)session.validate_budget(output, *current.budget);
    return output;
}

Document
make_document(std::shared_ptr<const Layout> current) {
    const auto pure = current->pure;
    return Document{make_node("document", Kind::document, {}, build, pure, std::move(current))};
}

Document
create(std::string format, py::handle separator) {
    auto current = std::make_shared<Layout>(format_of(format));
    if (!separator.is_none())
        current->separator = part_node(separator);
    return make_document(std::move(current));
}

Document
with_parts(const Document& doc, DocumentParts parts) {
    auto current = std::make_shared<Layout>(layout(doc));
    current->parts = std::make_shared<const DocumentParts>(std::move(parts));
    return make_document(std::move(current));
}

Document
append_one(const Document& doc, NodePtr part, bool front = false) {
    auto nodes = *layout(doc).parts;
    if (front)
        nodes.push_front(std::move(part));
    else
        nodes.push(std::move(part));
    return with_parts(doc, std::move(nodes));
}

template <class Visit>
Document
append_parts(const Document& doc, bool front, Visit visit) {
    auto nodes = *layout(doc).parts;
    nodes.extend(
        [&](auto add) {
            PartReader read;
            visit([&](py::handle item) { add(read(item)); });
        },
        front
    );
    return with_parts(doc, std::move(nodes));
}

Document
append(const Document& doc, py::iterable parts, bool front = false) {
    if (PyTuple_CheckExact(parts.ptr()) && PyTuple_GET_SIZE(parts.ptr()) == 1)
        return append_one(doc, part_node(PyTuple_GET_ITEM(parts.ptr(), 0)), front);
    return append_parts(doc, front, [&](auto add) {
        if (PyList_CheckExact(parts.ptr())) {
            // A conversion may run Python and resize the list. Re-read its
            // length and storage on every iteration just like list_iterator.
            for (Py_ssize_t i = 0; i < PyList_GET_SIZE(parts.ptr()); ++i)
                add(PyList_GET_ITEM(parts.ptr(), i));
        } else {
            for (auto item : parts)
                add(item);
        }
    });
}

py::ssize_t
part_index(py::ssize_t index, std::size_t size, bool insert) {
    const auto count = static_cast<py::ssize_t>(size);
    if (index < 0)
        index += count;
    if (insert)
        return std::clamp(index, py::ssize_t{0}, count);
    if (index < 0 || index >= count)
        throw py::index_error("document part index out of range");
    return index;
}

Document
insert(const Document& doc, py::ssize_t index, py::handle part) {
    auto parts = *layout(doc).parts;
    const auto position = part_index(index, parts.size(), true);
    parts.insert(static_cast<std::size_t>(position), part_node(part));
    return with_parts(doc, std::move(parts));
}

Document
remove(const Document& doc, py::ssize_t index) {
    auto parts = *layout(doc).parts;
    const auto position = part_index(index, parts.size(), false);
    parts.erase(static_cast<std::size_t>(position));
    return with_parts(doc, std::move(parts));
}

Document
replace_part(const Document& doc, py::ssize_t index, py::handle part) {
    auto parts = *layout(doc).parts;
    const auto position = part_index(index, parts.size(), false);
    parts.replace(static_cast<std::size_t>(position), part_node(part));
    return with_parts(doc, std::move(parts));
}

Document
slice_parts(const Document& doc, py::object start, py::object stop) {
    auto parts = *layout(doc).parts;
    const py::slice bounds(std::move(start), std::move(stop), py::none());
    py::ssize_t begin, end, step, length;
    if (!bounds.compute(static_cast<py::ssize_t>(parts.size()), &begin, &end, &step, &length))
        throw py::error_already_set();
    parts.slice(static_cast<std::size_t>(begin), static_cast<std::size_t>(length));
    return with_parts(doc, std::move(parts));
}

Document
join(const Document& doc, py::handle separator) {
    auto current = std::make_shared<Layout>(layout(doc));
    current->separator = separator.is_none() ? NodePtr{} : part_node(separator);
    return make_document(std::move(current));
}

Document
concat(const Document& doc, const Document& other, py::handle separator) {
    auto current = std::make_shared<Layout>(layout(doc));
    auto parts = *current->parts;
    parts.push(other.node);
    current->parts = std::make_shared<const DocumentParts>(std::move(parts));
    if (!separator.is_none())
        current->separator = part_node(separator);
    return make_document(std::move(current));
}

Document
part_step(const Document& doc, py::object fn, bool filter) {
    if (!PyCallable_Check(fn.ptr()))
        throw Error(ErrorCode::type, "document part callback must be callable");
    auto current = std::make_shared<Layout>(layout(doc));
    current->part_steps.push({std::move(fn), filter});
    current->pure = false;
    return make_document(std::move(current));
}

Document
post(const Document& doc, Post operation) {
    auto current = std::make_shared<Layout>(layout(doc));
    current->pure = current->pure && operation.pure;
    current->posts.push(std::move(operation));
    return make_document(std::move(current));
}

template <class Fn>
Document
native_post(
    const Document& doc,
    std::string name,
    Fn fn,
    Post::Action action = Post::Action::compute
) {
    return post(
        doc,
        Post{
            std::move(name),
            {},
            [fn = std::move(fn)](Session&, const Bytes& input) {
                py::gil_scoped_release release;
                return fn(input);
            },
            true,
            action
        }
    );
}

Bytes
squish_bytes(const Bytes& input, Format format) {
    switch (format) {
    case Format::raw:
        return input;
    case Format::text:
        require_utf8(input, ErrorCode::decode);
        return Bytes{strings::squish(input.view())};
    case Format::md:
        require_utf8(input, ErrorCode::decode);
        return markdown_squish(input);
    case Format::xml:
        return Bytes{xml_squish(input.view(), "markup_only")};
    case Format::json:
        return Bytes{minify_valid_json(input.view())};
    case Format::toml:
        return input;
    }
    std::unreachable();
}

Document
squish(const Document& doc, std::string mode) {
    const auto format = mode == "auto" ? layout(doc).format : format_of(mode);
    return post(doc, Post{"squish", {}, [format](Session& session, const Bytes& input) {
                              // Whitespace removal must not turn invalid JSON into a valid value.
                              if (format == Format::json || format == Format::toml)
                                  (void)parse(kind_of(format), input);
                              const bool distinct =
                                  format == Format::md && session.custom_tokenizer();
                              py::gil_scoped_release release;
                              auto output = squish_bytes(input, format);
                              if (distinct && output.same_storage(input))
                                  return Bytes(std::string(input.view()), input.characters());
                              return output;
                          }});
}

Document
replace(const Document& doc, py::handle old, py::handle replacement, std::ptrdiff_t limit) {
    auto before = part_node(old);
    auto after = part_node(replacement);
    const bool utf8 = layout(doc).format != Format::raw;
    return post(
        doc,
        Post{
            "replace",
            {before, after},
            [before, after, limit, utf8](Session& session, const Bytes& input) {
                const auto from = session.serialize_bytes(session.eval(before));
                const auto to = session.serialize_bytes(session.eval(after));
                py::gil_scoped_release release;
                const auto scalar_boundaries =
                    utf8 && from.size() == 0 && input.characters().has_value();
                return Bytes{
                    strings::replace(input.view(), from.view(), to.view(), limit, scalar_boundaries)
                };
            }
        }
    );
}

Document
wrap(const Document& doc, py::handle prefix, py::handle suffix) {
    auto left = part_node(prefix);
    auto right = part_node(suffix);
    return post(
        doc,
        Post{
            "wrap",
            {left, right},
            [left, right](Session& session, const Bytes& input) {
                const auto before = session.serialize_bytes(session.eval(left));
                const auto after = session.serialize_bytes(session.eval(right));
                return join_bytes({before, input, after}, std::nullopt);
            },
            true,
            Post::Action::wrap
        }
    );
}

Document
ensure(const Document& doc, py::handle edge, Edge side) {
    auto node = part_node(edge);
    return post(
        doc,
        Post{
            side == Edge::prefix ? "ensure_prefix" : "ensure_suffix",
            {node},
            [node, side](Session& session, const Bytes& input) {
                auto value = session.serialize_bytes(session.eval(node));
                py::gil_scoped_release release;
                if (input.matches(side, value))
                    return input;
                return side == Edge::prefix ? join_bytes({value, input}, std::nullopt)
                                            : join_bytes({input, value}, std::nullopt);
            },
            true,
            side == Edge::prefix ? Post::Action::prefix : Post::Action::suffix
        }
    );
}

Document
pipe(const Document& doc, Operation operation, py::tuple args, py::dict kwargs) {
    std::vector<NodePtr> deps;
    auto arguments = Arguments::capture(args, kwargs, deps);
    auto name = operation.name;
    const auto pure = operation.pure;
    return post(
        doc,
        Post{
            std::move(name),
            std::move(deps),
            [operation = std::move(operation),
             arguments = std::move(arguments)](Session& session, const Bytes& input) {
                auto output = invoke_operation(session, operation, Value{input}, arguments);
                if (auto* bytes = std::get_if<Bytes>(&output))
                    return std::move(*bytes);
                throw Error(ErrorCode::operation, "Document.pipe must return bytes");
            },
            pure
        }
    );
}

Document
observe(const Document& doc, py::object fn, std::optional<std::string> message) {
    if (!PyCallable_Check(fn.ptr()))
        throw Error(ErrorCode::type, "document callback must be callable");
    const auto name = message ? "require" : "tap";
    return post(
        doc,
        Post{
            name,
            {},
            [fn = std::move(fn),
             message = std::move(message),
             name](Session& session, const Bytes& input) {
                auto result = session.call_one(fn, input.to_bytes(), name);
                if (message && !truth(result))
                    throw Error(ErrorCode::operation, *message);
                return input;
            },
            false
        }
    );
}

Document
budget(const Document& doc, Budget constraints) {
    auto current = std::make_shared<Layout>(layout(doc));
    if (!current->budget) {
        current->budget = constraints;
        return make_document(std::move(current));
    }
    auto tighten = [](auto& old, const auto& next) {
        if (next && (!old || *next < *old))
            old = next;
    };
    tighten(current->budget->bytes, constraints.bytes);
    tighten(current->budget->characters, constraints.characters);
    tighten(current->budget->tokens, constraints.tokens);
    return make_document(std::move(current));
}

Document
strip(const Document& doc) {
    const bool utf8 = layout(doc).format != Format::raw;
    return native_post(
        doc,
        "strip",
        [utf8](const Bytes& input) {
            if (utf8)
                require_utf8(input, ErrorCode::decode);
            return Bytes{std::string(strings::strip(input.view(), strings::Side::both, utf8))};
        },
        Post::Action::strip
    );
}

struct EmptyDocument : binding::Builder<Document> {
    PyObject*
    invoke(PyObject* const* args, Py_ssize_t n, PyObject* names) const {
        if (n != 1 || names || !fresh(args[0]))
            return nullptr;
        initialize(args[0], create("text", py::none()));
        return Py_NewRef(Py_None);
    }
};

struct Trim : binding::Builder<Document> {
    PyObject*
    invoke(PyObject* const* args, Py_ssize_t n, PyObject* names) const {
        if (n != 1 || names)
            return nullptr;
        const auto* doc = binding::exact<Document>(args[0], cls);
        return doc ? box(strip(*doc)) : nullptr;
    }
};

template <bool single>
struct Append : binding::Builder<Document> {
    py::handle text = type<Text>();

    PyObject*
    invoke(PyObject* const* args, Py_ssize_t n, PyObject* names) const {
        if (!n || names || (single && n != 2))
            return nullptr;
        const auto* doc = binding::exact<Document>(args[0], cls);
        if (!doc)
            return nullptr;
        if (n == 2) {
            const auto* item = binding::exact<Text>(args[1], text);
            return box(append_one(*doc, item ? item->node : part_node(args[1])));
        }
        return box(append_parts(*doc, false, [&](auto add) {
            for (Py_ssize_t i = 1; i < n; ++i)
                add(args[i]);
        }));
    }
};

} // namespace

void
bind_document(py::module_& module) {
    using namespace py::literals;
    py::class_<Document, Source>(module, "Document")
        .def(py::init(&create), "format"_a = "text", "separator"_a = py::none())
        .def("append", [](const Document& doc, py::args parts) { return append(doc, parts); })
        .def(
            "extend",
            [](const Document& doc, py::iterable parts) { return append(doc, parts); },
            "parts"_a
        )
        .def(
            "prepend",
            [](const Document& doc, py::args parts) { return append(doc, parts, true); }
        )
        .def("insert", &insert, "index"_a, "part"_a)
        .def("remove", &remove, "index"_a)
        .def("replace_part", &replace_part, "index"_a, "part"_a)
        .def("slice_parts", &slice_parts, "start"_a = py::none(), "stop"_a = py::none())
        .def("concat", &concat, "other"_a, "separator"_a = py::none())
        .def("join", &join, "separator"_a = py::none())
        .def(
            "map_parts",
            [](const Document& doc, py::object fn) { return part_step(doc, std::move(fn), false); },
            "fn"_a
        )
        .def(
            "filter_parts",
            [](const Document& doc, py::object pred) {
                return part_step(doc, std::move(pred), true);
            },
            "pred"_a
        )
        .def(
            "__add__",
            [](const Document& doc, py::handle part) { return append_one(doc, part_node(part)); },
            py::is_operator()
        )
        .def("squish", &squish, "mode"_a = "auto")
        .def("replace", &replace, "old"_a, "new"_a, "count"_a = -1)
        .def("strip", strip)
        .def(
            "indent",
            [](const Document& doc, std::size_t spaces) {
                const bool utf8 = layout(doc).format != Format::raw;
                return native_post(doc, "indent", [spaces, utf8](const Bytes& input) {
                    if (utf8)
                        require_utf8(input, ErrorCode::decode);
                    return Bytes{strings::indent(input.view(), spaces, utf8)};
                });
            },
            "n"_a
        )
        .def(
            "dedent",
            [](const Document& doc) {
                const bool utf8 = layout(doc).format != Format::raw;
                return native_post(doc, "dedent", [utf8](const Bytes& input) {
                    return Bytes{strings::dedent(input.view(), utf8)};
                });
            }
        )
        .def(
            "normalize_newlines",
            [](const Document& doc, std::string style) {
                const auto newline = strings::newline_for(style);
                return native_post(doc, "newline.normalize", [newline](const Bytes& input) {
                    return Bytes{strings::normalize_newlines(input.view(), newline)};
                });
            },
            "style"_a = "lf"
        )
        .def("wrap", &wrap, "prefix"_a, "suffix"_a)
        .def(
            "ensure_prefix",
            [](const Document& doc, py::handle prefix) {
                return ensure(doc, prefix, Edge::prefix);
            },
            "prefix"_a
        )
        .def(
            "ensure_suffix",
            [](const Document& doc, py::handle suffix) {
                return ensure(doc, suffix, Edge::suffix);
            },
            "suffix"_a
        )
        .def(
            "pipe",
            [](const Document& doc, py::handle callable, py::args args, py::kwargs kwargs) {
                return pipe(
                    doc,
                    resolve_operation(Kind::document, callable),
                    std::move(args),
                    std::move(kwargs)
                );
            },
            "op"_a
        )
        .def(
            "op",
            [](const Document& doc, py::str name, py::args args, py::kwargs kwargs) {
                return pipe(
                    doc,
                    resolve_operation(Kind::document, name),
                    std::move(args),
                    std::move(kwargs)
                );
            },
            "name"_a
        )
        .def(
            "__getattr__",
            [](const Document& doc, py::str name) {
                const auto key = name.cast<std::string>();
                if (key.starts_with('_') || key.contains(':'))
                    throw py::attribute_error(key);
                auto operation = resolve_operation(Kind::document, name);
                return py::cpp_function(
                    [doc, operation = std::move(operation)](py::args args, py::kwargs kwargs) {
                        return pipe(doc, operation, std::move(args), std::move(kwargs));
                    }
                );
            }
        )
        .def(
            "require",
            [](const Document& doc, py::object predicate, std::string message) {
                return observe(doc, std::move(predicate), std::move(message));
            },
            "predicate"_a,
            "message"_a = "requirement failed"
        )
        .def(
            "tap",
            [](const Document& doc, py::object fn) {
                return observe(doc, std::move(fn), std::nullopt);
            },
            "fn"_a
        )
        .def("budget", &budget, "budget"_a);

    auto doc = module.attr("Document");
    binding::install<EmptyDocument>(doc, "__init__");
    binding::install<Append<false>>(doc, "append");
    binding::install<Append<true>>(doc, "__add__");
    binding::install<Trim>(doc, "strip");

    register_wrapper(Kind::document, [](NodePtr node) {
        return py::cast(Document{std::move(node)});
    });
}

} // namespace syntwine
