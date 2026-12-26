// SPDX-License-Identifier: LGPL-2.1-only

#pragma once

/// @file hang_dump_sections.hpp
/// @brief Subsystem contributions to the process hang dump.

#include <cstdio>

namespace vitreo::diagnostics {

/// Register a subsystem's section for future dumps.
void register_hang_dump_section(void (*section)(std::FILE*));

/// Write registered sections to stderr and the optional file, in registration
/// order. The callbacks run outside signal context and the registry lock.
void write_hang_dump_sections(std::FILE* additional_output);

}  // namespace vitreo::diagnostics
