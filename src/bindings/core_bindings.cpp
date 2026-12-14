#include "syntwine/detail/core/core.hpp"

#include "syntwine/detail/bindings/dispatch.hpp"
#include "syntwine/detail/core/budget.hpp"
#include "syntwine/detail/core/document.hpp"
#include "syntwine/detail/core/evaluation_stop.hpp"
#include "syntwine/detail/core/program.hpp"
#include "syntwine/detail/formats/markdown.hpp"
#include "syntwine/detail/platform/reader.hpp"
#include "syntwine/detail/platform/writer.hpp"
#include "syntwine/detail/telemetry/telemetry.hpp"

#include <pybind11/stl.h>
#include <pybind11/stl/filesystem.h>

#include <algorithm>
#include <array>
#include <map>
#include <utility>

namespace syntwine {
using namespace pybind11::literals;

namespace {

struct Extension {
    py::object type, parse, serialize, validate;
};

struct ExtensionNode : NodeMetadata {
    explicit ExtensionNode(std::shared_ptr<const Extension> definition)
        : definition(std::move(definition)) {}

    std::shared_ptr<const Extension> definition;
};

struct Registry {
    std::map<std::tuple<PyObject*, std::string, std::string>, Operation> mounts;
    std::unordered_map<PyObject*, std::shared_ptr<const Extension>> extensions;
};

struct NativeOutput {
    Value value;
    Bytes bytes;
};

struct JoinedOutput {
    py::bytes bytes;
    bool text;
};

using Output = std::variant<JoinedOutput, NativeOutput>;

std::string_view
output_bytes(const Output& output) {
    if (const auto* native = std::get_if<NativeOutput>(&output))
        return native->bytes.view();
    const auto& bytes = std::get<JoinedOutput>(output).bytes;
    return {
        PyBytes_AS_STRING(bytes.ptr()),
        static_cast<std::size_t>(PyBytes_GET_SIZE(bytes.ptr()))
    };
}

py::bytes
pack(const Bytes& bytes) {
    std::unique_ptr<PyBytesWriter, decltype(&PyBytesWriter_Discard)> writer(
        PyBytesWriter_Create(static_cast<Py_ssize_t>(bytes.size())),
        PyBytesWriter_Discard
    );
    if (!writer)
        throw py::error_already_set();
    const std::span output{static_cast<char*>(PyBytesWriter_GetData(writer.get())), bytes.size()};
    if (output.size() >= 16384) {
        py::gil_scoped_release release;
        bytes.copy_to(output);
    } else {
        bytes.copy_to(output);
    }
    auto* result = PyBytesWriter_Finish(writer.release());
    if (!result)
        throw py::error_already_set();
    return py::reinterpret_steal<py::bytes>(result);
}

Output
materialize(Value value, const Bytes& bytes) {
    // At a byte/text terminal the final allocation can be Python's own immutable
    // bytes object. A format, in contrast, must keep its native value as well.
    const bool text = std::holds_alternative<Utf8>(value);
    if (bytes.segmented() && (text || std::holds_alternative<Bytes>(value)))
        return JoinedOutput{pack(bytes), text};
    (void)bytes.view();
    return NativeOutput{std::move(value), bytes};
}

class Generated {
public:
    Output output;
    Usage usage;
    std::vector<std::string> sources = {};
    telemetry::TraceView trace = {};
    PyObject* usage_view = nullptr;

    py::bytes
    bytes() const {
        if (const auto* joined = std::get_if<JoinedOutput>(&output))
            return joined->bytes;
        return std::get<NativeOutput>(output).bytes.to_bytes();
    }

    py::object
    value() const {
        if (const auto* native = std::get_if<NativeOutput>(&output))
            return to_python(native->value);
        const auto& joined = std::get<JoinedOutput>(output);
        if (joined.text)
            return py::str(output_bytes(output));
        return joined.bytes;
    }

    py::str
    text() const {
        if (!usage.characters)
            throw Error(ErrorCode::decode, "artifact is not valid UTF-8");
        return py::str(output_bytes(output));
    }

    py::object
    usage_object(py::handle owner, py::handle cls) {
        return binding::Member<Usage>::get(owner, usage, usage_view, cls);
    }
};

thread_local Session* active_session = nullptr;

struct Generate : binding::Method {
    binding::Receivers<Source, Document, Text, Literal, MD, JSON, TOML, XML> source{*this};
    py::handle result = type<Generated>();
    py::handle budget_type = type<Budget>();
    py::handle options_type = type<BuildOptions>();
    py::handle config_type = retain(telemetry::config_type());
    py::handle telemetry_key = keyword("telemetry");
    const telemetry::Controls& settings;

    explicit Generate(py::handle owner)
        : settings(telemetry::controls(retain(owner))) {}

    struct Request {
        const Budget* budget = nullptr;
        const BuildOptions* options = nullptr;
        py::handle config, tokenizer, context;

        bool
        admits(const Program& program) const noexcept {
            if (options
                && (program.visits > options->max_nodes || program.depth > options->max_depth))
                return false;
            return !budget || program.fits(*budget);
        }

        bool
        read(PyObject* const* args, PyObject* names, const Generate& entry) {
            for (Py_ssize_t i = 0; i < PyTuple_GET_SIZE(names); ++i) {
                auto* key = PyTuple_GET_ITEM(names, i);
                if (!PyUnicode_CheckExact(key))
                    return false;
                py::handle value(args[i]);
                if (PyUnicode_EqualToUTF8(key, "telemetry"))
                    config = value;
                else if (PyUnicode_EqualToUTF8(key, "budget")) {
                    budget = binding::exact<Budget>(value.ptr(), entry.budget_type);
                    if (!budget && !value.is_none())
                        return false;
                } else if (PyUnicode_EqualToUTF8(key, "options")) {
                    options = binding::exact<BuildOptions>(value.ptr(), entry.options_type);
                    if (!options && !value.is_none())
                        return false;
                } else if (PyUnicode_EqualToUTF8(key, "tokenizer")) {
                    if (value.is_none())
                        continue;
                    if (!PyUnicode_CheckExact(value.ptr()) || !PyUnicode_IS_ASCII(value.ptr()))
                        return false;
                    tokenizer = value;
                } else if (PyUnicode_EqualToUTF8(key, "context"))
                    context = value;
                else {
                    if (!PyUnicode_IS_ASCII(key))
                        (void)python_utf8(key);
                    return false;
                }
            }
            return true;
        }
    };

