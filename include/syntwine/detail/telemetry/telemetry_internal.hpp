#pragma once

#include "syntwine/detail/telemetry/http.hpp"
#include "syntwine/detail/telemetry/telemetry.hpp"

#include <array>
#include <atomic>
#include <deque>
#include <filesystem>
#include <map>
#include <mutex>
#include <vector>

namespace syntwine::telemetry {

inline constexpr std::size_t default_capacity = 65536;
inline constexpr std::size_t default_max_events = 16384;

enum class Measure : unsigned { input, output, characters, tokens, discovered_dependencies, count };

struct Record {
    std::string_view name, source_id, operation, error_code;
    std::uint64_t id = 0, parent = 0, node = 0, start = 0, duration = 0;
    // Share one presence mask; every size_t value, including zero, is valid.
    std::array<std::size_t, static_cast<unsigned>(Measure::count)> counts{};
    unsigned present = 0;

    void
    set(Measure field, std::optional<std::size_t> value) noexcept {
        const auto i = static_cast<unsigned>(field);
        const auto bit = 1u << i;
        if (value) {
            counts[i] = *value;
            present |= bit;
        } else
            present &= ~bit;
    }

    std::optional<std::size_t>
    get(Measure field) const noexcept {
        const auto i = static_cast<unsigned>(field);
        return (present & (1u << i)) ? std::optional(counts[i]) : std::nullopt;
    }

    std::optional<bool> cache_hit;
    std::uint64_t dependency_node = 0;

    std::string_view
    operation_name() const noexcept {
        return operation.empty() ? name : operation;
    }
};

struct Edge {
    std::uint64_t parent, child;
    bool discovered;
};

struct Metrics {
    std::uint64_t cache_hits = 0, nodes = 0, native_ns = 0, python_ns = 0, token_ns = 0;
};

// Only the active writer updates this table. A collision replaces a hint,
// never a label: compare the full spelling before reuse.
template <class T>
struct RecentLabels {
    std::array<T, 32> slots{};

    T&
    operator[](std::string_view value) noexcept {
        if (value.empty())
            return slots.front();
        const auto first = static_cast<unsigned char>(value.front());
        const auto last = static_cast<unsigned char>(value.back());
        return slots[(value.size() * 17 + first + last) % slots.size()];
    }
};

struct Build {
    // Stable storage for all dynamic record strings. The envelope can outlive
    // the graph, cross threads, and flush without a GIL.
    std::vector<std::unique_ptr<char[]>> labels;
    std::string trace_id, build_id;
    std::string_view error_code;
    std::uint64_t start = 0, duration = 0;
    std::optional<std::size_t> output_bytes;
    std::optional<std::string> content_base64;
    std::size_t content_omitted_bytes = 0, dropped_events = 0, sink_dropped_events = 0;
    std::vector<Record> spans, events;
    std::vector<Edge> dependencies;
    std::optional<Metrics> metrics;

    std::size_t
    weight() const noexcept {
        return 1 + spans.size() - !spans.empty() + events.size() + dependencies.size();
    }
};

inline void
write_hex(char* out, std::uint64_t value) noexcept {
    constexpr std::string_view digits = "0123456789abcdef";
    for (int i = 15; i >= 0; --i, value >>= 4)
        out[i] = digits[value & 15];
}

pybind11::dict build_python(const Build& build);

enum class Signal : unsigned { traces = 1, metrics = 2, logs = 4 };

struct QueuedBuild {
    std::shared_ptr<const Build> build;
    unsigned pending_signals = 7;

    const Build*
    operator->() const noexcept {
        return build.get();
    }

    const Build&
    operator*() const noexcept {
        return *build;
    }
};

using Batch = std::deque<QueuedBuild>;

class Sink : public std::enable_shared_from_this<Sink> {
public:
    explicit Sink(std::size_t capacity);
    virtual ~Sink() = default;

    std::size_t
    capacity() const noexcept {
        return capacity_;
    }

    std::size_t dropped_events() const;
    void submit(std::shared_ptr<Build> build);
    void flush();
    Batch snapshot() const;
    void clear();

protected:
    virtual bool
    retains_records() const noexcept {
        return false;
    }

    virtual void export_batch(Batch&) = 0;

private:
    void evict();
    void track();
    void untrack();

    const std::size_t capacity_;
    mutable std::mutex mutex_;
    std::mutex flush_mutex_;
    Batch queue_;
    std::size_t weight_ = 0, dropped_ = 0;
    bool tracked_ = false;
};

class MemorySink final : public Sink {
public:
    using Sink::Sink;

private:
    bool
    retains_records() const noexcept override {
        return true;
    }

    void
    export_batch(Batch&) override {}
};

class JSONLSink final : public Sink {
public:
    JSONLSink(std::filesystem::path path, std::size_t capacity)
        : Sink(capacity),
          path_(std::move(path)) {}

    const std::filesystem::path&
    path() const noexcept {
        return path_;
    }

private:
    void export_batch(Batch& batch) override;
    std::filesystem::path path_;
};

class SQLiteSink final : public Sink {
public:
    SQLiteSink(std::filesystem::path path, std::size_t capacity)
        : Sink(capacity),
          path_(std::move(path)) {}

    const std::filesystem::path&
    path() const noexcept {
        return path_;
    }

private:
    void export_batch(Batch& batch) override;
    std::filesystem::path path_;
};

class OTLPSink final : public Sink {
public:
    using Headers = Http::Headers;
    OTLPSink(std::string endpoint, Headers headers, double timeout, std::size_t capacity);

    const std::string&
    endpoint() const noexcept {
        return endpoint_;
    }

    double
    timeout() const noexcept {
        return timeout_;
    }

    std::uint64_t
    rejected_records() const noexcept {
        return rejected_.load(std::memory_order_relaxed);
    }

    std::optional<std::string> last_export_warning() const;

private:
    void export_batch(Batch& batch) override;
    std::string endpoint_;
    Headers headers_;
    const Transport* transport_;
    double timeout_;
    std::atomic<std::uint64_t> rejected_ = 0;
    mutable std::mutex warning_mutex_;
    std::optional<std::string> warning_;
};

void flush_sinks();

} // namespace syntwine::telemetry
