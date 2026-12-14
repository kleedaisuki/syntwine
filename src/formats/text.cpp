#include "syntwine/detail/formats/text.hpp"

#include "syntwine/detail/bindings/dispatch.hpp"
#include "syntwine/detail/core/program.hpp"
#include "syntwine/detail/formats/text_algorithms.hpp"

#include <array>
#include <utility>

namespace syntwine {
namespace {

template <class Buffer>
constexpr Kind string_kind = std::is_same_v<Buffer, Utf8> ? Kind::text : Kind::literal;

template <class Buffer>
const Buffer&
get_buffer(const Value& value) {
    if (const auto* buffer = std::get_if<Buffer>(&value))
        return *buffer;
    throw Error(ErrorCode::type, "expected " + std::string(kind_name(string_kind<Buffer>)));
}

template <class Buffer>
std::string_view
get_string(const Value& value) {
    return get_buffer<Buffer>(value).view();
}

template <class Buffer>
class Operand {
public:
    explicit Operand(py::handle object) {
        if (py::isinstance<Source>(object)) {
            node_ = object.cast<const Source&>().node;
        } else if constexpr (std::is_same_v<Buffer, Utf8>) {
            if (!PyUnicode_Check(object.ptr()))
                throw Error(ErrorCode::type, "expected Text or str");
            constant_ = py::reinterpret_borrow<py::object>(object);
        } else {
            if (!PyBytes_Check(object.ptr()))
                throw Error(ErrorCode::type, "expected Literal or bytes");
            constant_ = Bytes{object.cast<std::string>()};
        }
    }

    Buffer
    get(Session& session) const {
        if (!node_) {
            if constexpr (std::is_same_v<Buffer, Bytes>)
                return *constant_;
            else
                return checked(from_python(constant_, string_kind<Buffer>));
        }
        return checked(session.eval(node_));
    }

    void
    add_dependency(std::vector<NodePtr>& deps) const {
        if (node_)
            deps.push_back(node_);
    }

private:
    static Buffer
    checked(Value value) {
        get_buffer<Buffer>(value);
        return std::get<Buffer>(std::move(value));
    }