    PyObject* evaluate(const Source&, const Request&) const;

    template <bool constrained>
    PyObject*
    run(const Source& self, const Request& request) const {
        if (!telemetry::disabled(settings, request.config, config_type)) [[unlikely]]
            return evaluate(self, request);
        const auto& root = *self.node;
        const auto& code =
            root.program ? *root.program : lower(root, constrained && request.tokenizer);
        if (!code.visits || (constrained && !request.admits(code))) [[unlikely]]
            return evaluate(self, request);
        LinearSession session(code);
        auto output = session.run();
        Usage usage{code.characters, code.bytes, {}};
        if (constrained && request.tokenizer) {
            const auto encoding = python_utf8(request.tokenizer);
            const std::string_view text{PyBytes_AS_STRING(output.ptr()), code.bytes};
            try {
                py::gil_scoped_release release;
                usage.tokens = token_count(text, encoding);
            } catch (const std::exception&) {
                // Preserve node diagnostics and the configured budget order.
                return evaluate(self, request);
            }
        }
        return binding::Inline<Generated>::create(
            result,
            JoinedOutput{std::move(output), root.kind == Kind::text},
            usage
        );
    }

    static PyObject*
    receiver(PyObject* const* args, Py_ssize_t count, PyObject* names) noexcept {
        if (count) [[likely]]
            return args[0];
        if (names)
            for (Py_ssize_t i = 0; i < PyTuple_GET_SIZE(names); ++i)
                if (PyUnicode_EqualToUTF8(PyTuple_GET_ITEM(names, i), "self"))
                    return args[i];
        return nullptr;
    }

    PyObject*
    invoke(PyObject* const* args, Py_ssize_t count, PyObject* names) const {
        auto* object = receiver(args, count, names);
        if (!object)
            return nullptr;
        const auto* self = source(object);
        if (!self && binding::uninitialized(object, source.base())) [[unlikely]]
            throw py::type_error("Source.__init__ must run before generate()");
        if (count != 1 || active_session || !self || !self->node) [[unlikely]]
            return nullptr;
        if (!names) [[likely]]
            return run<false>(*self, {});
        if (PyTuple_GET_SIZE(names) == 1 && PyTuple_GET_ITEM(names, 0) == telemetry_key.ptr())
            return run<false>(*self, Request{.config = args[1]});
        return named(*self, args + 1, names);
    }

