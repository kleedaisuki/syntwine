#include "syntwine/detail/telemetry/telemetry_internal.hpp"

#include <jsoncons/json.hpp>
#include <pybind11/stl.h>
#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <exception>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <unordered_map>

namespace syntwine::telemetry {
namespace py = pybind11;
using Json = jsoncons::ojson;

namespace {
Json
object() {
    return Json(jsoncons::json_object_arg);
}

Json
array() {
    return Json(jsoncons::json_array_arg);
}

std::string_view
status(std::string_view code) {
    return code.empty() ? "ok" : "error";
}

std::string
dump(const Json& json) {
    std::string result;
    json.dump(result);
    return result;
}

void
make_parent(const std::filesystem::path& path) {
    if (const auto parent = path.parent_path(); !parent.empty())
        std::filesystem::create_directories(parent);
}

std::string
utf8_path(const std::filesystem::path& path) {
    const auto name = path.u8string();
    return std::string(name.begin(), name.end());
}

struct PendingSinks {
    std::mutex mutex;
    std::unordered_map<Sink*, std::shared_ptr<Sink>> sinks;
};

PendingSinks&
pending_sinks() {
    static PendingSinks pending;
    return pending;
}

std::string
hex_id(std::uint64_t value) {
    std::string output(16, '0');
    write_hex(output.data(), value);
    return output;
}

std::optional<std::string_view>
nonempty(std::string_view item) {
    return item.empty() ? std::nullopt : std::optional(item);
}

template <class String>
struct Fields {
    String ok{"ok"}, error{"error"}, span_type{"span"}, event_type{"event"};
    String trace_id{"trace_id"}, build_id{"build_id"};
    String span_id{"span_id"}, parent_span_id{"parent_span_id"};
    String node_id{"node_id"}, source_id{"source_id"}, operation{"operation"};
    String type{"type"}, name{"name"}, status{"status"}, error_code{"error_code"};
    String start_ns{"start_ns"}, duration_ns{"duration_ns"};
    String input_bytes{"input_bytes"}, output_bytes{"output_bytes"};
    String characters{"characters"}, tokens{"tokens"}, cache_hit{"cache_hit"};
    String discovered_dependencies{"discovered_dependencies"};
    String parent_node_id{"parent_node_id"}, child_node_id{"child_node_id"};
    String discovered{"discovered"}, dependency_node_id{"dependency_node_id"};

    String builds{"builds"};
    String failed_builds{"failed_builds"};
    String build_duration_ns{"build_duration_ns"};
    String nodes{"nodes"};
    String cache_hits{"cache_hits"};
    String native_operations_duration_ns{"native_operations_duration_ns"};
    String python_callbacks_duration_ns{"python_callbacks_duration_ns"};
    String token_duration_ns{"token_duration_ns"};
    String dropped_events{"dropped_events"};
    String sink_dropped_events{"sink_dropped_events"};
    String content_base64{"content_base64"};
    String content_omitted_bytes{"content_omitted_bytes"};
    String spans{"spans"};
    String events{"events"};
    String dependencies{"dependencies"};
    String metrics{"metrics"};
};

// A finite interpreter-local vocabulary. User-provided labels and trace IDs
// are retained only by their own projection.
struct PythonFields : Fields<py::str> {
    std::array<py::object, 128> ids;
    py::dict defaults;

    PythonFields() {
        for (std::size_t i = 0; i < ids.size(); ++i)
            ids[i] = py::str(hex_id(i));
        for (auto* field :
             {&trace_id,
              &build_id,
              &span_id,
              &parent_span_id,
              &node_id,
              &source_id,
              &operation,
              &type,
              &name,
              &status,
              &error_code,
              &start_ns,
              &duration_ns,
              &input_bytes,
              &output_bytes,
              &characters,
              &tokens,
              &cache_hit,
              &discovered_dependencies})
            defaults[*field] = py::none();
        defaults[status] = ok;
        defaults[type] = span_type;
    }
};

const PythonFields&
python_fields() {
    constexpr auto key = "syntwine.telemetry.fields";
    auto* dict = PyInterpreterState_GetDict(PyInterpreterState_Get());
    if (!dict)
        throw std::runtime_error("telemetry: interpreter state unavailable");
    auto* obj = PyDict_GetItemString(dict, key);
    if (!obj) {
        auto owner = std::make_unique<PythonFields>();
        py::capsule capsule(owner.get(), key, [](void* data) {
            delete static_cast<PythonFields*>(data);
        });
        owner.release();
        // A finalizer can re-enter while allocating the schema. Keep the
        // first published instance alive for all in-flight projections.
        obj = PyDict_SetDefault(dict, py::str(key).ptr(), capsule.ptr());
        if (!obj)
            throw py::error_already_set();
    }
    auto* fields = static_cast<const PythonFields*>(PyCapsule_GetPointer(obj, key));
    if (!fields)
        throw py::error_already_set();
    return *fields;
}

struct JsonWriter {
    using String = std::string_view;
    static constexpr Fields<String> key{};
    String trace, build;

