#pragma once

#include "syntwine/detail/core/core.hpp"

namespace syntwine {

Literal literal_source(py::bytes value);
Text text_source(py::str value);
bool wide_text_input(const Node& node) noexcept;
std::optional<std::size_t>
emit_literal(const Node& node, Program& code, std::vector<std::string_view>& spans, bool joined);
void bind_text(py::module_& module);

} // namespace syntwine