    Py_NO_INLINE PyObject*
    named(const Source& self, PyObject* const* args, PyObject* names) const {
        Request request;
        if (!request.read(args, names, *this))
            return nullptr;
        return run<true>(self, request);
    }
};

py::module_
native_module() {
    return py::module_::import("syntwine._syntwine_native");
}

Registry&
registry() {
    return *static_cast<Registry*>(
        py::cast<py::capsule>(native_module().attr("_registry")).get_pointer()
    );
}

py::object
escaped_unicode(std::string_view bytes) {
    auto text = py::reinterpret_steal<py::object>(
        PyUnicode_DecodeUTF8(bytes.data(), static_cast<Py_ssize_t>(bytes.size()), "surrogateescape")
    );
    if (!text)
        throw py::error_already_set();
    return text;
}

py::list
source_paths(const std::vector<std::string>& paths) {
    py::list result;
    for (const auto& path : paths)
        result.append(escaped_unicode(path));
    return result;
}

std::string
path_bytes(const std::filesystem::path& path) {
    auto encoded = path.u8string();
    return std::string(encoded.begin(), encoded.end());
}

std::string
path_display(std::string path) {
    if (utf8_characters(path))
        return path;
    auto raw = py::reinterpret_steal<py::bytes>(
        PyUnicode_AsEncodedString(escaped_unicode(path).ptr(), "utf-8", "backslashreplace")
    );
    if (!raw)
        throw py::error_already_set();
    return py::cast<std::string>(raw);
}

Bytes
read_source(const std::filesystem::path& path) {
    std::optional<InputFile> file;
    std::size_t hint;
    {
        py::gil_scoped_release release;
        file.emplace(path);
        hint = file->size_hint();
    }
    // A one-byte margin probes for growth without resizing on an exact fit.
    // Unknown-size sources (pipes, procfs) take the same fill-and-grow path.
    auto size = static_cast<Py_ssize_t>(hint ? hint + 1 : 16384);
    std::unique_ptr<PyBytesWriter, decltype(&PyBytesWriter_Discard)> writer(
        PyBytesWriter_Create(size),
        PyBytesWriter_Discard
    );
    if (!writer)
        throw py::error_already_set();
    std::size_t used = 0;
    std::optional<std::size_t> characters;
    while (file) {
        auto* data = static_cast<char*>(PyBytesWriter_GetData(writer.get()));
        auto capacity = static_cast<std::size_t>(PyBytesWriter_GetSize(writer.get()));
        {
            py::gil_scoped_release release;
            used += file->read({data + used, capacity - used}, characters);
            if (used < capacity)
                file.reset();
        }
        if (file && PyBytesWriter_Grow(writer.get(), std::max<Py_ssize_t>(used / 2, 16384)) < 0)
            throw py::error_already_set();
    }
    auto* bytes = PyBytesWriter_FinishWithSize(writer.release(), static_cast<Py_ssize_t>(used));
    if (!bytes)
        throw py::error_already_set();
    return Bytes::from_python_bytes(py::reinterpret_steal<py::bytes>(bytes), characters);
}

NodePtr
file_node(std::filesystem::path path) {
    auto raw = path_bytes(path);
    auto source_id = path_display(raw);
    return make_node(
        "source.read",
        Kind::literal,
        {},
        [path = std::move(path), source_id, raw = std::move(raw)](Session& session) {
            session.record_source(raw);
            try {
                return read_source(path);
            } catch (const SourceReadError& error) {
                throw Error(
                    ErrorCode::source,
                    std::string("cannot ")
                        + error.action
                        + " source "
                        + source_id
                        + ": "
                        + error.code().message(),
                    source_id
                );
            }
        },
        true,
        {},
        source_id,
        "source.read"
    );
}

Value
interpret(const Bytes& bytes, Kind kind, const std::string& encoding, const Session& session) {
    if (kind != Kind::text)
        return parse(kind, bytes);
    if (encoding != "utf-8" && encoding != "UTF-8")
        return from_python(bytes.to_bytes().attr("decode")(encoding, "strict"), kind);
    return parse(kind, session.custom_tokenizer() ? Bytes(std::string(bytes.view())) : bytes);
}

NodePtr
cast_node(const Source& source, Kind kind, std::string encoding = "utf-8") {
    std::string stage =
        kind == Kind::text ? "source.decode" : "parse." + std::string(kind_name(kind));
    if (kind == Kind::literal)
        stage = "output.serialize";
    return make_node(
        "as_" + std::string(kind_name(kind)),
        kind,
        {source.node},
        [dep = source.node, kind, encoding = std::move(encoding), stage = std::move(stage)](
            Session& session
        ) -> Value {
            auto value = session.eval(dep);
            if (kind == Kind::literal) {
                if (std::holds_alternative<Bytes>(value))
                    return value;
                if (auto text = std::get_if<Utf8>(&value))
                    return Bytes(*text);
            }
            const auto bytes = session.serialize_bytes(value);
            const auto* node = session.active();
            telemetry::Span span(
                session.trace(),
                stage,
                telemetry::Level::operations,
                node->id,
                node->source_id,
                node->name
            );
            span.input_bytes(bytes.size());
            try {
                auto result = interpret(bytes, kind, encoding, session);
                span.output_bytes(size_bytes(result));
                return result;
            } catch (const py::error_already_set& cause) {
                Error error(ErrorCode::decode, cause.what());
                error.cause = cause.value();
                span.fail("DecodeError");
                throw error;
            } catch (const Error& error) {
                span.fail(kind_name_for_error(error.code));
                throw;
            }
        },
        true,
        {},
        source.node->source_id
    );
}

Kind
nominal_kind(py::handle type) {
    if (type.ptr() == reinterpret_cast<PyObject*>(&PyBaseObject_Type))
        return Kind::any;
    if (type.is(py::type::of<Literal>())
        || type.ptr() == reinterpret_cast<PyObject*>(&PyBytes_Type))
        return Kind::literal;
    if (type.is(py::type::of<Text>()) || type.ptr() == reinterpret_cast<PyObject*>(&PyUnicode_Type))
        return Kind::text;
    if (type.is(py::type::of<MD>()))
        return Kind::md;
    if (type.is(py::type::of<TOML>()))
        return Kind::toml;
    if (type.is(py::type::of<JSON>()))
        return Kind::json;
    if (type.is(py::type::of<XML>()))
        return Kind::xml;
    if (type.is(native_module().attr("Document")))
        return Kind::document;
    if (registry().extensions.contains(type.ptr()))
        return Kind::extension;
    return Kind::any;
}

py::object
nominal_type(Kind kind) {
    switch (kind) {
    case Kind::literal:
        return py::type::of<Literal>();
    case Kind::text:
        return py::type::of<Text>();
    case Kind::md:
        return py::type::of<MD>();
    case Kind::toml:
        return py::type::of<TOML>();
    case Kind::json:
        return py::type::of<JSON>();
    case Kind::xml:
        return py::type::of<XML>();
    case Kind::document:
        return native_module().attr("Document");
    default:
        return py::type::of<Source>();
    }
}

bool
is_instance(py::handle value, py::handle type) {
    int result = PyObject_IsInstance(value.ptr(), type.ptr());
    if (result < 0)
        throw py::error_already_set();
    return result == 1;
}

bool
source_type(py::handle type) {
    if (!PyType_Check(type.ptr()))
        return false;
    return PyType_IsSubtype(
               reinterpret_cast<PyTypeObject*>(type.ptr()),
               reinterpret_cast<PyTypeObject*>(py::type::of<Source>().ptr())
           )
           == 1;
}

bool
kind_accepts(Kind declared, Kind actual) {
    return declared == Kind::any
           || actual == Kind::any
           || declared == actual
           || (declared == Kind::literal && actual == Kind::document);
}

std::shared_ptr<const Extension>
get_extension(py::handle cls) {
    auto& formats = registry().extensions;
    auto item = formats.find(cls.ptr());
    if (item == formats.end())
        throw Error(ErrorCode::type, "format class has not been registered");
    return item->second;
}

py::object
wrap_extension(NodePtr node) {
    auto ext = std::dynamic_pointer_cast<const ExtensionNode>(node->metadata);
    if (!ext)
        return py::cast(Source(std::move(node)));
    auto cls = ext->definition->type;
    auto result = cls.attr("__new__")(cls);
    py::type::of<Source>().attr("__init__")(result, Source(std::move(node)));
    return result;
}

py::object
extension_call(
    const py::object& callback,
    py::handle argument,
    std::string_view name,
    ErrorCode code
) {
    try {
        if (active_session)
            return active_session->call_one(callback, argument, name);
        return callback(argument);
    } catch (Error& failure) {
        failure.code = code;
        throw;
    }
}

class ExtensionValue final : public FormatValue {
public:
    ExtensionValue(std::shared_ptr<const Extension> definition, py::object value)
        : definition_(std::move(definition)),
          value_(std::move(value)) {}

    Kind
    kind() const noexcept override {
        return Kind::extension;
    }

    py::handle
    type() const {
        return definition_->type;
    }

    std::string
    serialize() const override {
        auto bytes = extension_call(
            definition_->serialize,
            value_,
            "format.serialize",
            ErrorCode::serialization
        );
        if (!PyBytes_Check(bytes.ptr()))
            throw Error(ErrorCode::serialization, "format serializer must return bytes");
        return py::cast<std::string>(bytes);
    }