    explicit JsonWriter(const Build& source)
        : trace(source.trace_id),
          build(source.build_id) {}

    static String
    title(String name) {
        return name;
    }

    static auto
    identifier(std::uint64_t id) {
        return hex_id(id);
    }

    static Json
    fresh() {
        return object();
    }
};

py::dict
copy_dict(const py::dict& source) {
    auto* result = PyDict_Copy(source.ptr());
    if (!result)
        throw py::error_already_set();
    return py::reinterpret_steal<py::dict>(result);
}

struct Snapshot {
    using String = py::str;
    const PythonFields& key = python_fields();
    String trace, build;
    py::dict defaults;

    struct Cell {
        std::string_view label;
        py::object result;
    };

    mutable RecentLabels<Cell> recent;

    explicit Snapshot(const Build& source)
        : trace(source.trace_id),
          build(source.build_id),
          defaults(copy_dict(key.defaults)) {
        defaults[key.trace_id] = trace;
        defaults[key.build_id] = build;
    }

    py::object
    identifier(std::uint64_t id) const {
        if (id < key.ids.size())
            return key.ids[id];
        return py::str(hex_id(id));
    }

    py::handle
    title(std::string_view name) const {
        auto& cell = recent[name];
        if (!cell.result || cell.label != name) {
            cell.label = name;
            cell.result = py::str(name);
        }
        return cell.result;
    }

    py::dict
    fresh() const {
        return copy_dict(defaults);
    }
};

// Both projections use the same schema. The Python row starts as a shallow
// copy containing only immutable values (IDs, strings and None).
template <class Object>
struct RecordView {
    static constexpr bool prefilled = std::is_same_v<Object, py::dict>;
    using Writer = std::conditional_t<prefilled, Snapshot, JsonWriter>;
    using String = typename Writer::String;
    Writer view;

    explicit RecordView(const Build& build)
        : view(build) {}

    template <class Value>
    static void
    put(Object& out, const String& key, const Value& value) {
        if constexpr (std::is_same_v<Object, Json>)
            out[key] = value;
        else if constexpr (std::is_base_of_v<py::handle, Value>) {
            if (PyDict_SetItem(out.ptr(), key.ptr(), value.ptr()) < 0)
                throw py::error_already_set();
        } else
            put(out, key, py::cast(value));
    }

    template <class Value>
    static void
    field(Object& out, const String& key, const std::optional<Value>& value) {
        if constexpr (prefilled) {
            if (value)
                put(out, key, *value);
        } else
            put(out, key, value);
    }

    Object
    operator()(const Edge& edge) const {
        const auto& k = view.key;
        Object out;
        put(out, k.parent_node_id, edge.parent);
        put(out, k.child_node_id, edge.child);
        put(out, k.discovered, edge.discovered);
        return out;
    }

