#include "syntwine/detail/core/core.hpp"

#include "syntwine/detail/core/drain.hpp"
#include "syntwine/detail/platform/utf8.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstring>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <unordered_map>

namespace syntwine {
namespace {

constexpr auto unknown = std::numeric_limits<std::size_t>::max();
constexpr auto invalid = unknown - 1;

// Subviews retain a single contiguous root; an external root owns an exact
// bytes/str object. Native consumers can drop the last view with the GIL released.
struct Window {
    std::string_view bytes;
    std::shared_ptr<const ByteStorage> root;
    PyObject* owner = nullptr;
    mutable std::once_flag copied;

    Window(std::string_view view, std::shared_ptr<const ByteStorage> storage)
        : bytes(view),
          root(std::move(storage)) {}

    Window(std::string_view view, py::handle object)
        : bytes(view),
          owner(Py_NewRef(object.ptr())) {}

    ~Window() {
        if (!owner)
            return;
        if (PyGILState_Check()) {
            Py_DECREF(owner);
            return;
        }
        py::gil_scoped_acquire gil;
        Py_DECREF(owner);
    }
};

struct Join {
    std::vector<Bytes> parts;
    std::optional<Bytes> separator;
    std::size_t size;
    mutable const Join* next_free = nullptr;
};

struct Cursor {
    const Join* join;
    std::size_t index = 0;
    bool gap = false;

    const Bytes*
    next(Edge side) noexcept {
        if (index == join->parts.size())
            return nullptr;
        if (gap) {
            gap = false;
            return &*join->separator;
        }
        gap = join->separator.has_value();
        const auto i = index++;
        return &join->parts[side == Edge::prefix ? i : join->parts.size() - i - 1];
    }
};

struct Walk {
    Cursor current;
    std::vector<Cursor> parents;

    const Bytes*
    next(Edge side) {
        while (true) {
            if (const auto* part = current.next(side))
                return part;
            if (parents.empty())
                return nullptr;
            current = parents.back();
            parents.pop_back();
        }
    }

    void
    descend(const Join* child) {
        parents.push_back(current);
        current = Cursor{child};
    }
};

// A slice of a UTF-8 stream consists of up to three continuation bytes,
// complete scalars, and at most one unfinished scalar. Only the two fringes
// participate in the next join. An invalid interior cannot be repaired.
struct Scalars {
    std::size_t count = 0;
    std::string leading, trailing;

    bool
    complete() const noexcept {
        return leading.empty() && trailing.empty();
    }

    bool
    split(std::string_view bytes) {
        while (!bytes.empty() && (bytes.front() & 0xc0) == 0x80) {
            if (leading.size() == 3)
                return false;
            leading.push_back(bytes.front());
            bytes.remove_prefix(1);
        }
        for (std::size_t i = 1; i <= std::min<std::size_t>(bytes.size(), 3); ++i) {
            const auto first = static_cast<unsigned char>(bytes[bytes.size() - i]);
            if ((first & 0xc0) == 0x80)
                continue;
            if (first >= 0xc2 && first <= 0xf4 && std::size_t(std::countl_one(first)) > i) {
                trailing = bytes.substr(bytes.size() - i);
                bytes.remove_suffix(i);
            }
            break;
        }
        auto n = utf8_characters(bytes);
        if (n)
            count = *n;
        return n.has_value();
    }

    bool
    append(const Scalars& next) {
        if (!trailing.empty()) {
            trailing += next.leading;
            if (utf8_characters(trailing) == 1)
                ++count;
            else
                return trailing.size() < 4 && !next.count && next.trailing.empty();
        } else if (!next.leading.empty()) {
            if (count || leading.size() + next.leading.size() > 3)
                return false;
            leading += next.leading;
        }
        count += next.count;
        trailing = next.trailing;
        return true;
    }
};

struct Destination {
    char* start;
    std::size_t used = 0;

    void
    append(std::string_view bytes) {
        std::memcpy(start + used, bytes.data(), bytes.size());
        used += bytes.size();
    }

    std::size_t
    size() const noexcept {
        return used;
    }

