#pragma once

#include "syntwine/detail/core/budget.hpp"
#include "syntwine/detail/core/core.hpp"

#include <forward_list>

namespace syntwine {

// String operands are borrowed from the declaration. Decimal immediates
// have stable addresses in the instruction pool. The output is per call.
struct Program {
    std::vector<std::string_view> spans;
    std::size_t visits = 0, depth = 0;
    std::size_t bytes = 0, characters = 0;
    std::vector<std::size_t> offsets;
    std::forward_list<std::string> decimals;

    bool
    fits(const Budget& budget) const noexcept {
        return !budget.tokens
               && (!budget.bytes || bytes <= *budget.bytes)
               && (!budget.characters || characters <= *budget.characters);
    }
};

const Program& lower(const Node& root, bool counting);

// A closed, linear graph needs only an output cursor per evaluation. Traced
// builds, callbacks and diagnostics always use the general graph interpreter.
class LinearSession {
public:
    explicit LinearSession(const Program& program)
        : code_(program) {}

    py::bytes run() const;

private:
    const Program& code_;
};

} // namespace syntwine
