#pragma once

#include <filesystem>
#include <optional>
#include <span>
#include <system_error>

namespace syntwine {

struct SourceReadError : std::system_error {
    explicit SourceReadError(const char* operation, int number)
        : std::system_error(number, std::generic_category(), operation),
          action(operation) {}

    const char* action;
};

class InputFile {
public:
    explicit InputFile(const std::filesystem::path& path);
    InputFile(const InputFile&) = delete;
    InputFile& operator=(const InputFile&) = delete;
    ~InputFile();

    std::size_t size_hint() const noexcept;
    // Fill the destination or stop at EOF, even for pipes and short reads.
    std::size_t read(std::span<char> destination) const;
    // When the whole file fits, the parallel reader can also supply a
    // validated UTF-8 count. Other paths leave validation to the consumer.
    std::size_t read(std::span<char> destination, std::optional<std::size_t>& characters) const;

private:
    int handle_;
};

} // namespace syntwine
