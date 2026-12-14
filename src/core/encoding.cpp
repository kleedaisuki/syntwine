#include "syntwine/detail/core/core.hpp"

#include "syntwine/detail/platform/parallel.hpp"
#include "syntwine/detail/platform/tokenizer.hpp"
#include "syntwine/detail/platform/utf8.hpp"

#include <algorithm>
#include <array>
#include <span>

namespace syntwine {
namespace {

// A worker publishes its own count next to the read-only slice boundaries.
// Keep another worker's writes off the same cache line.
struct alignas(64) Range {
    std::size_t start, offset;
    std::size_t width = 0, tokens = 0;
};

struct Encoded {
    Bytes bytes;
    std::size_t tokens;
};

// A grain has a fixed input extent even if it contains no usable token
// boundary. The offset is relative to that grain until the prefix sum.
template <class Unit>
Range
measure(std::span<const Unit> input, std::size_t first, std::size_t end) {
    const auto grain = input.subspan(first, end - first);
    const auto width = encoded_length(grain);
    if (!first)
        return {0, 0, width};
    for (unsigned i = 0; i < 64; ++i) {
        const auto at = first + i;
        if (token_boundary(input[at - 1], input[at]))
            return {at, encoded_length(grain.first(i)), width};
    }
    return {std::string_view::npos, 0, width};
}

template <class Unit>
std::optional<Encoded>
transcode(std::span<const Unit> input, std::string_view encoding) {
    const auto lanes = detail::parallelism();
    if (lanes < 2 || (input.size() < 16384 && !detail::pool_ready()))
        return {};
    constexpr unsigned slices = 10;
    std::array<Range, slices * detail::dispatch::max_lanes + 1> ranges;
    // Small ranges keep a resident team occupied. As the input grows,
    // amortize each search and each scanner tail over more characters.
    const auto short_jobs = std::min<std::size_t>(lanes * 4, input.size() / 144);
    const auto long_jobs = std::min<std::size_t>(lanes * slices, input.size() / 384);
    const auto tasks = static_cast<unsigned>(std::max(short_jobs, long_jobs));
    const auto step = input.size() / tasks;
    {
        py::gil_scoped_release release;
        detail::parallel_for(tasks, [&](unsigned i) {
            const auto end = i + 1 == tasks ? input.size() : (i + 1) * step;
            ranges[i] = measure(input, i * step, end);
        });
    }

    // Drop an unproven cut, not its bytes. The next valid range starts at
    // the sum of all previous grain widths plus its own local prefix.
    std::size_t bytes = 0;
    unsigned size = 0;
    for (unsigned i = 0; i < tasks; ++i) {
        const auto& range = ranges[i];
        const auto offset = bytes + range.offset;
        bytes += range.width;
        if (range.start != std::string_view::npos)
            ranges[size++] = {range.start, offset};
    }
    if (size <= 1)
        return {};
    ranges[size] = {input.size(), bytes};
    auto result = py::reinterpret_steal<py::bytes>(
        PyBytes_FromStringAndSize(nullptr, static_cast<Py_ssize_t>(ranges[size].offset))
    );
    if (!result)
        throw py::error_already_set();
    auto* out = PyBytes_AS_STRING(result.ptr());
    {
        py::gil_scoped_release release;
        detail::parallel_for(size, [&](unsigned i) {
            auto& current = ranges[i];
            const auto start = current.start;
            const auto count = ranges[i + 1].start - start;
            auto* dst = out + current.offset;
            const auto written = encode_scalars(input.subspan(start, count), dst);
            if (written == ranges[i + 1].offset - current.offset)
                current.tokens = token_count_serial({dst, written}, encoding);
        });
    }
    std::size_t total = 0;
    for (unsigned i = 0; i < size; ++i) {
        if (!ranges[i].tokens)
            return {};
        total += ranges[i].tokens;
    }
    return Encoded{Bytes::from_python_bytes(std::move(result), input.size()), total};
}

std::optional<Encoded>
count_text(PyObject* value, PyObject* tokenizer) {
    if (!PyUnicode_CheckExact(value)
        || !PyUnicode_CheckExact(tokenizer)
        || !PyUnicode_IS_ASCII(tokenizer)
        || PyUnicode_IS_ASCII(value))
        return {};
    const auto n = static_cast<std::size_t>(PyUnicode_GET_LENGTH(value));
    if (n < wide_count_min || n > PY_SSIZE_T_MAX / 4)
        return {};
    const auto name = python_utf8(tokenizer);
    if (PyUnicode_KIND(value) == PyUnicode_1BYTE_KIND)
        return transcode<std::uint8_t>({PyUnicode_1BYTE_DATA(value), n}, name);
    if (PyUnicode_KIND(value) == PyUnicode_2BYTE_KIND)
        return transcode<std::uint16_t>({PyUnicode_2BYTE_DATA(value), n}, name);
    return transcode<std::uint32_t>({PyUnicode_4BYTE_DATA(value), n}, name);
}

} // namespace

Utf8
Session::encode_text(py::handle input) {
    // At a direct text terminal the encoded input is also the entire final
    // output. Count only at certified cuts; a transformed text, trace or
    // Python tokenizer must observe the ordinary serialization boundary.
    if (!trace_ && active() == root_ && !tokenizer_.is_none()) {
        try {
            if (auto encoded = count_text(input.ptr(), tokenizer_.ptr())) {
                last_token_count_ = encoded->tokens;
                last_token_bytes_ = encoded->bytes;
                return Utf8(encoded->bytes);
            }
        } catch (const std::exception&) {
            // The serial path reports encoding and token errors in budget order.
        }
    }
    return Utf8::from_python_text(input);
}

} // namespace syntwine