    Object
    operator()(const Record& record, bool is_span) const {
        const auto& k = view.key;
        auto out = view.fresh();
        if constexpr (!prefilled) {
            put(out, k.trace_id, view.trace);
            put(out, k.build_id, view.build);
        }
        put(out, k.span_id, view.identifier(record.id));
        if (record.parent)
            put(out, k.parent_span_id, view.identifier(record.parent));
        else if constexpr (!prefilled)
            put(out, k.parent_span_id, std::optional<std::string>{});
        field(out, k.node_id, record.node ? std::optional(record.node) : std::nullopt);
        if (!record.source_id.empty())
            put(out, k.source_id, view.title(record.source_id));
        else if constexpr (!prefilled)
            put(out, k.source_id, std::optional<std::string>{});
        put(out, k.operation, view.title(record.operation_name()));
        if (!prefilled || !is_span)
            put(out, k.type, is_span ? k.span_type : k.event_type);
        put(out, k.name, view.title(record.name));
        if (!prefilled || !record.error_code.empty()) {
            put(out, k.status, record.error_code.empty() ? k.ok : k.error);
            put(out, k.error_code, nonempty(record.error_code));
        }
        put(out, k.start_ns, record.start);
        put(out, k.duration_ns, record.duration);
        field(out, k.input_bytes, record.get(Measure::input));
        field(out, k.output_bytes, record.get(Measure::output));
        field(out, k.characters, record.get(Measure::characters));
        field(out, k.tokens, record.get(Measure::tokens));
        field(out, k.cache_hit, record.cache_hit);
        field(out, k.discovered_dependencies, record.get(Measure::discovered_dependencies));
        if (record.dependency_node)
            put(out, k.dependency_node_id, record.dependency_node);
        return out;
    }
};

template <class Object>
Object
metrics_view(const Build& build, const auto& key) {
    Object out;
    if (!build.metrics)
        return out;
    out[key.builds] = 1;
    out[key.failed_builds] = static_cast<unsigned>(!build.error_code.empty());
    out[key.build_duration_ns] = build.duration;
    if (build.output_bytes)
        out[key.output_bytes] = *build.output_bytes;
    out[key.nodes] = build.metrics->nodes;
    out[key.cache_hits] = build.metrics->cache_hits;
    out[key.native_operations_duration_ns] = build.metrics->native_ns;
    out[key.python_callbacks_duration_ns] = build.metrics->python_ns;
    out[key.token_duration_ns] = build.metrics->token_ns;
    out[key.dropped_events] = build.dropped_events;
    out[key.sink_dropped_events] = build.sink_dropped_events;
    return out;
}

template <class Object, class Item, class Make>
auto
list_view(const std::vector<Item>& items, Make make) {
    if constexpr (std::is_same_v<Object, Json>) {
        auto result = array();
        result.reserve(items.size());
        for (const auto& item : items)
            result.push_back(make(item));
        return result;
    } else {
        py::list result(items.size());
        for (std::size_t i = 0; i < items.size(); ++i)
            PyList_SET_ITEM(result.ptr(), i, make(items[i]).release().ptr());
        return result;
    }
}

template <class Object>
Object
build_view(const Build& build) {
    const RecordView<Object> project(build);
    const auto& key = project.view.key;
    Object out;
    out[key.trace_id] = project.view.trace;
    out[key.build_id] = project.view.build;
    out[key.type] = "build";
    out[key.status] = status(build.error_code);
    out[key.error_code] = nonempty(build.error_code);
    out[key.start_ns] = build.start;
    out[key.duration_ns] = build.duration;
    out[key.output_bytes] = build.output_bytes;
    out[key.dropped_events] = build.dropped_events;
    out[key.sink_dropped_events] = build.sink_dropped_events;
    if (build.content_base64)
        out[key.content_base64] = *build.content_base64;
    if (build.content_omitted_bytes)
        out[key.content_omitted_bytes] = build.content_omitted_bytes;
    out[key.spans] =
        list_view<Object>(build.spans, [&](const Record& span) { return project(span, true); });
    out[key.events] =
        list_view<Object>(build.events, [&](const Record& event) { return project(event, false); });
    out[key.dependencies] =
        list_view<Object>(build.dependencies, [&](const Edge& edge) { return project(edge); });
    out[key.metrics] = metrics_view<Object>(build, key);
    return out;
}
} // namespace

py::dict
build_python(const Build& build) {
    return build_view<py::dict>(build);
}

Sink::Sink(std::size_t capacity)
    : capacity_(capacity) {
    if (capacity == 0)
        throw std::invalid_argument("sink capacity must be positive");
}

void
Sink::track() {
    if (tracked_ || retains_records())
        return;
    auto& pending = pending_sinks();
    const std::lock_guard guard(pending.mutex);
    pending.sinks.emplace(this, shared_from_this());
    tracked_ = true;
}

void
Sink::untrack() {
    if (!tracked_)
        return;
    auto& pending = pending_sinks();
    const std::lock_guard guard(pending.mutex);
    pending.sinks.erase(this);
    tracked_ = false;
}

void
Sink::evict() {
    const auto weight = queue_.front()->weight();
    weight_ -= weight;
    dropped_ += weight;
    queue_.pop_front();
}

void
Sink::submit(std::shared_ptr<Build> build) {
    const std::lock_guard guard(mutex_);
    track();
    const auto weight = build->weight();
    queue_.push_back({build});
    weight_ += weight;
    dropped_ += build->dropped_events;
    while (weight_ > capacity_)
        evict();
    build->sink_dropped_events = dropped_;
}

Batch
Sink::snapshot() const {
    const std::lock_guard guard(mutex_);
    return queue_;
}

void
Sink::clear() {
    const std::lock_guard flush_guard(flush_mutex_);
    const std::lock_guard guard(mutex_);
    queue_.clear();
    weight_ = dropped_ = 0;
    untrack();
}

std::size_t
Sink::dropped_events() const {
    const std::lock_guard guard(mutex_);
    return dropped_;
}

void
Sink::flush() {
    if (retains_records())
        return;
    const std::lock_guard flush_guard(flush_mutex_);
    Batch batch;
    {
        const std::lock_guard guard(mutex_);
        if (queue_.empty()) {
            untrack();
            return;
        }
        batch.swap(queue_);
        weight_ = 0;
    }
    try {
        export_batch(batch);
    } catch (...) {
        const std::lock_guard guard(mutex_);
        while (!batch.empty()) {
            if (batch.back().pending_signals == 0) {
                batch.pop_back();
                continue;
            }
            const auto weight = batch.back()->weight();
            if (weight <= capacity_ - weight_) {
                queue_.push_front(std::move(batch.back()));
                weight_ += weight;
            } else {
                dropped_ += weight;
            }
            batch.pop_back();
        }
        if (queue_.empty())
            untrack();
        throw;
    }
    const std::lock_guard guard(mutex_);
    if (queue_.empty())
        untrack();
}

void
flush_sinks() {
    std::vector<std::shared_ptr<Sink>> sinks;
    {
        auto& pending = pending_sinks();
        const std::lock_guard guard(pending.mutex);
        sinks.reserve(pending.sinks.size());
        for (const auto& [_, sink] : pending.sinks)
            sinks.push_back(sink);
    }
    std::exception_ptr failure;
    for (const auto& sink : sinks) {
        try {
            sink->flush();
        } catch (...) {
            if (!failure)
                failure = std::current_exception();
        }
    }
    if (failure)
        std::rethrow_exception(failure);
}

void
JSONLSink::export_batch(Batch& batch) {
    static std::mutex append_mutex;
    const std::lock_guard guard(append_mutex);
    make_parent(path_);
    std::ofstream out(path_, std::ios::binary | std::ios::app);
    out.exceptions(std::ios::badbit | std::ios::failbit);
    for (const auto& build : batch) {
        build_view<Json>(*build).dump(out);
        out.put('\n');
    }
    out.close();
}

namespace {

bool
pending(const QueuedBuild& build, Signal signal) noexcept {
    return (build.pending_signals & static_cast<unsigned>(signal)) != 0;
}

void
acknowledge(Batch& batch, Signal signal) noexcept {
    for (auto& build : batch)
        build.pending_signals &= ~static_cast<unsigned>(signal);
}

void
sqlite_check(int result, sqlite3* connection) {
    if (result != SQLITE_OK)
        throw std::runtime_error(
            std::string("SQLite telemetry: ")
            + (connection ? sqlite3_errmsg(connection) : sqlite3_errstr(result))
        );
}

void
sqlite_execute(sqlite3* connection, const char* sql) {
    sqlite_check(sqlite3_exec(connection, sql, nullptr, nullptr, nullptr), connection);
}

class Statement {
public:
    Statement(sqlite3* connection, const char* sql)
        : db_(connection),
          statement_(nullptr, sqlite3_finalize) {
        sqlite3_stmt* raw = nullptr;
        const auto status = sqlite3_prepare_v2(db_, sql, -1, &raw, nullptr);
        statement_.reset(raw);
        sqlite_check(status, db_);
    }

