#pragma once

#include <cstddef>
#include <filesystem>
#include <string_view>

namespace syntwine {

inline constexpr std::size_t wide_count_min = 2048;

void set_tokenizer_data_dir(std::filesystem::path directory);
// Input has already been checked by utf8_characters().
std::size_t token_count(std::string_view utf8, std::string_view encoding);

// A certified boundary lets a transcoder count each validated range on
// the worker that produced it. A negative answer leaves the range intact.
bool token_boundary(char32_t left, char32_t right) noexcept;
std::size_t token_count_serial(std::string_view utf8, std::string_view encoding);

} // namespace syntwine