    std::conditional_t<std::is_same_v<Buffer, Bytes>, std::optional<Buffer>, py::object> constant_;
    NodePtr node_;
};

template <class Output, class Input, class Fn>
Output
transform(const Input& source, std::string name, Kind kind, Fn fn, std::vector<NodePtr> deps = {}) {
    using Buffer = std::conditional_t<std::is_same_v<Input, Text>, Utf8, Bytes>;
    deps.insert(deps.begin(), source.node);
    return Output{make_node(
        std::move(name),
        kind,
        std::move(deps),
        [input = source.node, fn = std::move(fn)](Session& session) {
            auto value = session.eval(input);
            return fn(session, get_string<Buffer>(value));
        }
    )};
}

template <class Output, class Input, class Fn>
Output
native(const Input& input, std::string name, Kind kind, Fn fn) {
    return transform<Output>(
        input,
        std::move(name),
        kind,
        [fn = std::move(fn)](Session&, std::string_view data) -> Value {
            py::gil_scoped_release release;
            return fn(data);
        }
    );
}

template <class Input, class Buffer>
Input
concatenate(const Input& source, py::iterable parts, bool join) {
    std::vector<Operand<Buffer>> operands;
    std::vector<NodePtr> deps{source.node};
    for (const auto item : parts) {
        operands.emplace_back(item);
        operands.back().add_dependency(deps);
    }
    return Input{make_node(
        join ? "text.join" : "concat",
        string_kind<Buffer>,
        std::move(deps),
        [root = source.node, operands = std::move(operands), join](Session& session) -> Value {
            const auto input = Bytes(get_buffer<Buffer>(session.eval(root)));
            std::vector<Bytes> values;
            values.reserve(operands.size() + !join);
            if (!join)
                values.push_back(input);
            for (const auto& operand : operands)
                values.emplace_back(operand.get(session));
            if (values.size() == 1 && session.custom_tokenizer())
                return Buffer(std::string(values.front().view()));
            return Buffer(
                join_bytes(std::move(values), join ? std::optional(input) : std::nullopt)
            );
        }
    )};
}

template <class Input, class Buffer>
Input
select_slice(const Input& source, py::object start, py::object stop, py::object step) {
    return transform<Input>(
        source,
        "slice",
        string_kind<Buffer>,
        [slice = py::slice(std::move(start), std::move(stop), std::move(step))](
            Session&,
            std::string_view data
        ) -> Value {
            constexpr bool utf8 = std::is_same_v<Buffer, Utf8>;
            std::size_t size;
            {
                py::gil_scoped_release release;
                size = utf8 ? strings::count(data) : data.size();
            }
            py::ssize_t begin, end, stride, length;
            if (!slice.compute(static_cast<py::ssize_t>(size), &begin, &end, &stride, &length))
                throw py::error_already_set();
            py::gil_scoped_release release;
            return Buffer{strings::slice(
                data,
                size != data.size(),
                begin,
                stride,
                static_cast<std::size_t>(length)
            )};
        }
    );
}

template <class Input, class Buffer>
Input
substitute(const Input& source, py::handle old, py::handle replacement, std::ptrdiff_t limit) {
    Operand<Buffer> from(old), to(replacement);
    std::vector<NodePtr> deps;
    from.add_dependency(deps);
    to.add_dependency(deps);
    return transform<Input>(
        source,
        "replace",
        string_kind<Buffer>,
        [from = std::move(from),
         to = std::move(to),
         limit](Session& session, std::string_view data) -> Value {
            auto before = from.get(session);
            auto after = to.get(session);
            py::gil_scoped_release release;
            return Buffer{strings::replace(
                data,
                before.view(),
                after.view(),
                limit,
                std::is_same_v<Buffer, Utf8>
            )};
        },
        std::move(deps)
    );
}

Source
boundary(const Literal& source, py::handle argument, Edge side) {
    Operand<Bytes> operand(argument);
    std::vector<NodePtr> deps{source.node};
    operand.add_dependency(deps);
    return Source{make_node(
        side == Edge::prefix ? "literal.starts_with" : "literal.ends_with",
        Kind::any,
        std::move(deps),
        [root = source.node, operand = std::move(operand), side](Session& session) -> Value {
            auto input = get_buffer<Bytes>(session.eval(root));
            auto other = operand.get(session);
            return py::bool_(input.matches(side, other));
        }
    )};
}

Text
strip(const Text& source, py::handle chars, strings::Side side) {
    std::optional<Operand<Utf8>> operand;
    std::vector<NodePtr> deps;
    if (!chars.is_none()) {
        operand.emplace(chars);
        operand->add_dependency(deps);
    }
    const auto name = side == strings::Side::left    ? "text.lstrip"
                      : side == strings::Side::right ? "text.rstrip"
                                                     : "text.strip";
    return transform<Text>(
        source,
        name,
        Kind::text,
        [operand = std::move(operand), side](Session& session, std::string_view data) -> Value {
            auto value = operand ? std::optional(operand->get(session)) : std::nullopt;
            auto set = value ? value->view() : std::string_view{};
            py::gil_scoped_release release;
            return Utf8{std::string(strings::strip(data, side, true, value ? &set : nullptr))};
        },
        std::move(deps)
    );
}

Source
split(const Text& source, py::handle separator, std::ptrdiff_t limit) {
    std::optional<Operand<Utf8>> operand;
    std::vector<NodePtr> deps;
    if (!separator.is_none()) {
        operand.emplace(separator);
        operand->add_dependency(deps);
    }
    return transform<Source>(
        source,
        "text.split",
        Kind::any,
        [operand = std::move(operand), limit](Session& session, std::string_view data) -> Value {
            auto value = operand ? std::optional(operand->get(session)) : std::nullopt;
            auto delimiter = value ? value->view() : std::string_view{};
            std::vector<std::string> parts;
            {
                py::gil_scoped_release release;
                parts = strings::split(data, value ? &delimiter : nullptr, limit);
            }
            py::list result(parts.size());
            for (std::size_t i = 0; i < parts.size(); ++i)
                result[i] = py::str(parts[i]);
            return result;
        },
        std::move(deps)
    );
}

bool
decimal(std::string_view word) {
    if (word.empty())
        return false;
    bool ascii = true;
    for (auto character : word) {
        if (static_cast<unsigned char>(character) >= 0x80)
            ascii = false;
        else if (character < '0' || character > '9')
            return false;
    }
    // CPython's formatting syntax also accepts non-ASCII decimal digits.
    return ascii || py::str(word).attr("isdecimal")().cast<bool>();
}

py::object
require_object(PyObject* object) {
    if (!object)
        throw py::error_already_set();
    return py::reinterpret_steal<py::object>(object);
}

py::object
decimal_object(std::string_view word) {
    auto text = py::str(word);
    return require_object(PyLong_FromUnicodeObject(text.ptr(), 10));
}

struct Formatter {
    const py::tuple& args;
    const py::dict& kwargs;
    std::size_t next_auto = 0;
    enum class IndexMode { unused, automatic, manual };
    IndexMode index_mode = IndexMode::unused;