    template <class... Values>
    void
    write(const Values&... values) {
        int column = 1;
        (bind(column++, values), ...);
        const auto result = sqlite3_step(statement_.get());
        if (result != SQLITE_DONE)
            sqlite_check(result, db_);
        sqlite_check(sqlite3_reset(statement_.get()), db_);
        sqlite_check(sqlite3_clear_bindings(statement_.get()), db_);
    }

private:
    void
    bind(int column, std::string_view value) {
        sqlite_check(
            sqlite3_bind_text64(
                statement_.get(),
                column,
                value.data(),
                value.size(),
                SQLITE_TRANSIENT,
                SQLITE_UTF8
            ),
            db_
        );
    }

    void
    bind(int column, std::uint64_t value) {
        sqlite_check(
            sqlite3_bind_int64(statement_.get(), column, static_cast<sqlite3_int64>(value)),
            db_
        );
    }

    template <class T>
    void
    bind(int column, const std::optional<T>& value) {
        if (value)
            bind(column, *value);
        else
            sqlite_check(sqlite3_bind_null(statement_.get(), column), db_);
    }

    sqlite3* db_;
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement_;
};

constexpr auto schema = R"SQL(
    CREATE TABLE IF NOT EXISTS builds(
        trace_id TEXT PRIMARY KEY, build_id TEXT NOT NULL UNIQUE, status TEXT NOT NULL,
        start_ns INTEGER NOT NULL, duration_ns INTEGER NOT NULL, output_bytes INTEGER,
        error_code TEXT, dropped_events INTEGER NOT NULL, payload TEXT NOT NULL
    );
    CREATE TABLE IF NOT EXISTS spans(
        trace_id TEXT NOT NULL REFERENCES builds(trace_id), span_id TEXT NOT NULL,
        parent_span_id TEXT, build_id TEXT NOT NULL, node_id INTEGER, source_id TEXT,
        operation TEXT NOT NULL, name TEXT NOT NULL, status TEXT NOT NULL,
        start_ns INTEGER NOT NULL, duration_ns INTEGER NOT NULL, error_code TEXT,
        input_bytes INTEGER, output_bytes INTEGER, payload TEXT NOT NULL,
        PRIMARY KEY(trace_id,span_id)
    );
    CREATE TABLE IF NOT EXISTS events(
        trace_id TEXT NOT NULL REFERENCES builds(trace_id), span_id TEXT NOT NULL,
        parent_span_id TEXT, build_id TEXT NOT NULL, node_id INTEGER, source_id TEXT,
        operation TEXT NOT NULL, name TEXT NOT NULL, status TEXT NOT NULL,
        start_ns INTEGER NOT NULL, duration_ns INTEGER NOT NULL, error_code TEXT,
        input_bytes INTEGER, output_bytes INTEGER, payload TEXT NOT NULL,
        PRIMARY KEY(trace_id,span_id)
    );
    CREATE TABLE IF NOT EXISTS metrics(
        trace_id TEXT NOT NULL REFERENCES builds(trace_id), build_id TEXT NOT NULL,
        name TEXT NOT NULL, value INTEGER NOT NULL, PRIMARY KEY(trace_id,name)
    );
    CREATE INDEX IF NOT EXISTS spans_name ON spans(name);
    CREATE INDEX IF NOT EXISTS metrics_name ON metrics(name);
)SQL";

void
write_records(
    Statement& write,
    const Build& build,
    const std::vector<Record>& records,
    bool is_span
) {
    const RecordView<Json> project(build);
    for (const auto& record : records) {
        const auto parent = record.parent ? std::optional(hex_id(record.parent)) : std::nullopt;
        const auto node = record.node ? std::optional(record.node) : std::nullopt;
        write.write(
            build.trace_id,
            hex_id(record.id),
            parent,
            build.build_id,
            node,
            nonempty(record.source_id),
            record.operation_name(),
            record.name,
            status(record.error_code),
            record.start,
            record.duration,
            nonempty(record.error_code),
            record.get(Measure::input),
            record.get(Measure::output),
            dump(project(record, is_span))
        );
    }
}
} // namespace