    py::object
    to_python() const override {
        return value_;
    }

private:
    std::shared_ptr<const Extension> definition_;
    py::object value_;
};

Value
extension_value(const std::shared_ptr<const Extension>& ext, py::object value) {
    if (py::isinstance<Source>(value))
        throw Error(
            ErrorCode::type,
            "extension parsers and operations must return ordinary values"
        );
    if (!ext->validate.is_none()) {
        auto valid = extension_call(ext->validate, value, "format.validate", ErrorCode::parse);
        if (!valid.is_none() && !PyObject_IsTrue(valid.ptr()))
            throw Error(ErrorCode::parse, "format validation failed");
        if (PyErr_Occurred())
            throw py::error_already_set();
    }
    return std::make_shared<const ExtensionValue>(ext, std::move(value));
}

py::object
as_format(const Source& source, py::handle cls) {
    auto ext = get_extension(cls);
    return wrap_source(make_node(
        "as_format",
        Kind::extension,
        {source.node},
        [dep = source.node, ext](Session& session) {
            const auto payload = session.serialize_bytes(session.eval(dep));
            auto val =
                extension_call(ext->parse, payload.to_bytes(), "format.parse", ErrorCode::parse);
            return extension_value(ext, std::move(val));
        },
        true,
        std::make_shared<const ExtensionNode>(ext),
        source.node->source_id
    ));
}

py::object
source_from_value(py::handle cls, py::handle input) {
    auto captured = snapshot(input);
    if (!cls.is(py::type::of<Source>())) {
        auto ext = get_extension(cls);
        return wrap_source(make_node(
            "format.value",
            Kind::extension,
            dependencies(captured),
            [captured, ext](Session& session) {
                return extension_value(ext, to_python(session.resolve(captured)));
            },
            true,
            std::make_shared<const ExtensionNode>(ext)
        ));
    }
    return wrap_source(
        make_node("source.value", Kind::any, dependencies(captured), [captured](Session& session) {
            return session.resolve(captured);
        })
    );
}

Operation
lookup_operation(Kind kind, std::string name, const Node* source = nullptr) {
    std::string scope = "global";
    if (const auto i = name.find(':'); i != std::string::npos) {
        scope = name.substr(0, i);
        name.erase(0, i + 1);
    }
    auto& mounts = registry().mounts;
    auto lookup = [&](py::handle type) -> const Operation* {
        auto it = mounts.find({type.ptr(), scope, name});
        return it == mounts.end() ? nullptr : &it->second;
    };
    if (source && kind == Kind::extension) {
        auto ext = std::dynamic_pointer_cast<const ExtensionNode>(source->metadata);
        if (ext) {
            if (const auto* op = lookup(ext->definition->type))
                return *op;
        }
    }
    if (const auto* op = lookup(nominal_type(kind)))
        return *op;
    if (kind == Kind::literal || kind == Kind::document) {
        if (const auto* op = lookup(py::handle(reinterpret_cast<PyObject*>(&PyBytes_Type))))
            return *op;
    }
    if (kind == Kind::text) {
        if (const auto* op = lookup(py::handle(reinterpret_cast<PyObject*>(&PyUnicode_Type))))
            return *op;
    }
    if (const auto* op = lookup(py::type::of<Source>()))
        return *op;
    throw py::attribute_error("no mounted operation: " + name);
}

Operation
declare_operation(
    py::object function,
    py::object input,
    py::object output,
    bool pure,
    std::string version,
    py::object name,
    py::object configuration
) {
    if (!PyCallable_Check(function.ptr()))
        throw Error(ErrorCode::type, "operation must be callable");
    auto inferred =
        py::hasattr(function, "__name__") ? py::str(function.attr("__name__")) : py::str("python");
    auto label = py::cast<std::string>(name.is_none() ? inferred : py::str(name));
    return Operation{
        std::move(function),
        nominal_kind(input),
        nominal_kind(output),
        std::move(label),
        std::move(version),
        pure,
        std::move(input),
        std::move(output),
        std::move(configuration)
    };
}

py::object
apply(const Source& source, py::handle op, const py::tuple& args, const py::dict& kwargs) {
    auto operation = resolve_operation(source.node->kind, op, source.node.get());
    auto deps = std::vector<NodePtr>{source.node};
    auto arguments = Arguments::capture(args, kwargs, deps);

    auto name = operation.name;
    auto output = operation.output;
    auto pure = operation.pure;
    auto metadata =
        output == Kind::extension
            ? std::make_shared<const ExtensionNode>(get_extension(operation.output_type))
            : std::shared_ptr<const ExtensionNode>{};
    if (output == Kind::document)
        output = Kind::literal; // The operation outputs bytes, not a Document Parts recipe.
    auto node = make_node(
        std::move(name),
        output,
        std::move(deps),
        [parent = source.node, op = std::move(operation), arguments = std::move(arguments)](
            Session& session
        ) { return invoke_operation(session, op, session.eval(parent), arguments); },
        pure,
        std::move(metadata),
        source.node->source_id
    );
    return wrap_source(std::move(node));
}

void
require_callable(py::handle fn) {
    if (!PyCallable_Check(fn.ptr()))
        throw Error(ErrorCode::type, "expected a callable");
}

bool
source_result(py::handle value) {
    auto* p = value.ptr();
    return !PyUnicode_CheckExact(p) && !PyBytes_CheckExact(p) && py::isinstance<Source>(value);
}

py::object
transform(const Source& source, py::object fn, std::string name, bool pure) {
    require_callable(fn);
    return wrap_source(make_node(
        name,
        Kind::any,
        {source.node},
        [parent = source.node, fn, name](Session& session) -> Value {
            auto result = session.call_one(fn, to_python(session.eval(parent)));
            if (name == "dynamic.bind") {
                if (const auto* text =
                        binding::exact<Text>(result.ptr(), py::type::handle_of<Text>()))
                    return session.eval(text->node);
                if (!source_result(result))
                    throw Error(ErrorCode::operation, "bind callback must return a Source");
                return session.eval(py::cast<const Source&>(result).node);
            }
            if (source_result(result))
                throw Error(
                    ErrorCode::operation,
                    "map callback must return an ordinary value; use bind for Source"
                );
            return from_python(result);
        },
        pure,
        {},
        source.node->source_id,
        name == "dynamic.bind" ? name : ""
    ));
}

py::object
observe(const Source& source, py::object fn, std::optional<std::string> failure) {
    require_callable(fn);
    return wrap_source(make_node(
        failure ? "require" : "tap",
        source.node->kind,
        {source.node},
        [parent = source.node, fn, failure](Session& session) -> Value {
            auto value = session.eval(parent);
            auto result = session.call_one(fn, to_python(value));
            if (failure) {
                if (py::isinstance<Source>(result))
                    throw Error(
                        ErrorCode::operation,
                        "require predicate must return an ordinary value"
                    );
                const auto passed = PyObject_IsTrue(result.ptr());
                if (passed < 0)
                    throw py::error_already_set();
                if (!passed)
                    throw Error(ErrorCode::operation, *failure);
            }
            return value;
        },
        false,
        source.node->metadata,
        source.node->source_id
    ));
}

py::dict
inspect(const Source& source) {
    py::list nodes;
    std::vector<NodePtr> pending{source.node};
    std::unordered_set<std::uint64_t> seen;
    while (!pending.empty()) {
        auto node = std::move(pending.back());
        pending.pop_back();
        if (!seen.insert(node->id).second)
            continue;
        auto declared = node->dependencies;
        if (node->metadata)
            node->metadata->append_declared_dependencies(declared);
        py::list deps;
        for (const auto& child : declared)
            deps.append(child->id);
        pending.insert(pending.end(), declared.rbegin(), declared.rend());
        nodes.append(
            py::dict(
                "node_id"_a = node->id,
                "source_id"_a = node->source_id,
                "operation"_a = node->name,
                "kind"_a = kind_name(node->kind),
                "dependencies"_a = deps,
                "pure"_a = node->pure
            )
        );
    }
    return py::dict("root"_a = source.node->id, "nodes"_a = nodes);
}

void
finish_failure(telemetry::Trace* trace, Error& error) noexcept {
    if (trace)
        error.trace = trace->finish(kind_name_for_error(error.code)).get();
}

Generated
generate(
    const Source& source,
    py::object context,
    const std::optional<Budget>& budget,
    py::object tokenizer,
    const std::optional<BuildOptions>& options,
    py::object config,
    const std::filesystem::path* write_to = nullptr
) {
    if (active_session)
        throw Error(
            ErrorCode::operation,
            "cannot generate inside an evaluation; return a Source with bind instead"
        );
    auto trace =
        telemetry::start(config, source.node->id, source.node->source_id, source.node->name);
    Session session(
        options.value_or(BuildOptions{}),
        std::move(context),
        std::move(tokenizer),
        trace.get()
    );

    struct ActiveSession {
        explicit ActiveSession(Session& session) {
            active_session = &session;
        }

        ~ActiveSession() {
            active_session = nullptr;
        }
    } active(session);

    using telemetry::Level;
    using telemetry::Span;
    const auto& node = *source.node;
    auto stage = [&](std::string_view name) {
        return Span(trace.get(), name, Level::stages, node.id, node.source_id, node.name);
    };
    try {
        Value value;
        {
            auto span = stage("graph.resolve");
            try {
                value = session.eval(source.node);
            } catch (EvaluationStop& limit) {
                span.fail("EvaluationLimit");
                throw std::move(limit.error);
            }
        }
        auto [bytes, output] = [&] {
            auto span = stage("output.serialize");
            auto storage = session.serialize_bytes(value);
            std::optional<Output> result;
            // A small shared graph can describe more bytes than fit in memory.
            // The logical size alone settles a failing byte cap.
            if (!budget
                || !budget->bytes
                || storage.size() <= *budget->bytes
                || !storage.segmented())
                result.emplace(materialize(std::move(value), storage));
            span.output_bytes(storage.size());
            return std::pair{std::move(storage), std::move(result)};
        }();
        const auto data = output ? std::optional(output_bytes(*output)) : std::nullopt;
        const Usage usage = session.validate_budget(bytes, budget.value_or(Budget{}), data);
        if (write_to) {
            auto span = stage("write");
            try {
                py::gil_scoped_release release;
                atomic_write(*write_to, *data);
            } catch (const std::exception& cause) {
                span.fail("SourceError");
                throw Error(ErrorCode::source, cause.what(), path_display(path_bytes(*write_to)));
            }
        }
        auto view = trace ? trace->finish({}, data) : telemetry::TraceView{};
        return {std::move(*output), usage, session.sources(), std::move(view)};
    } catch (Error& error) {
        session.annotate(error, source.node);
        finish_failure(trace.get(), error);
        throw;
    } catch (const py::error_already_set& cause) {
        Error error(ErrorCode::operation, cause.what());
        error.cause = cause.value();
        session.annotate(error, source.node);
        finish_failure(trace.get(), error);
        throw error;
    } catch (const std::exception& cause) {
        Error error(ErrorCode::serialization, cause.what());
        session.annotate(error, source.node);
        finish_failure(trace.get(), error);
        throw error;
    }
}

PyObject*
Generate::evaluate(const Source& self, const Request& request) const {
    auto optional = []<class T>(const T* value) {
        return value ? std::optional<T>(*value) : std::nullopt;
    };
    auto object = [](py::handle arg) -> py::object {
        return arg ? py::reinterpret_borrow<py::object>(arg) : py::none();
    };
    auto artifact = generate(
        self,
        object(request.context),
        optional(request.budget),
        object(request.tokenizer),
        optional(request.options),
        object(request.config)
    );
    return binding::Inline<Generated>::create(result, std::move(artifact));
}

} // namespace

Operation
resolve_operation(Kind input, py::handle callable_or_name, const Node* source) {
    Operation op;
    if (PyUnicode_Check(callable_or_name.ptr())) {
        op = lookup_operation(input, py::cast<std::string>(callable_or_name), source);
    } else if (py::isinstance<Operation>(callable_or_name)) {
        op = py::cast<const Operation&>(callable_or_name);
        if (op.input == Kind::any && source_type(op.input_type))
            op.input = nominal_kind(op.input_type);
        if (op.output == Kind::any && source_type(op.output_type))
            op.output = nominal_kind(op.output_type);
    } else {
        auto any =
            py::reinterpret_borrow<py::object>(reinterpret_cast<PyObject*>(&PyBaseObject_Type));
        op = declare_operation(
            py::reinterpret_borrow<py::object>(callable_or_name),
            any,
            any,
            true,
            "1",
            py::none(),
            py::none()
        );
    }
    if (!kind_accepts(op.input, input))
        throw Error(ErrorCode::type, "invalid input Source type for operation " + op.name);
    return op;
}

Value
invoke_operation(
    Session& session,
    const Operation& op,
    const Value& value,
    const Arguments& arguments
) {
    auto py_value = to_python(value);
    const bool valid = [&] {
        if (op.input_type.ptr() == reinterpret_cast<PyObject*>(&PyBaseObject_Type))
            return true;
        if (!source_type(op.input_type))
            return is_instance(py_value, op.input_type);
        if (op.input == Kind::any)
            return true;
        if (op.input == Kind::literal || op.input == Kind::document)
            return std::holds_alternative<Bytes>(value);
        if (op.input == Kind::text)
            return std::holds_alternative<Utf8>(value);
        const auto* format = std::get_if<std::shared_ptr<const FormatValue>>(&value);
        if (!format || (*format)->kind() != op.input)
            return false;
        if (op.input != Kind::extension)
            return true;
        auto ext = std::dynamic_pointer_cast<const ExtensionValue>(*format);
        return ext && ext->type().is(op.input_type);
    }();
    if (!valid)
        throw Error(ErrorCode::type, "invalid input value for operation " + op.name);

    auto output = [&] {
        if (arguments.positional.empty() && arguments.keywords.empty())
            return session.call_one(op.function, py_value, op.name);
        const auto [args, kwargs] = arguments.resolve(session);
        py::tuple positional(args.size() + 1);
        positional[0] = std::move(py_value);
        for (std::size_t i = 0; i < args.size(); ++i)
            positional[i + 1] = args[i];
        return session.call(op.function, positional, kwargs, op.name);
    }();
    if (source_result(output))
        throw Error(
            ErrorCode::operation,
            "pipe callback must return an ordinary value; use bind for Source"
        );
    if (op.output == Kind::extension)
        return extension_value(get_extension(op.output_type), std::move(output));
    if (op.output_type.ptr() != reinterpret_cast<PyObject*>(&PyBaseObject_Type)
        && !source_type(op.output_type)
        && !is_instance(output, op.output_type))
        throw Error(ErrorCode::operation, "operation " + op.name + " returned the wrong type");
    try {
        return from_python(output, op.output);
    } catch (const Error& error) {
        throw Error(
            ErrorCode::operation,
            "operation " + op.name + ": " + error.what(),
            error.location
        );
    }
}

} // namespace syntwine