    py::object
    head(std::string_view name) {
        if (name.empty()) {
            if (index_mode == IndexMode::manual)
                throw Error(
                    ErrorCode::operation,
                    "cannot switch from manual to automatic field numbering"
                );
            index_mode = IndexMode::automatic;
            if (next_auto >= args.size())
                throw py::index_error("replacement index out of range");
            return args[next_auto++];
        }
        if (!decimal(name))
            return kwargs[py::str(name)];

        if (index_mode == IndexMode::automatic)
            throw Error(
                ErrorCode::operation,
                "cannot switch from automatic to manual field numbering"
            );
        index_mode = IndexMode::manual;
        const auto index = decimal_object(name).cast<std::size_t>();
        if (index >= args.size())
            throw py::index_error("replacement index out of range");
        return args[index];
    }

    py::object
    field(std::string_view name) {
        const auto root_end = name.find_first_of(".[");
        auto value = head(name.substr(0, root_end));
        if (root_end == std::string_view::npos)
            return value;
        name.remove_prefix(root_end);
        while (!name.empty()) {
            if (name.front() == '.') {
                const auto next = name.find_first_of(".[", 1);
                const auto attr = name.substr(1, next == std::string_view::npos ? next : next - 1);
                if (attr.empty())
                    throw Error(ErrorCode::operation, "empty attribute in format field");
                value = py::getattr(value, py::str(attr));
                name.remove_prefix(next == std::string_view::npos ? name.size() : next);
                continue;
            }
            if (name.front() != '[')
                throw Error(
                    ErrorCode::operation,
                    "expected attribute or item lookup in format field"
                );
            const auto end = name.find(']');
            if (end == std::string_view::npos || end == 1)
                throw Error(ErrorCode::operation, "invalid item lookup in format field");
            const auto item = name.substr(1, end - 1);
            const auto key = decimal(item) ? decimal_object(item) : py::object(py::str(item));
            value = require_object(PyObject_GetItem(value.ptr(), key.ptr()));
            name.remove_prefix(end + 1);
        }
        return value;
    }

    static std::size_t
    field_end(std::string_view pattern, std::size_t pos) {
        while (pos < pattern.size()) {
            auto c = pattern[pos];
            if (c == '}' || c == ':' || c == '!')
                break;
            if (c == '{')
                throw Error(ErrorCode::operation, "unexpected '{' in format field");
            if (c == '[') {
                pos = pattern.find(']', pos + 1);
                if (pos == std::string_view::npos)
                    throw Error(ErrorCode::operation, "unclosed item lookup in format field");
            }
            ++pos;
        }
        return pos;
    }

    static py::object
    convert(py::object value, char code) {
        if (code == 's')
            return require_object(PyObject_Str(value.ptr()));
        if (code == 'r')
            return require_object(PyObject_Repr(value.ptr()));
        if (code == 'a')
            return require_object(PyObject_ASCII(value.ptr()));
        throw Error(ErrorCode::operation, "invalid format conversion");
    }

    std::string
    replacement(std::string_view pattern, std::size_t& pos, unsigned depth) {
        const auto end = field_end(pattern, pos);
        auto value = field(pattern.substr(pos, end - pos));
        pos = end;
        if (pos < pattern.size() && pattern[pos] == '!') {
            if (++pos == pattern.size())
                throw Error(ErrorCode::operation, "missing format conversion");
            value = convert(std::move(value), pattern[pos++]);
        }
        std::string spec;
        if (pos < pattern.size() && pattern[pos] == ':') {
            const auto begin = ++pos;
            unsigned nesting = 0;
            for (; pos < pattern.size(); ++pos) {
                if (pattern[pos] == '{')
                    ++nesting;
                if (pattern[pos] != '}')
                    continue;
                if (nesting == 0)
                    break;
                --nesting;
            }
            const auto raw = pattern.substr(begin, pos - begin);
            spec = raw.find_first_of("{}") == std::string_view::npos ? std::string(raw)
                                                                     : render(raw, depth + 1);
        }
        if (pos == pattern.size() || pattern[pos++] != '}')
            throw Error(ErrorCode::operation, "missing '}' in format string");
        const auto format_spec = py::str(spec);
        return require_object(PyObject_Format(value.ptr(), format_spec.ptr())).cast<std::string>();
    }

