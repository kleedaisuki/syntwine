#pragma once

#include "syntwine/detail/core/core.hpp"

namespace syntwine {

void bind_markdown(py::module_&);
py::handle markdown_literal(const Node& node);
MD markdown_codeblock(const Source&, std::string language);
Bytes markdown_squish(const Bytes& source);

} // namespace syntwine