namespace syntwine {

namespace {

py::dict
diagnostic(const NodeDiagnostic& item) {
    return py::dict(
        "node_id"_a = item.node_id,
        "source_id"_a = item.source_id,
        "operation"_a = item.operation
    );
}

void
translate_error(std::exception_ptr ptr) {
    if (!ptr)
        return;
    try {
        std::rethrow_exception(ptr);
    } catch (const Error& error) {
        py::object type = native_module().attr(kind_name_for_error(error.code).data());
        auto object = type(escaped_unicode(error.what()));
        py::list path;
        for (const auto& item : error.dependency_path)
            path.append(diagnostic(item));
        object.attr("dependency_path") = std::move(path);
        const auto* origin =
            error.dependency_path.empty() ? nullptr : &error.dependency_path.back();
        object.attr("source_id") = origin ? py::cast(origin->source_id) : py::none();
        object.attr("operation") = origin ? py::cast(origin->operation) : py::none();
        object.attr("location") = error.location.empty() ? py::none() : py::cast(error.location);
        object.attr("trace_id") = error.trace_id.empty() ? py::none() : py::cast(error.trace_id);
        object.attr("trace") = error.trace ? error.trace : py::none();
        object.attr("cause") = error.cause ? error.cause : py::none();
        if (error.cause)
            object.attr("__cause__") = error.cause;
        if (error.code == ErrorCode::budget) {
            object.attr("actual") = py::cast(error.actual);
            object.attr("budget") = py::cast(error.budget);
            object.attr("dimension") = py::str(error.dimension);
            object.attr("overage") = py::int_(error.actual.value_or(0) - error.budget.value_or(0));
            object.attr("sources") = source_paths(error.sources);
        }
        PyErr_SetObject(type.ptr(), object.ptr());
    }
}

void
bind_errors(py::module_& module) {
    auto create = [&](std::string_view name, PyObject* base) {
        auto full_name = std::string("syntwine.") + std::string(name);
        auto type =
            py::reinterpret_steal<py::object>(PyErr_NewException(full_name.c_str(), base, nullptr));
        if (!type)
            throw py::error_already_set();
        module.attr(std::string(name).c_str()) = type;
        return type;
    };
    auto base = create("SyntwineError", PyExc_Exception);
    for (auto code : std::array{
             ErrorCode::source,
             ErrorCode::decode,
             ErrorCode::encoding,
             ErrorCode::parse,
             ErrorCode::type,
             ErrorCode::cycle,
             ErrorCode::operation,
             ErrorCode::conflict,
             ErrorCode::budget,
             ErrorCode::serialization
         })
        create(kind_name_for_error(code), base.ptr());
    create(kind_name_for_error(ErrorCode::limit), module.attr("OperationError").ptr());
    py::register_local_exception_translator(translate_error);
}

struct Ops {};

void
bind_operations(py::module_& module) {
    auto holder = std::make_unique<Registry>();
    module.attr("_registry") =
        py::capsule(holder.get(), [](void* pointer) { delete static_cast<Registry*>(pointer); });
    holder.release();

    py::class_<Operation>(module, "Operation")
        .def_readonly("name", &Operation::name)
        .def_readonly("version", &Operation::version)
        .def_readonly("pure", &Operation::pure)
        .def_readonly("input", &Operation::input_type)
        .def_readonly("output", &Operation::output_type)
        .def_readonly("configuration", &Operation::configuration)
        .def("__call__", [](const Operation& self, py::args args, py::kwargs kwargs) {
            return self.function(*args, **kwargs);
        });

    auto any = py::reinterpret_borrow<py::object>(reinterpret_cast<PyObject*>(&PyBaseObject_Type));
    module.def(
        "operation",
        [](py::object input,
           py::object output,
           bool pure,
           std::string version,
           py::object name,
           py::object configuration) {
            if (!PyType_Check(input.ptr()) || !PyType_Check(output.ptr()))
                throw Error(ErrorCode::type, "operation input/output must be types");
            return py::cpp_function([=,
                                     configuration = snapshot(configuration)](py::object function) {
                return declare_operation(
                    std::move(function),
                    input,
                    output,
                    pure,
                    version,
                    name,
                    configuration
                );
            });
        },
        py::kw_only(),
        "input"_a = any,
        "output"_a = any,
        "pure"_a = true,
        "version"_a = "1",
        "name"_a = py::none(),
        "configuration"_a = py::none()
    );

    py::class_<Ops>(module, "_Operations")
        .def(
            "mount",
            [](const Ops&,
               py::object input,
               std::string name,
               py::object op,
               bool overwrite,
               std::string scope) {
                if (!PyType_Check(input.ptr()))
                    throw Error(ErrorCode::type, "mount input must be a type");
                if (name.empty() || scope.empty() || name.contains(':') || scope.contains(':'))
                    throw Error(
                        ErrorCode::type,
                        "mount name and scope must be nonempty and cannot contain ':'"
                    );
                auto kind = nominal_kind(input);
                if (kind == Kind::any && !input.is(py::type::of<Source>()))
                    throw Error(
                        ErrorCode::type,
                        "mount input must be a registered Source type, str, or bytes"
                    );
                auto mounted = resolve_operation(kind, op);
                if (mounted.input_type.is(
                        py::handle(reinterpret_cast<PyObject*>(&PyBaseObject_Type))
                    ))
                    mounted.input_type = input;
                mounted.input = kind;
                mounted.name = name;
                auto& mounts = registry().mounts;
                auto key = std::tuple{input.ptr(), scope, name};
                if (!overwrite
                    && (mounts.contains(key)
                        || (scope == "global"
                            && py::hasattr(
                                source_type(input) ? input : nominal_type(kind),
                                name.c_str()
                            ))))
                    throw Error(ErrorCode::conflict, "operation already exists: " + name);
                mounts.insert_or_assign(std::move(key), std::move(mounted));
            },
            "input"_a,
            "name"_a,
            "op"_a,
            py::kw_only(),
            "overwrite"_a = false,
            "scope"_a = "global"
        )
        .def(
            "register_format",
            [](const Ops&,
               py::object cls,
               py::object parse,
               py::object serialize,
               py::object validate) {
                auto& formats = registry().extensions;
                if (!source_type(cls))
                    throw Error(ErrorCode::type, "custom format must be a Source subclass");
                if (nominal_kind(cls) != Kind::any || cls.is(py::type::of<Source>()))
                    throw Error(ErrorCode::conflict, "source format already registered");
                require_callable(parse);
                require_callable(serialize);
                if (!validate.is_none())
                    require_callable(validate);
                auto* key = cls.ptr();
                formats.emplace(
                    key,
                    std::make_shared<const Extension>(Extension{
                        std::move(cls),
                        std::move(parse),
                        std::move(serialize),
                        std::move(validate)
                    })
                );
            },
            "cls"_a,
            "parse"_a,
            "serialize"_a,
            "validate"_a = py::none()
        );
    module.attr("ops") = py::cast(Ops{});
}

void
bind_results(py::module_& module) {
    const auto sources = [](const Generated& result) { return source_paths(result.sources); };
    const auto trace = [](Generated& result) { return result.trace.get(); };
    py::class_<Generated> generated(
        module,
        "Generated",
        py::custom_type_setup(binding::Inline<Generated>::setup)
    );
    generated.def_property_readonly("bytes", &Generated::bytes)
        .def_property_readonly("text", &Generated::text)
        .def_property_readonly("value", &Generated::value)
        .def_readonly("usage", &Generated::usage)
        .def_property_readonly("sources", sources)
        .def_property_readonly("trace", trace);
    binding::property<Generated, &Generated::bytes>(generated, "bytes");
    binding::property<Generated, &Generated::text>(generated, "text");
    binding::property<Generated, &Generated::value>(generated, "value");
    binding::property<Generated, &Generated::usage_object, Usage>(generated, "usage");
    binding::property<Generated, sources>(generated, "sources");
    binding::property<Generated, trace>(generated, "trace");

    py::class_<BuildOptions>(module, "BuildOptions")
        .def(
            py::init([](const std::string& cache, std::size_t max_nodes, std::size_t max_depth) {
                if (cache != "session" && cache != "none")
                    throw py::value_error("cache must be 'session' or 'none'");
                if (!max_nodes || !max_depth)
                    throw py::value_error("max_nodes and max_depth must be positive");
                return BuildOptions{
                    cache == "session" ? Cache::session : Cache::none,
                    max_nodes,
                    max_depth
                };
            }),
            py::kw_only(),
            "cache"_a = "session",
            "max_nodes"_a = 100000,
            "max_depth"_a = 512
        )
        .def_property_readonly(
            "cache",
            [](const BuildOptions& self) {
                return self.cache == Cache::session ? "session" : "none";
            }
        )
        .def_readonly("max_nodes", &BuildOptions::max_nodes)
        .def_readonly("max_depth", &BuildOptions::max_depth);
}

void
bind_source(py::module_& module) {
    py::class_<Source> source(module, "Source");
    source
        .def(
            py::init([](std::filesystem::path path) { return Source(file_node(std::move(path))); }),
            "path"_a
        )
        .def(py::init<const Source&>())
        .def_static(
            "path",
            [](std::filesystem::path path) { return Source(file_node(std::move(path))); },
            "path"_a
        )
        .def_static(
            "defer",
            [](py::object fn, bool pure) {
                require_callable(fn);
                return Source(make_node(
                    "dynamic.defer",
                    Kind::any,
                    {},
                    [fn](Session& session) {
                        auto value = session.call_one(fn, session.context());
                        if (const auto* text =
                                binding::exact<Text>(value.ptr(), py::type::handle_of<Text>()))
                            return session.eval(text->node);
                        if (source_result(value))
                            return session.eval(py::cast<const Source&>(value).node);
                        return from_python(value);
                    },
                    pure,
                    {},
                    {},
                    "dynamic.defer"
                ));
            },
            "fn"_a,
            py::kw_only(),
            "pure"_a = true
        )
        .def(
            "as_literal",
            [](const Source& self) { return Literal(cast_node(self, Kind::literal)); }
        )
        .def(
            "as_text",
            [](const Source& self, std::string encoding) {
                return Text(cast_node(self, Kind::text, std::move(encoding)));
            },
            "encoding"_a = "utf-8"
        )
        .def("as_md", [](const Source& self) { return MD(cast_node(self, Kind::md)); })
        .def("as_toml", [](const Source& self) { return TOML(cast_node(self, Kind::toml)); })
        .def("as_json", [](const Source& self) { return JSON(cast_node(self, Kind::json)); })
        .def("as_xml", [](const Source& self) { return XML(cast_node(self, Kind::xml)); })
        .def("as_format", as_format, "cls"_a)
        .def("codeblock", markdown_codeblock, "language"_a = "")
        .def(
            "pipe",
            [](const Source& self, py::object op, py::args args, py::kwargs kwargs) {
                return apply(self, op, args, kwargs);
            },
            "op"_a
        )
        .def(
            "op",
            [](const Source& self, py::str name, py::args args, py::kwargs kwargs) {
                return apply(self, name, args, kwargs);
            },
            "name"_a
        )
        .def(
            "__getattr__",
            [](const Source& self, const std::string& name) {
                if (name.starts_with('_') || name.contains(':'))
                    throw py::attribute_error(name);
                auto op = lookup_operation(self.node->kind, name, self.node.get());
                return py::cpp_function(
                    [self, op = py::cast(std::move(op))](py::args args, py::kwargs kwargs) {
                        return apply(self, op, args, kwargs);
                    }
                );
            }
        )
        .def(
            "map",
            [](const Source& self, py::object fn, bool pure) {
                return transform(self, std::move(fn), "map", pure);
            },
            "fn"_a,
            py::kw_only(),
            "pure"_a = true
        )
        .def(
            "bind",
            [](const Source& self, py::object fn, bool pure) {
                return transform(self, std::move(fn), "dynamic.bind", pure);
            },
            "fn"_a,
            py::kw_only(),
            "pure"_a = true
        )
        .def(
            "zip",
            [](const Source& self, const Source& other) {
                return Source(make_node(
                    "zip",
                    Kind::any,
                    {self.node, other.node},
                    [left = self.node, right = other.node](Session& s) {
                        auto a = to_python(s.eval(left));
                        auto b = to_python(s.eval(right));
                        return py::make_tuple(std::move(a), std::move(b));
                    }
                ));
            },
            "other"_a
        )
        .def(
            "combine",
            [](const Source& self, py::args others, py::object fn) {
                require_callable(fn);
                std::vector<NodePtr> nodes{self.node};
                for (auto object : others) {
                    if (!py::isinstance<Source>(object))
                        throw Error(ErrorCode::type, "combine dependencies must be Source objects");
                    nodes.push_back(py::cast<const Source&>(object).node);
                }
                auto deps = nodes;
                return Source(make_node(
                    "combine",
                    Kind::any,
                    std::move(deps),
                    [deps = std::move(nodes), fn](Session& s) {
                        py::tuple values(deps.size());
                        for (std::size_t i = 0; i < deps.size(); ++i)
                            values[i] = to_python(s.eval(deps[i]));
                        auto result = s.call(fn, values, py::dict());
                        if (py::isinstance<Source>(result))
                            throw Error(
                                ErrorCode::operation,
                                "combine callback must return an ordinary value"
                            );
                        return from_python(result);
                    }
                ));
            },
            "fn"_a
        )
        .def(
            "require",
            [](const Source& self, py::object fn, std::string message) {
                return observe(self, std::move(fn), std::move(message));
            },
            "predicate"_a,
            "message"_a = "requirement failed"
        )
        .def(
            "tap",
            [](const Source& self, py::object fn) {
                return observe(self, std::move(fn), std::nullopt);
            },
            "fn"_a
        )
        .def("inspect", inspect)
        .def("explain", inspect)
        .def(
            "generate",
            [](const Source& self,
               py::object context,
               const std::optional<Budget>& budget,
               py::object tokenizer,
               const std::optional<BuildOptions>& options,
               py::object config) {
                return generate(
                    self,
                    std::move(context),
                    budget,
                    std::move(tokenizer),
                    options,
                    std::move(config)
                );
            },
            py::kw_only(),
            "context"_a = py::none(),
            "budget"_a = py::none(),
            "tokenizer"_a = py::none(),
            "options"_a = py::none(),
            "telemetry"_a = py::none()
        )
        .def(
            "write",
            [](const Source& self,
               const std::filesystem::path& path,
               py::object context,
               const std::optional<Budget>& budget,
               py::object tokenizer,
               const std::optional<BuildOptions>& options,
               py::object config) {
                return generate(
                    self,
                    std::move(context),
                    budget,
                    std::move(tokenizer),
                    options,
                    std::move(config),
                    &path
                );
            },
            "path"_a,
            py::kw_only(),
            "context"_a = py::none(),
            "budget"_a = py::none(),
            "tokenizer"_a = py::none(),
            "options"_a = py::none(),
            "telemetry"_a = py::none()
        );

    register_wrapper(Kind::extension, wrap_extension);
}

} // namespace

void
bind_core(py::module_& module) {
    bind_errors(module);
    bind_results(module);
    bind_source(module);
    bind_operations(module);
}

void
bind_source_aliases(py::module_& module) {
    binding::install<Generate>(
        module.attr("Source"),
        "generate",
        py::handle(module.attr("_telemetry").attr("_state"))
    );
    // pybind11 resolves inherited descriptors while creating derived methods, so add
    // these descriptors only after the native formats have their own from_value methods.
    auto classmethod = py::module_::import("builtins").attr("classmethod");
    module.attr("Source").attr("from_value") =
        classmethod(py::cpp_function(source_from_value, "cls"_a, "value"_a));
    auto parameterize = classmethod(py::cpp_function([](py::object cls, py::object type) {
        return py::module_::import("types").attr("GenericAlias")(cls, type);
    }));
    for (auto name : {"Source", "Generated", "Operation"})
        module.attr(name).attr("__class_getitem__") = parameterize;
    binding::specialize<Generated>(module.attr("Generated"), "bytes");
    binding::specialize<Document>(module.attr("Document"), "generate");
}

} // namespace syntwine