    const char*
    data() const noexcept {
        return start;
    }
};

std::size_t
joined_size(const std::vector<Bytes>& parts, std::size_t separator) {
    const auto limit = std::string{}.max_size();
    const auto gaps = parts.size() - 1;
    if (separator > limit / gaps)
        throw std::length_error("joined document exceeds maximum string length");
    auto size = gaps * separator;
    for (const auto& part : parts) {
        const auto n = part.size();
        if (n > limit - size)
            throw std::length_error("joined document exceeds maximum string length");
        size += n;
    }
    return size;
}

} // namespace

// Only an evaluation owns deferred joins. A consumer asking for contiguous
// bytes collapses its own root, leaving memoized children intact. Flat leaves
// can be shared across builds; their UTF-8 property is a deterministic fact.
class ByteStorage {
public:
    ByteStorage(std::string bytes, std::optional<std::size_t> characters)
        : bytes_(std::move(bytes)),
          count_(characters.value_or(unknown)) {}

    explicit ByteStorage(Join parts)
        : join_(new Join(std::move(parts))) {}

    explicit ByteStorage(std::unique_ptr<Window> window, std::size_t count = unknown)
        : window_(std::move(window)),
          count_(count) {}

    std::size_t
    size() const noexcept {
        return join_ ? join_->size : flat().size();
    }

    std::string_view
    view() const {
        return join_ ? std::string_view(data()) : flat();
    }

    py::bytes
    to_bytes() const {
        if (window_ && window_->owner && PyBytes_CheckExact(window_->owner))
            return py::reinterpret_borrow<py::bytes>(window_->owner);
        return py::bytes(view());
    }

    static Bytes
    slice(const std::shared_ptr<const ByteStorage>& storage, std::size_t offset, std::size_t n) {
        const auto text = storage->view().substr(offset, n);
        if (text.size() == storage->size())
            return Bytes(storage);
        if (text.size() <= 32)
            return Bytes(std::string(text));
        auto& window = storage->window_;
        auto root = window && window->root ? window->root : storage;
        return Bytes(
            std::make_shared<const ByteStorage>(std::make_unique<Window>(text, std::move(root)))
        );
    }

    const std::string&
    data() const {
        if (join_) {
            std::string output;
            output.reserve(join_->size);
            flatten(output);
            bytes_ = std::move(output);
            join_.reset();
        } else if (window_)
            std::call_once(window_->copied, [&] { bytes_.assign(window_->bytes); });
        return bytes_;
    }

    bool
    segmented() const noexcept {
        return join_ != nullptr;
    }

    void
    copy_to(std::span<char> destination) const {
        if (destination.size() != size())
            throw std::length_error("output buffer has the wrong size");
        Destination output{destination.data()};
        if (join_) {
            // Many short fragments favor one vectorized scan of the destination.
            const auto summarize = join_->parts.size() <= size() / 128
                                   && count_.load(std::memory_order_relaxed) == unknown;
            flatten(output, summarize);
        } else {
            output.append(flat());
        }
    }

    std::string
    edge(Edge side, std::size_t limit) const {
        const auto n = std::min(limit, size());
        std::string result(n, '\0');
        visit_edge(side, n, [&](std::size_t offset, std::string_view chunk) {
            std::memcpy(result.data() + offset, chunk.data(), chunk.size());
            return true;
        });
        return result;
    }

    bool
    matches(Edge side, const ByteStorage& other) const {
        if (other.size() > size())
            return false;
        if (&other == this)
            return true;
        const auto expected = other.view();
        return visit_edge(side, expected.size(), [&](std::size_t offset, std::string_view chunk) {
            return expected.substr(offset, chunk.size()) == chunk;
        });
    }

    std::optional<std::size_t>
    characters(std::optional<std::string_view> output = {}) const {
        auto n = count_.load(std::memory_order_relaxed);
        if (n != unknown)
            return n == invalid ? std::nullopt : std::optional(n);
        if (join_ && !output)
            n = joined_count();
        else
            n = utf8_characters(output.value_or(flat())).value_or(invalid);
        count_.store(n, std::memory_order_relaxed);
        return n == invalid ? std::nullopt : std::optional(n);
    }

private:
    std::string_view
    flat() const noexcept {
        return window_ ? window_->bytes : std::string_view(bytes_);
    }

