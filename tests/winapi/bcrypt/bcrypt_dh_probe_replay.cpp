// SPDX-License-Identifier: LGPL-2.1-only
/// @file bcrypt_dh_probe_replay.cpp
/// @brief Compiles oracle/bcrypt_dh_probe.c unchanged against the replay
/// shim (probe_shim/, -fshort-wchar; see tests/CMakeLists.txt) so
/// test_bcrypt_ecc.cpp can run the Windows DH probe in-process and diff its
/// output with the probe's Windows .expected files.
#include "windows.h"
#undef main
#define main bcrypt_dh_probe_main
#include "oracle/bcrypt_dh_probe.c"
