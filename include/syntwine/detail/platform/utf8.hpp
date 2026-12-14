#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace syntwine {

std::optional<std::size_t> utf8_characters(std::string_view input) noexcept;
std::size_t encoded_length(std::span<const std::uint8_t> input) noexcept;
std::size_t encoded_length(std::span<const std::uint16_t> input) noexcept;
std::size_t encoded_length(std::span<const std::uint32_t> input) noexcept;
std::size_t encode_scalars(std::span<const std::uint8_t> input, char* output) noexcept;
std::size_t encode_scalars(std::span<const std::uint16_t> input, char* output) noexcept;
std::size_t encode_scalars(std::span<const std::uint32_t> input, char* output) noexcept;

} // namespace syntwine
