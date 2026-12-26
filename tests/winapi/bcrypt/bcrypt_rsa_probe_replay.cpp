// SPDX-License-Identifier: LGPL-2.1-only
/// @file bcrypt_rsa_probe_replay.cpp
/// @brief Compiles oracle/bcrypt_rsa_probe.c unchanged against the replay
/// shim (probe_shim/, -fshort-wchar; see tests/CMakeLists.txt) so
/// test_bcrypt_ecc.cpp can run the Windows RSA probe in-process and diff its
/// output with tests/oracle_data/bcrypt_rsa_probe{64,32}.expected.
#include "windows.h"
#undef main
#define main bcrypt_rsa_probe_main
#include "oracle/bcrypt_rsa_probe.c"