void
SQLiteSink::export_batch(Batch& batch) {
    make_parent(path_);
    sqlite3* raw = nullptr;
    const auto filename = utf8_path(path_);
    const auto result = sqlite3_open_v2(
        filename.c_str(),
        &raw,
        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_PRIVATECACHE,
        nullptr
    );
    const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> connection(raw, sqlite3_close);
    sqlite_check(result, raw);
    sqlite_check(sqlite3_busy_timeout(raw, 5000), raw);
    sqlite_execute(raw, "PRAGMA foreign_keys = ON; BEGIN IMMEDIATE");
    sqlite_execute(raw, schema);
    Statement builds(raw, "INSERT OR REPLACE INTO builds VALUES(?,?,?,?,?,?,?,?,?)");
    Statement spans(raw, "INSERT OR REPLACE INTO spans VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)");
    Statement events(raw, "INSERT OR REPLACE INTO events VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)");
    Statement metrics(raw, "INSERT OR REPLACE INTO metrics VALUES(?,?,?,?)");

    for (const auto& build : batch) {
        builds.write(
            build->trace_id,
            build->build_id,
            status(build->error_code),
            build->start,
            build->duration,
            build->output_bytes,
            nonempty(build->error_code),
            build->dropped_events,
            dump(build_view<Json>(*build))
        );
        write_records(spans, *build, build->spans, true);
        write_records(events, *build, build->events, false);
        const auto values = metrics_view<Json>(*build, JsonWriter::key);
        for (const auto& item : values.object_range())
            metrics.write(
                build->trace_id,
                build->build_id,
                item.key(),
                item.value().as<std::uint64_t>()
            );
    }
    sqlite_execute(raw, "COMMIT");
}