    std::string
    render(std::string_view pattern, unsigned depth = 0) {
        if (depth > 1)
            throw Error(ErrorCode::operation, "nested format specifications exceed maximum depth");
        std::string output;
        output.reserve(pattern.size());
        for (std::size_t pos = 0; pos < pattern.size();) {
            const auto next = pattern.find_first_of("{}", pos);
            output.append(pattern.substr(pos, next - pos));
            if (next == std::string_view::npos)
                break;
            pos = next + 1;
            const auto brace = pattern[next];
            if (pos < pattern.size() && pattern[pos] == brace) {
                output.push_back(brace);
                ++pos;
            } else if (brace == '{') {
                output.append(replacement(pattern, pos, depth));
            } else {
                throw Error(ErrorCode::operation, "unexpected '}' in format string");
            }
        }
        return output;
    }
};

struct TextLeaf {
    py::str value;
    mutable std::optional<Utf8> encoding = {};

    Value
    operator()(Session& session) const {
        if (encoding)
            return *encoding;
        auto text = session.encode_text(value);
        // The transcoder can release the GIL. Keep the first published
        // encoding and return this session's own storage to the caller.
        if (!encoding)
            encoding = text;
        return text;
    }
};

struct LiteralLeaf {
    Bytes value;

    Value
    operator()(Session&) const {
        return value;
    }
};

struct EmptyTemplate {
    Value
    operator()(Session& session) const {
        const auto value = session.eval(session.active()->dependencies.front());
        const auto pattern = get_string<Utf8>(value);
        if (pattern.find_first_of("{}") == std::string_view::npos && !session.custom_tokenizer())
            return value;
        return Utf8{Formatter{py::tuple(), py::dict()}.render(pattern)};
    }
};

Text
empty_format(const Text& source) {
    return Text{make_node("text.format", Kind::text, {source.node}, EmptyTemplate{}, false)};
}

py::handle
literal_operand(py::handle value) {
    if (PyUnicode_CheckExact(value.ptr())
        || PyLong_CheckExact(value.ptr())
        || PyBool_Check(value.ptr())
        || value.is_none())
        return value;
    const auto* text = binding::exact<Text>(value.ptr(), py::type::handle_of<Text>());
    if (!text)
        return {};
    const auto* leaf = text->node->compute.target<TextLeaf>();
    if (!leaf || !PyUnicode_CheckExact(leaf->value.ptr()))
        return {};
    // Resolution encodes even an unused Text argument before formatting.
    (void)python_utf8(leaf->value);
    return leaf->value;
}

// Exact built-ins have fixed spellings for empty format specifications.
// Keep arbitrary-precision integers on Python's decimal-limit-aware path.
std::optional<std::string_view>
immediate(py::handle value, Program& code) {
    if (!value)
        return {};
    if (PyUnicode_CheckExact(value.ptr()))
        return python_utf8(value);
    if (value.is_none())
        return "None";
    if (PyBool_Check(value.ptr()))
        return value.ptr() == Py_True ? "True" : "False";
    int overflow = 0;
    const auto number = PyLong_AsLongLongAndOverflow(value.ptr(), &overflow);
    if (overflow)
        return {};
    return code.decimals.emplace_front(std::to_string(number));
}

struct Template {
    Arguments arguments;

    Value
    operator()(Session& session) const {
        const auto value = session.eval(session.active()->dependencies.front());
        const auto resolved = arguments.resolve(session);
        const auto pattern = get_string<Utf8>(value);
        if (pattern.find_first_of("{}") == std::string::npos && !session.custom_tokenizer())
            return value;
        return Utf8{Formatter{resolved.positional, resolved.keywords}.render(pattern)};
    }