    template <class Visitor>
    bool
    visit_edge(Edge side, std::size_t count, Visitor visit) const {
        auto remaining = count;
        auto consume = [&](std::string_view bytes) {
            const auto n = std::min(remaining, bytes.size());
            const auto offset = side == Edge::prefix ? count - remaining : remaining - n;
            remaining -= n;
            return visit(offset, bytes.substr(side == Edge::prefix ? 0 : bytes.size() - n, n));
        };
        if (!join_)
            return consume(flat());
        Walk walk{{join_.get()}, {}};
        while (remaining) {
            const auto& source = *walk.next(side)->storage_;
            if (source.join_)
                walk.descend(source.join_.get());
            else if (!consume(source.flat()))
                return false;
        }
        return true;
    }

    template <class Output>
    void
    flatten(Output& output, bool summarize = false) const {
        std::size_t sum = 0;
        auto append = [&](const ByteStorage& source, std::string_view bytes) {
            output.append(bytes);
            if (!summarize)
                return;
            if (const auto n = source.characters())
                sum += *n;
            else
                summarize = false; // A scalar may straddle a seam; scan the full output.
        };
        std::unordered_map<const Join*, std::size_t> offsets;
        Walk walk{{join_.get()}, {}};
        while (const auto* part = walk.next(Edge::prefix)) {
            const auto& source = *part->storage_;
            const auto* child = source.join_.get();
            if (!child) {
                append(source, source.flat());
                continue;
            }
            // Joins form a DAG. At a second occurrence its first copy is
            // already complete in the destination, even for nested doubling.
            const auto [pos, first] = offsets.try_emplace(child, output.size());
            if (!first) {
                append(source, std::string_view(output.data() + pos->second, child->size));
                continue;
            }
            walk.descend(child);
        }
        if (summarize)
            count_.store(sum, std::memory_order_relaxed);
    }

    std::size_t
    joined_count() const {
        struct Frame {
            const ByteStorage* source;
            Cursor cursor{source->join_.get()};
            Scalars total{};
        };

        // Postorder, not recursive: a post stream can be much deeper than
        // the dependency graph. Complete subtrees retain just their count.
        std::vector<Frame> parents;
        std::unordered_map<const ByteStorage*, Scalars> partial;
        Frame frame{this};
        for (;;) {
            auto& total = frame.total;
            const auto* part = frame.cursor.next(Edge::prefix);
            if (!part) {
                if (parents.empty())
                    return total.complete() ? total.count : invalid;
                if (total.complete())
                    frame.source->count_.store(total.count, std::memory_order_relaxed);
                else
                    partial.emplace(frame.source, total);
                if (!parents.back().total.append(total))
                    return invalid;
                frame = std::move(parents.back());
                parents.pop_back();
                continue;
            }
            const auto* child = part->storage_.get();
            auto n = child->count_.load(std::memory_order_relaxed);
            if (n == unknown && !child->join_)
                n = child->characters().value_or(invalid);
            if (n < invalid) {
                if (n && !total.trailing.empty())
                    return invalid;
                total.count += n;
            } else if (const auto it = partial.find(child); it != partial.end()) {
                if (!total.append(it->second))
                    return invalid;
            } else if (child->join_) {
                parents.push_back(std::move(frame));
                frame = Frame{child};
            } else {
                auto& piece = partial[child];
                if (!piece.split(child->flat()) || !total.append(piece))
                    return invalid;
            }
        }
    }

