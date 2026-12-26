// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
/// @file crt_ctype_l.hpp
/// @brief The C-locale `_l` character functions and their locale-free twins
///        (_isctype_l, isleadbyte, _isleadbyte_l, _toupper, _tolower,
///        _toupper_l, _tolower_l, _towupper_l, _towlower_l), _free_locale,
///        __lconv_init, the case-insensitive multibyte compares (_mbsicmp,
///        _mbsnicmp, _mbsnbicmp), _mbslen and _ltow.
///
/// Every behaviour here is measured on Windows 10.0.26200 msvcrt.dll and
/// ucrtbase.dll, x86 and x64: tests/winapi/msvcrt/oracle/crt_m1c_probe.c.

#include "winapi/core/thunk_registry.hpp"

namespace vitreo::winapi::inline msvcrt {

class CrtMemoryManager;

DllExports create_crt_ctype_l_thunks(CrtMemoryManager& mem_mgr);

} // namespace vitreo::winapi::msvcrt