namespace {

void
attribute(Json& attributes, std::string_view name, const Json& value) {
    if (value.is_null())
        return;
    auto item = object();
    item["key"] = name;
    auto typed = object();
    if (value.is_bool())
        typed["boolValue"] = value;
    else if (value.is_number())
        typed["intValue"] = std::to_string(value.as<std::uint64_t>());
    else
        typed["stringValue"] = value;
    item["value"] = std::move(typed);
    attributes.push_back(std::move(item));
}

Json
otlp_attributes(const Build& build, const Record& record) {
    auto attrs = array();
    attribute(attrs, "syntwine.build_id", build.build_id);
    attribute(attrs, "syntwine.operation", record.operation_name());
    attribute(attrs, "syntwine.error_code", nonempty(record.error_code));
    attribute(attrs, "syntwine.source_id", nonempty(record.source_id));
    if (record.node)
        attribute(attrs, "syntwine.node_id", record.node);
    if (record.dependency_node)
        attribute(attrs, "syntwine.dependency_node_id", record.dependency_node);
    attribute(attrs, "syntwine.input_bytes", record.get(Measure::input));
    attribute(attrs, "syntwine.output_bytes", record.get(Measure::output));
    attribute(attrs, "syntwine.characters", record.get(Measure::characters));
    attribute(attrs, "syntwine.tokens", record.get(Measure::tokens));
    attribute(attrs, "syntwine.cache_hit", record.cache_hit);
    attribute(
        attrs,
        "syntwine.discovered_dependencies",
        record.get(Measure::discovered_dependencies)
    );
    return attrs;
}

Json
otlp_span(const Build& build, const Record& record) {
    auto span = object();
    span["traceId"] = build.trace_id;
    span["spanId"] = hex_id(record.id);
    if (record.parent)
        span["parentSpanId"] = hex_id(record.parent);
    span["name"] = record.name;
    span["kind"] = 1;
    span["startTimeUnixNano"] = std::to_string(record.start);
    span["endTimeUnixNano"] = std::to_string(record.start + record.duration);
    span["flags"] = 1;
    auto state = object();
    state["code"] = record.error_code.empty() ? 1 : 2;
    span["status"] = std::move(state);
    auto attrs = otlp_attributes(build, record);
    if (!record.parent) {
        if (build.content_base64)
            attribute(attrs, "syntwine.content_base64", *build.content_base64);
        if (build.content_omitted_bytes)
            attribute(attrs, "syntwine.content_omitted_bytes", build.content_omitted_bytes);
        attribute(attrs, "syntwine.dropped_events", build.dropped_events);
        attribute(attrs, "syntwine.sink_dropped_events", build.sink_dropped_events);
    }
    span["attributes"] = std::move(attrs);
    return span;
}

Json
otlp_log(const Build& build, const Record& record) {
    auto log = object();
    log["traceId"] = build.trace_id;
    if (record.parent)
        log["spanId"] = hex_id(record.parent);
    log["timeUnixNano"] = std::to_string(record.start);
    log["severityNumber"] = record.error_code.empty() ? 9 : 17;
    auto body = object();
    body["stringValue"] = record.name;
    log["body"] = std::move(body);
    log["attributes"] = otlp_attributes(build, record);
    return log;
}

Json
otlp_records(const Batch& batch, Signal signal, std::vector<Record> Build::* field, auto encode) {
    auto records = array();
    for (const auto& build : batch) {
        if (!pending(build, signal))
            continue;
        for (const auto& record : (*build).*field)
            records.push_back(encode(*build, record));
    }
    return records;
}

Json
otlp_metrics(const Batch& batch, std::uint64_t& points_count) {
    std::map<std::string, Json> points;
    for (const auto& build : batch) {
        if (!pending(build, Signal::metrics))
            continue;
        const auto values = metrics_view<Json>(*build, JsonWriter::key);
        for (const auto& item : values.object_range()) {
            ++points_count;
            auto point = object();
            point["timeUnixNano"] = std::to_string(build->start + build->duration);
            const auto value = std::to_string(item.value().as<std::uint64_t>());
            point["asInt"] = value;
            if (!build->spans.empty()) {
                auto exemplar = object();
                exemplar["timeUnixNano"] = std::to_string(build->start + build->duration);
                exemplar["asInt"] = value;
                exemplar["traceId"] = build->trace_id;
                exemplar["spanId"] = hex_id(build->spans.front().id);
                auto exemplars = array();
                exemplars.push_back(std::move(exemplar));
                point["exemplars"] = std::move(exemplars);
            }
            auto [output, _] = points.try_emplace(std::string(item.key()), array());
            output->second.push_back(std::move(point));
        }
    }
    auto metrics = array();
    for (auto& [name, data] : points) {
        auto metric = object();
        metric["name"] = "syntwine." + name;
        metric["unit"] = name.ends_with("_ns") ? "ns" : name == "output_bytes" ? "By" : "1";
        auto gauge = object();
        gauge["dataPoints"] = std::move(data);
        metric["gauge"] = std::move(gauge);
        metrics.push_back(std::move(metric));
    }
    return metrics;
}

std::string
otlp_envelope(
    std::string_view resource_key,
    std::string_view scope_key,
    std::string_view signal_key,
    Json payload
) {
    auto scope = object();
    scope["name"] = "syntwine";
    auto scoped_payload = object();
    scoped_payload["scope"] = std::move(scope);
    scoped_payload[signal_key] = std::move(payload);
    auto scopes = array();
    scopes.push_back(std::move(scoped_payload));

    auto attrs = array();
    attribute(attrs, "service.name", "syntwine");
    auto resource = object();
    resource["attributes"] = std::move(attrs);
    auto resource_payload = object();
    resource_payload["resource"] = std::move(resource);
    resource_payload[scope_key] = std::move(scopes);
    auto resources = array();
    resources.push_back(std::move(resource_payload));

    auto request = object();
    request[resource_key] = std::move(resources);
    return dump(request);
}

std::string
signal_url(std::string_view endpoint, std::string_view signal) {
    const auto query = endpoint.find('?');
    auto base = endpoint.substr(0, query);
    while (base.ends_with('/'))
        base.remove_suffix(1);
    auto url = std::string(base) + "/v1/" + std::string(signal);
    if (query != endpoint.npos)
        url += endpoint.substr(query);
    return url;
}

bool
valid_header(std::string_view name, std::string_view value) {
    constexpr std::string_view punctuation = "!#$%&'*+-.^`_|~";
    if (name.empty() || value.find_first_of("\r\n\0", 0, 3) != value.npos)
        return false;
    for (char c : name) {
        if ((c >= '0' && c <= '9')
            || (c >= 'A' && c <= 'Z')
            || (c >= 'a' && c <= 'z')
            || punctuation.find(c) != punctuation.npos)
            continue;
        return false;
    }
    return true;
}

struct Wire {
    Signal kind;
    std::string_view route, resource, scope, items, rejected;
};

constexpr Wire
    trace_signal{Signal::traces, "traces", "resourceSpans", "scopeSpans", "spans", "rejectedSpans"};
constexpr Wire metric_signal{
    Signal::metrics,
    "metrics",
    "resourceMetrics",
    "scopeMetrics",
    "metrics",
    "rejectedDataPoints"
};
constexpr Wire log_signal{
    Signal::logs,
    "logs",
    "resourceLogs",
    "scopeLogs",
    "logRecords",
    "rejectedLogRecords"
};

struct Acknowledgement {
    std::uint64_t rejected = 0;
    std::string warning;
    bool failed = false;
};

Acknowledgement
acknowledgement(
    const Response& response,
    const Wire& wire,
    std::uint64_t sent,
    const std::string& url
) {
    if (response.code < 200 || response.code >= 300) {
        auto message = "OTLP telemetry: " + url + " returned HTTP " + std::to_string(response.code);
        // The OTLP protocol lists only these HTTP statuses as retryable.
        if (response.code == 429
            || response.code == 502
            || response.code == 503
            || response.code == 504)
            throw std::runtime_error(std::move(message));
        return {sent, std::move(message), true};
    }
    if (response.truncated)
        return {0, "OTLP telemetry: acknowledgement body exceeded 64 KiB for " + url};
    if (response.body.empty())
        return {};
    try {
        const auto body = Json::parse(response.body);
        if (!body.contains("partialSuccess"))
            return {};
        const auto& partial = body.at("partialSuccess");
        const auto count =
            partial.contains(wire.rejected) ? partial.at(wire.rejected).as<std::uint64_t>() : 0;
        const auto message =
            partial.contains("errorMessage") ? partial.at("errorMessage").as<std::string>() : "";
        if (count)
            return {
                count,
                "OTLP telemetry: "
                    + url
                    + " rejected "
                    + std::to_string(count)
                    + " records"
                    + (message.empty() ? "" : ": " + message),
                true
            };
        if (!message.empty())
            return {0, "OTLP telemetry: " + url + ": " + message};
    } catch (const jsoncons::json_exception&) {
        return {0, "OTLP telemetry: invalid JSON acknowledgement from " + url};
    }
    return {};
}
} // namespace

