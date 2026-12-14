#include "syntwine/detail/platform/utf8.hpp"

#include <simdutf.h>

namespace syntwine {

std::size_t
encoded_length(std::span<const std::uint8_t> input) noexcept {
    return simdutf::utf8_length_from_latin1(
        reinterpret_cast<const char*>(input.data()),
        input.size()
    );
}

std::size_t
encoded_length(std::span<const std::uint16_t> input) noexcept {
    return simdutf::utf8_length_from_utf16(
        reinterpret_cast<const char16_t*>(input.data()),
        input.size()
    );
}

std::size_t
encoded_length(std::span<const std::uint32_t> input) noexcept {
    return simdutf::utf8_length_from_utf32(
        reinterpret_cast<const char32_t*>(input.data()),
        input.size()
    );
}

std::size_t
encode_scalars(std::span<const std::uint8_t> input, char* output) noexcept {
    return simdutf::convert_latin1_to_utf8(
        reinterpret_cast<const char*>(input.data()),
        input.size(),
        output
    );
}

std::size_t
encode_scalars(std::span<const std::uint16_t> input, char* output) noexcept {
    // PEP 393 stores one code point per unit. Even adjacent high and low
    // surrogates are two invalid scalars, never a UTF-16 pair.
    unsigned surrogate = 0;
    for (const auto c : input)
        surrogate |= (c & 0xf800) == 0xd800;
    if (surrogate)
        return 0;
    return simdutf::convert_valid_utf16_to_utf8(
        reinterpret_cast<const char16_t*>(input.data()),
        input.size(),
        output
    );
}

std::size_t
encode_scalars(std::span<const std::uint32_t> input, char* output) noexcept {
    return simdutf::convert_utf32_to_utf8(
        reinterpret_cast<const char32_t*>(input.data()),
        input.size(),
        output
    );
}

std::optional<std::size_t>
utf8_characters(std::string_view input) noexcept {
    // Dispatch and SIMD tail handling cost more than decoding tiny fragments directly.
    if (input.size() >= 32) {
        const auto result = simdutf::validate_utf8_with_counts(input.data(), input.size());
        if (result.error != simdutf::SUCCESS)
            return std::nullopt;
        return result.utf32_length();
    }

    std::size_t count = 0;
    for (std::size_t i = 0; i < input.size(); ++count) {
        const auto first = static_cast<unsigned char>(input[i++]);
        if (first < 0x80)
            continue;
        if (first < 0xc2 || first > 0xf4)
            return std::nullopt;
        const unsigned tail = first < 0xe0 ? 1 : first < 0xf0 ? 2 : 3;
        if (input.size() - i < tail)
            return std::nullopt;
        const auto second = static_cast<unsigned char>(input[i]);
        if ((first == 0xe0 && second < 0xa0)
            || (first == 0xed && second >= 0xa0)
            || (first == 0xf0 && second < 0x90)
            || (first == 0xf4 && second >= 0x90))
            return std::nullopt;
        for (unsigned j = 0; j < tail; ++j)
            if ((static_cast<unsigned char>(input[i++]) & 0xc0) != 0x80)
                return std::nullopt;
    }
    return count;
}

} // namespace syntwine