    mutable std::string bytes_;
    mutable std::unique_ptr<const Join, Drain> join_;
    std::unique_ptr<const Window> window_;
    mutable std::atomic<std::size_t> count_{unknown};
};

template <class Tag>
Buffer<Tag>::Buffer(std::string bytes, std::optional<std::size_t> characters)
    : storage_(std::make_shared<const ByteStorage>(std::move(bytes), characters)) {}

template <class Tag>
Buffer<Tag>
Buffer<Tag>::from_python_bytes(py::bytes value, std::optional<std::size_t> characters)
requires std::same_as<Tag, BytesTag> {
    if (!PyBytes_CheckExact(value.ptr()))
        return Buffer(value.cast<std::string>());
    const std::string_view bytes(
        PyBytes_AS_STRING(value.ptr()),
        static_cast<std::size_t>(PyBytes_GET_SIZE(value.ptr()))
    );
    return Buffer(
        std::make_shared<const ByteStorage>(
            std::make_unique<Window>(bytes, value),
            characters.value_or(unknown)
        )
    );
}

namespace {

template <class Unit>
std::optional<Bytes>
encoded(std::span<const Unit> input) {
    const auto size = encoded_length(input);
    auto bytes = py::reinterpret_steal<py::bytes>(
        PyBytes_FromStringAndSize(nullptr, static_cast<Py_ssize_t>(size))
    );
    if (!bytes)
        throw py::error_already_set();
    const auto used = encode_scalars(input, PyBytes_AS_STRING(bytes.ptr()));
    if (!used || used != size)
        return std::nullopt; // CPython supplies the original strict encoding diagnostic.
    return Bytes::from_python_bytes(std::move(bytes), input.size());
}

std::optional<Bytes>
wide_text(PyObject* value, std::size_t n) {
    if (PyUnicode_KIND(value) == PyUnicode_1BYTE_KIND)
        return encoded<std::uint8_t>({PyUnicode_1BYTE_DATA(value), n});
    if (PyUnicode_KIND(value) == PyUnicode_2BYTE_KIND)
        return encoded<std::uint16_t>({PyUnicode_2BYTE_DATA(value), n});
    return encoded<std::uint32_t>({PyUnicode_4BYTE_DATA(value), n});
}

} // namespace

template <class Tag>
Buffer<Tag>
Buffer<Tag>::from_python_text(py::handle value)
requires std::same_as<Tag, Utf8Tag> {
    const auto n = static_cast<std::size_t>(PyUnicode_GET_LENGTH(value.ptr()));
    if (n >= 256
        && n <= PY_SSIZE_T_MAX / 4
        && !PyUnicode_IS_ASCII(value.ptr())
        && PyUnicode_CheckExact(value.ptr())) {
        if (auto wide = wide_text(value.ptr(), n))
            return Buffer(*wide);
    }
    const auto text = python_utf8(value);
    if (text.size() <= 32 || !PyUnicode_CheckExact(value.ptr()))
        return Buffer(std::string(text), n);
    return Buffer(std::make_shared<const ByteStorage>(std::make_unique<Window>(text, value), n));
}

template <class Tag>
std::size_t
Buffer<Tag>::size() const noexcept {
    return storage_->size();
}

template <class Tag>
std::string_view
Buffer<Tag>::view() const {
    return storage_->view();
}

template <class Tag>
Bytes
Buffer<Tag>::slice(std::size_t offset, std::size_t count) const {
    return ByteStorage::slice(storage_, offset, count);
}

template <class Tag>
py::bytes
Buffer<Tag>::to_bytes() const {
    return storage_->to_bytes();
}

template <class Tag>
const std::string&
Buffer<Tag>::data() const {
    return storage_->data();
}

template <class Tag>
std::optional<std::size_t>
Buffer<Tag>::characters(std::optional<std::string_view> output) const {
    return storage_->characters(output);
}

template <class Tag>
bool
Buffer<Tag>::segmented() const noexcept {
    return storage_->segmented();
}

template <class Tag>
void
Buffer<Tag>::copy_to(std::span<char> destination) const {
    storage_->copy_to(destination);
}

template <class Tag>
std::string
Buffer<Tag>::edge(Edge side, std::size_t limit) const {
    return storage_->edge(side, limit);
}

template <class Tag>
bool
Buffer<Tag>::matches(Edge side, const Buffer& other) const {
    return storage_->matches(side, *other.storage_);
}

template class Buffer<BytesTag>;
template class Buffer<Utf8Tag>;

Bytes
join_bytes(std::vector<Bytes> parts, std::optional<Bytes> separator) {
    if (parts.empty())
        return Bytes("", 0);
    if (parts.size() == 1)
        return std::move(parts.front());
    if (separator && !separator->size())
        separator.reset();
    const auto size = joined_size(parts, separator ? separator->size() : 0);
    if (size == 0)
        return Bytes("", 0);
    // Keep short edits in one chunk. Below a KiB, copying costs less than
    // retaining a chain of tiny allocations and walking it at publication.
    if (size <= 1024) {
        const auto gap = separator ? separator->view() : std::string_view{};
        std::string output;
        output.reserve(size);
        output.append(parts.front().view());
        for (std::size_t i = 1; i < parts.size(); ++i)
            output.append(gap).append(parts[i].view());
        return Bytes(std::move(output));
    }
    return Bytes(
        std::make_shared<const ByteStorage>(Join{std::move(parts), std::move(separator), size})
    );
}

} // namespace syntwine