OTLPSink::OTLPSink(std::string endpoint, Headers headers, double timeout, std::size_t capacity)
    : Sink(capacity),
      endpoint_(std::move(endpoint)),
      headers_(std::move(headers)),
      timeout_(timeout) {
    const auto sep = endpoint_.find("://");
    if ((!endpoint_.starts_with("http://") && !endpoint_.starts_with("https://"))
        || endpoint_.find_first_of("#\r\n\0", 0, 4) != endpoint_.npos
        || endpoint_.find_first_not_of('/', sep + 3) == endpoint_.npos)
        throw std::invalid_argument("OTLP endpoint must be a base HTTP(S) URL");
    if (!std::isfinite(timeout)
        || timeout <= 0
        || std::ceil(timeout * 1000) >= static_cast<double>(std::numeric_limits<long>::max()))
        throw std::invalid_argument("OTLP timeout must be a positive finite number in seconds");
    for (const auto& [name, value] : headers_) {
        if (!valid_header(name, value))
            throw std::invalid_argument("invalid OTLP HTTP header");
    }

    auto module = py::module_::import("syntwine._http");
    auto factory = module.attr("_transport");
    transport_ = static_cast<const Transport*>(PyCapsule_GetPointer(factory.ptr(), transport_name));
    if (!transport_)
        throw py::error_already_set();
}

