#pragma once

#include <pybind11/pybind11.h>

#include <concepts>
#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace syntwine {

class ByteStorage;

template <class Tag>
class Buffer;

using Bytes = Buffer<struct BytesTag>;
using Utf8 = Buffer<struct Utf8Tag>;

enum class Edge { prefix, suffix };

Bytes join_bytes(std::vector<Bytes> parts, std::optional<Bytes> separator);

template <class Tag>
class Buffer {
public:
    explicit Buffer(std::string bytes, std::optional<std::size_t> characters = {});
    static Buffer
    from_python_bytes(pybind11::bytes value, std::optional<std::size_t> characters = {})
    requires std::same_as<Tag, BytesTag>;
    static Buffer from_python_text(pybind11::handle value)
    requires std::same_as<Tag, Utf8Tag>;

    template <class Other>
    explicit Buffer(const Buffer<Other>& buffer)
        : storage_(buffer.storage_) {}

    std::size_t size() const noexcept;
    std::optional<std::size_t> characters(std::optional<std::string_view> output = {}) const;
    // Both accessors force contiguous storage. A view can be a slice
    // of an immutable input, so it need not end in a NUL byte.
    std::string_view view() const;
    const std::string& data() const;
    Bytes slice(std::size_t offset, std::size_t count) const;
    pybind11::bytes to_bytes() const;
    bool segmented() const noexcept;
    void copy_to(std::span<char> destination) const;
    std::string edge(Edge side, std::size_t limit) const;
    bool matches(Edge side, const Buffer& other) const;

    bool
    same_storage(const Buffer& other) const noexcept {
        return storage_ == other.storage_;
    }

private:
    explicit Buffer(std::shared_ptr<const ByteStorage> storage)
        : storage_(std::move(storage)) {}

    template <class>
    friend class Buffer;
    friend class ByteStorage;
    friend Bytes join_bytes(std::vector<Bytes>, std::optional<Bytes>);
    std::shared_ptr<const ByteStorage> storage_;
};

} // namespace syntwine