    // Even unused operands normally run, so classify them before emitting.
    bool
    emit(std::string_view pattern, Program& code, std::vector<std::string_view>& spans) const {
        for (auto item : arguments.positional)
            if (!literal_operand(item))
                return false;

        // The validation pass has already resolved each direct operand.
        // Borrow a few names to avoid constructing and hashing Python strings
        // again when the same fields occur in the format.
        struct Field {
            std::string_view name;
            py::handle value;
        };

        std::array<Field, 8> fields;
        std::size_t count = 0;
        for (auto [key, value] : arguments.keywords) {
            if (!PyUnicode_CheckExact(key.ptr()))
                return false;
            const auto part = literal_operand(value);
            if (!part)
                return false;
            if (count < fields.size() && PyUnicode_IS_ASCII(key.ptr()))
                fields[count++] = {python_utf8(key), part};
        }

        Formatter formatter{arguments.positional, arguments.keywords};
        while (!pattern.empty()) {
            const auto open = pattern.find_first_of("{}");
            if (open)
                spans.push_back(pattern.substr(0, open));
            if (open == std::string_view::npos)
                break;
            pattern.remove_prefix(open);
            if (pattern.size() > 1 && pattern[0] == pattern[1]) {
                spans.push_back(pattern.substr(0, 1));
                pattern.remove_prefix(2);
                continue;
            }
            const auto end = pattern.find_first_of("{}!:[.", 1);
            if (pattern.front() != '{' || end == std::string_view::npos || pattern[end] != '}')
                return false;
            const auto name = pattern.substr(1, end - 1);
            // A long numeric index depends on the interpreter's decimal limit.
            if (name.size() > 64)
                return false;
            py::handle value;
            if (!name.empty() && !decimal(name)) {
                for (const auto& field : std::span(fields).first(count))
                    if (field.name == name) {
                        value = field.value;
                        break;
                    }
            }
            if (!value)
                value = literal_operand(formatter.head(name));
            const auto part = immediate(value, code);
            if (!part)
                return false;
            spans.push_back(*part);
            pattern.remove_prefix(end + 1);
        }
        return true;
    }
};

Text
formatted(std::vector<NodePtr> deps, Arguments arguments) {
    // Formatting may invoke user-defined item, attribute, and __format__ methods.
    return Text{
        make_node("text.format", Kind::text, std::move(deps), Template{std::move(arguments)}, false)
    };
}

Text
format(const Text& source, const py::tuple& args, const py::dict& kwargs) {
    if (args.empty() && kwargs.empty())
        return empty_format(source);
    std::vector<NodePtr> deps{source.node};
    auto arguments = Arguments::capture(args, kwargs, deps);
    return formatted(std::move(deps), std::move(arguments));
}

template <class T, class Input, auto Create>
struct Initialize : binding::Builder<T> {
    PyObject*
    invoke(PyObject* const* args, Py_ssize_t n, PyObject* names) const {
        if (n != 2 || names || !this->fresh(args[0]) || !Input::check_(args[1]))
            return nullptr;
        this->initialize(args[0], Create(py::reinterpret_borrow<Input>(args[1])));
        return Py_NewRef(Py_None);
    }
};

struct FormatText : binding::Builder<Text> {
    PyObject*
    invoke(PyObject* const* args, Py_ssize_t n, PyObject* names) const {
        const auto* self = n ? binding::exact<Text>(args[0], cls) : nullptr;
        if (!self)
            return nullptr;
        const auto keywords = names ? PyTuple_GET_SIZE(names) : 0;
        if (n == 1 && !keywords)
            return box(empty_format(*self));

        // Immutable scalars need no container snapshot. Capture direct Text
        // dependencies in the same positional-then-keyword order as Arguments.
        std::vector<NodePtr> deps{self->node};
        for (Py_ssize_t i = 1; i < n + keywords; ++i) {
            auto* item = args[i];
            if (PyUnicode_CheckExact(item)
                || PyLong_CheckExact(item)
                || PyBool_Check(item)
                || PyFloat_CheckExact(item)
                || PyBytes_CheckExact(item)
                || item == Py_None)
                continue;
            const auto* text = binding::exact<Text>(item, cls);
            if (!text)
                return nullptr;
            deps.push_back(text->node);
        }
        Arguments captured{py::tuple(n - 1), py::dict()};
        for (Py_ssize_t i = 1; i < n; ++i)
            PyTuple_SET_ITEM(captured.positional.ptr(), i - 1, Py_NewRef(args[i]));
        for (Py_ssize_t i = 0; i < keywords; ++i) {
            auto* key = PyTuple_GET_ITEM(names, i);
            if (!PyUnicode_CheckExact(key)
                || PyDict_SetItem(captured.keywords.ptr(), key, args[n + i]) < 0)
                return nullptr;
        }
        return box(formatted(std::move(deps), std::move(captured)));
    }
};

Literal
encode(const Text& source, std::string encoding) {
    if (encoding == "utf-8" || encoding == "UTF-8" || encoding == "utf8") {
        return Literal{make_node(
            "text.encode",
            Kind::literal,
            {source.node},
            [input = source.node](Session& session) -> Value {
                const auto text = session.eval(input);
                return Bytes{get_buffer<Utf8>(text)};
            }
        )};
    }
    return transform<Literal>(
        source,
        "text.encode",
        Kind::literal,
        [encoding = std::move(encoding)](Session&, std::string_view data) -> Value {
            if (encoding.find('\0') != std::string::npos)
                throw Error(ErrorCode::encoding, "encoding name contains a null byte");
            const auto text = py::str(data);
            auto* raw = PyUnicode_AsEncodedString(text.ptr(), encoding.c_str(), "strict");
            if (!raw) {
                py::error_already_set failure;
                auto error = Error(ErrorCode::encoding, failure.what());
                error.cause = failure.value();
                throw error;
            }
            return Bytes{require_object(raw).cast<std::string>()};
        }
    );
}

} // namespace

Literal
literal_source(py::bytes value) {
    return Literal{make_node(
        "literal",
        Kind::literal,
        {},
        LiteralLeaf{Bytes::from_python_bytes(std::move(value))}
    )};
}

Text
text_source(py::str value) {
    return Text{make_node("text", Kind::text, {}, TextLeaf{std::move(value)})};
}

bool
wide_text_input(const Node& node) noexcept {
    const auto* leaf = node.compute.target<TextLeaf>();
    if (!leaf || !PyUnicode_CheckExact(leaf->value.ptr()))
        return false;
    auto* value = leaf->value.ptr();
    return !PyUnicode_IS_ASCII(value)
           && static_cast<std::size_t>(PyUnicode_GET_LENGTH(value)) >= wide_count_min;
}

std::optional<std::size_t>
emit_literal(const Node& node, Program& code, std::vector<std::string_view>& spans, bool joined) {
    if (node.kind == Kind::literal) {
        const auto* bytes = node.compute.target<LiteralLeaf>();
        if (!bytes)
            return {};
        if (!joined && bytes->value.size() >= 16384)
            return {};
        spans.push_back(bytes->value.view());
        return bytes->value.characters();
    }
    if (node.kind != Kind::text)
        return {};
    const auto operation = !node.dependencies.empty();
    const auto empty = operation && node.compute.target<EmptyTemplate>();
    const auto* expr = operation && !empty ? node.compute.target<Template>() : nullptr;
    if (operation && !empty && !expr)
        return {};
    const auto& input = operation ? *node.dependencies.front() : node;
    const auto* leaf = input.compute.target<TextLeaf>();
    if (!leaf
        || !PyUnicode_CheckExact(leaf->value.ptr())
        || (!joined && PyUnicode_GET_LENGTH(leaf->value.ptr()) >= 16384))
        return {};
    auto* value = leaf->value.ptr();
    const auto text = PyUnicode_IS_ASCII(value)
                          ? std::string_view(
                                static_cast<const char*>(PyUnicode_DATA(value)),
                                PyUnicode_GET_LENGTH(value)
                            )
                          : (leaf->encoding ? leaf->encoding->view() : python_utf8(leaf->value));
    if (!expr) {
        if (empty && (text.contains('{') || text.contains('}')))
            return {};
        spans.push_back(text);
        return PyUnicode_GET_LENGTH(leaf->value.ptr());
    }
    const auto first = spans.size();
    if (!expr->emit(text, code, spans))
        return {};
    std::size_t count = 0;
    for (auto part : std::span(spans).subspan(first))
        count += strings::count(part);
    return count;
}

void
bind_text(py::module_& module) {
    using namespace py::literals;
    py::class_<Literal, Source>(module, "Literal")
        .def(py::init(&literal_source), "value"_a.noconvert())
        .def(
            "slice",
            &select_slice<Literal, Bytes>,
            "start"_a = py::none(),
            "stop"_a = py::none(),
            "step"_a = py::none()
        )
        .def(
            "concat",
            [](const Literal& self, py::args parts) {
                return concatenate<Literal, Bytes>(self, parts, false);
            }
        )
        .def("replace_bytes", &substitute<Literal, Bytes>, "old"_a, "new"_a, "count"_a = -1)
        .def(
            "starts_with",
            [](const Literal& self, py::handle prefix) {
                return boundary(self, prefix, Edge::prefix);
            },
            "prefix"_a
        )
        .def(
            "ends_with",
            [](const Literal& self, py::handle suffix) {
                return boundary(self, suffix, Edge::suffix);
            },
            "suffix"_a
        )
        .def(
            "base64",
            [](const Literal& self) {
                return native<Text>(self, "literal.base64", Kind::text, [](std::string_view data) {
                    return Utf8{strings::base64(data)};
                });
            }
        )
        .def(
            "hex",
            [](const Literal& self) {
                return native<Text>(self, "literal.hex", Kind::text, [](std::string_view data) {
                    return Utf8{strings::hex(data)};
                });
            }
        )
        .def("sha256", [](const Literal& self) {
            return native<Text>(self, "literal.sha256", Kind::text, [](std::string_view data) {
                return Utf8{strings::sha256(data)};
            });
        });

    py::class_<Text, Source>(module, "Text")
        .def(py::init(&text_source), "value"_a.noconvert())
        .def(
            "concat",
            [](const Text& self, py::args parts) {
                return concatenate<Text, Utf8>(self, parts, false);
            }
        )
        .def(
            "join",
            [](const Text& self, py::iterable parts) {
                return concatenate<Text, Utf8>(self, parts, true);
            },
            "parts"_a
        )
        .def(
            "strip",
            [](const Text& self, py::handle chars) {
                return strip(self, chars, strings::Side::both);
            },
            "chars"_a = py::none()
        )
        .def(
            "lstrip",
            [](const Text& self, py::handle chars) {
                return strip(self, chars, strings::Side::left);
            },
            "chars"_a = py::none()
        )
        .def(
            "rstrip",
            [](const Text& self, py::handle chars) {
                return strip(self, chars, strings::Side::right);
            },
            "chars"_a = py::none()
        )
        .def("replace", &substitute<Text, Utf8>, "old"_a, "new"_a, "count"_a = -1)
        .def("split", &split, "sep"_a = py::none(), "maxsplit"_a = -1)
        .def(
            "slice",
            &select_slice<Text, Utf8>,
            "start"_a = py::none(),
            "stop"_a = py::none(),
            "step"_a = py::none()
        )
        .def(
            "indent",
            [](const Text& self, std::size_t spaces) {
                return native<Text>(
                    self,
                    "text.indent",
                    Kind::text,
                    [spaces](std::string_view data) { return Utf8{strings::indent(data, spaces)}; }
                );
            },
            "n"_a
        )
        .def(
            "dedent",
            [](const Text& self) {
                return native<Text>(self, "text.dedent", Kind::text, [](std::string_view data) {
                    return Utf8{strings::dedent(data)};
                });
            }
        )
        .def(
            "normalize_newlines",
            [](const Text& self, std::string style) {
                const auto newline = strings::newline_for(style);
                return native<Text>(
                    self,
                    "newline.normalize",
                    Kind::text,
                    [newline](std::string_view data) {
                        return Utf8{strings::normalize_newlines(data, newline)};
                    }
                );
            },
            "style"_a = "lf"
        )
        .def(
            "format",
            [](const Text& self, py::args args, py::kwargs kwargs) {
                return format(self, args, kwargs);
            }
        )
        .def("encode", &encode, "encoding"_a = "utf-8");
    binding::install<Initialize<Text, py::str, text_source>>(module.attr("Text"), "__init__");
    binding::install<Initialize<Literal, py::bytes, literal_source>>(
        module.attr("Literal"),
        "__init__"
    );
    binding::install<FormatText>(module.attr("Text"), "format");
}

} // namespace syntwine
