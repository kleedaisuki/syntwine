#pragma once

#include "syntwine/detail/core/buffer.hpp"

#include <pybind11/pybind11.h>

#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

namespace syntwine {

namespace py = pybind11;

namespace telemetry {
class Trace;
}

struct Budget;
struct Usage;

enum class Kind { any, literal, text, md, toml, json, xml, document, extension };
std::string_view kind_name(Kind kind);

struct FormatValue {
    virtual ~FormatValue() = default;
    virtual Kind kind() const noexcept = 0;
    virtual std::string serialize() const = 0;

    virtual Bytes
    serialize_bytes() const {
        return Bytes(serialize());
    }

    virtual py::object to_python() const = 0;
};

using Value =
    std::variant<std::monostate, Bytes, Utf8, std::shared_ptr<const FormatValue>, py::object>;

enum class ErrorCode {
    source,
    decode,
    encoding,
    parse,
    type,
    cycle,
    operation,
    conflict,
    budget,
    serialization,
    limit
};

std::string_view kind_name_for_error(ErrorCode code);

struct NodeDiagnostic {
    std::uint64_t node_id;
    std::string source_id, operation;
};

struct Error : std::runtime_error {
    Error(ErrorCode code, std::string message, std::string location = {});

    ErrorCode code;
    std::string location, trace_id;
    std::vector<NodeDiagnostic> dependency_path;
    py::object cause, trace;
    std::string dimension;
    std::optional<std::size_t> actual, budget;
    std::vector<std::string> sources;
};

enum class Cache { session, none };

struct BuildOptions {
    Cache cache = Cache::session;
    std::size_t max_nodes = 100000;
    std::size_t max_depth = 512;
};

struct Node;
struct Program;
using NodePtr = std::shared_ptr<const Node>;

struct NodeMetadata {
    virtual ~NodeMetadata() = default;

    virtual void
    append_declared_dependencies(std::vector<NodePtr>&) const {}
};
class Session;
using Compute = std::function<Value(Session&)>;

struct Node {
    std::uint64_t id;
    std::string name;
    Kind kind;
    std::vector<NodePtr> dependencies;
    Compute compute;
    bool pure;
    std::shared_ptr<const NodeMetadata> metadata;
    std::string source_id;
    std::string span;
    mutable const Node* next_free = nullptr;
    mutable std::shared_ptr<const Program> program = {};
};

NodePtr make_node(
    std::string name,
    Kind kind,
    std::vector<NodePtr> dependencies,
    Compute compute,
    bool pure = true,
    std::shared_ptr<const NodeMetadata> metadata = {},
    std::string source_id = {},
    std::string span = {}
);

struct Source {
    explicit Source(NodePtr value)
        : node(std::move(value)) {}

    NodePtr node;
};

struct Literal : Source {
    using Source::Source;
};

struct Text : Source {
    using Source::Source;
};

struct MD : Source {
    using Source::Source;
};

struct TOML : Source {
    using Source::Source;
};

struct JSON : Source {
    using Source::Source;
};

struct XML : Source {
    using Source::Source;
};

class Session {
public:
    Session(
        BuildOptions options,
        py::object context,
        py::object tokenizer,
        telemetry::Trace* trace
    );
    Value eval(const NodePtr& node);
    void expect(std::size_t parts);
    Value resolve(py::handle input);
    Utf8 encode_text(py::handle input);
    Usage validate_budget(
        const Bytes& bytes,
        const Budget& budget,
        std::optional<std::string_view> output = {}
    );
    Bytes serialize_bytes(const Value& value) const;

    bool
    custom_tokenizer() const noexcept {
        return !tokenizer_.is_none() && !PyUnicode_Check(tokenizer_.ptr());
    }

    py::object call_one(py::handle fn, py::handle argument, std::string_view operation = {});
    py::object call(
        py::handle fn,
        const py::tuple& args,
        const py::dict& kwargs,
        std::string_view operation = {}
    );
    void annotate(Error& error, const NodePtr& extra = {}) const;
    void record_source(std::string_view source_id);

    telemetry::Trace*
    trace() const noexcept {
        return trace_;
    }

    const py::object& context();

    const std::vector<std::string>&
    sources() const noexcept {
        return sources_;
    }

    const Node*
    active() const noexcept {
        return stack_.empty() ? nullptr : stack_.back().node.get();
    }

private:
    enum class State { unseen, visiting, done, failed };

    struct Record {
        explicit Record(std::uint64_t key)
            : id(key) {}

        std::uint64_t id;
        State state = State::unseen;
        Value value;
        std::exception_ptr failure;
    };

    struct Frame {
        NodePtr node;
        bool pure;
        std::unique_ptr<std::vector<NodePtr>> declared;
        std::size_t discovered = 0;
    };

    std::size_t slot(std::uint64_t id) const noexcept;
    std::size_t page_limit() const noexcept;
    Record& locate(std::uint64_t id);
    void grow();
    Value evaluate(const NodePtr& node, Record& record);
    void trace_dependency(const NodePtr& dependency);
    template <class Invoke>
    py::object call_python(std::string_view operation, Invoke invoke);

    BuildOptions options_;
    py::object context_, tokenizer_;
    telemetry::Trace* trace_;
    const Node* root_ = nullptr;
    std::vector<Frame> stack_;
    std::vector<Record> records_;
    std::vector<std::vector<Record>> pages_;
    std::vector<Record*> slots_;
    std::size_t size_ = 0;
    unsigned shift_ = 0;
    unsigned hint_ = 0;
    std::vector<std::string> sources_;
    std::unordered_set<std::string> source_ids_;
    std::optional<Bytes> last_token_bytes_;
    std::size_t last_token_count_ = 0;
};

using ParseFunction = std::function<Value(const Bytes&)>;
using FromPythonFunction = std::function<Value(py::handle)>;
using Wrapper = std::function<py::object(NodePtr)>;

void register_format(Kind kind, ParseFunction parse, FromPythonFunction from_python);
void register_wrapper(Kind kind, Wrapper wrap);
Value parse(Kind kind, const Bytes& bytes);
std::string_view python_utf8(py::handle text);
Value from_python(py::handle input, Kind kind = Kind::any);
py::object to_python(const Value& value);
std::string serialize(const Value& value);
std::optional<std::size_t> size_bytes(const Value& value);
py::object wrap_source(NodePtr source);
std::vector<NodePtr> dependencies(py::handle operand);
py::object snapshot(py::handle operand);

struct Arguments {
    py::tuple positional;
    py::dict keywords;

    static Arguments
    capture(const py::tuple& args, const py::dict& kwargs, std::vector<NodePtr>& dependencies);
    Arguments resolve(Session& session) const;
};

struct Operation {
    py::object function;
    Kind input = Kind::any, output = Kind::any;
    std::string name, version;
    bool pure = true;
    py::object input_type, output_type, configuration;
};

Operation resolve_operation(Kind input, py::handle callable_or_name, const Node* source = nullptr);
Value invoke_operation(Session&, const Operation&, const Value&, const Arguments&);

void bind_core(py::module_& module);
void bind_source_aliases(py::module_& module);

} // namespace syntwine