std::optional<std::string>
OTLPSink::last_export_warning() const {
    const std::lock_guard guard(warning_mutex_);
    return warning_;
}

void
OTLPSink::export_batch(Batch& batch) {
    auto spans = otlp_records(batch, Signal::traces, &Build::spans, otlp_span);
    auto logs = otlp_records(batch, Signal::logs, &Build::events, otlp_log);
    std::uint64_t points = 0;
    auto metrics = otlp_metrics(batch, points);
    if (spans.empty() && metrics.empty() && logs.empty())
        return;

    auto client = transport_->connect(headers_, timeout_);
    std::string failure;
    auto send = [&](const Wire& wire, Json body, std::uint64_t count) {
        if (body.empty()) {
            acknowledge(batch, wire.kind);
            return;
        }
        const auto url = signal_url(endpoint_, wire.route);
        const auto response = client->send(
            url,
            otlp_envelope(wire.resource, wire.scope, wire.items, std::move(body))
        );
        auto result = acknowledgement(response, wire, count, url);
        acknowledge(batch, wire.kind);
        if (result.rejected)
            rejected_.fetch_add(result.rejected, std::memory_order_relaxed);
        if (!result.warning.empty()) {
            const std::lock_guard guard(warning_mutex_);
            warning_ = result.warning;
        }
        if (result.failed && failure.empty())
            failure = std::move(result.warning);
    };
    const auto span_count = spans.size();
    const auto log_count = logs.size();
    send(trace_signal, std::move(spans), span_count);
    send(metric_signal, std::move(metrics), points);
    send(log_signal, std::move(logs), log_count);
    if (!failure.empty())
        throw std::runtime_error(std::move(failure));
}
} // namespace syntwine::telemetry
