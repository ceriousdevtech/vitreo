// SPDX-License-Identifier: LGPL-2.1-only
/// @file update_resource_probe_replay.cpp
/// @brief Compiles the probe program update_resource_probe.c unchanged
/// against update_resource_shim/ (-fshort-wchar; see tests/CMakeLists.txt) so
/// test_update_resource.cpp can run the Windows probe against Vitreo and diff
/// its output with the probe's Windows .expected files.
#include "windows.h"
#define memset update_resource_probe_memset
#define memcpy update_resource_probe_memcpy
#include "update_resource_probe.c"
#undef memset
#undef memcpy

void run_update_resource_probe() { probe_main(); }
