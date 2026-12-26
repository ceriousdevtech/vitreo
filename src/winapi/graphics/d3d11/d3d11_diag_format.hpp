// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file d3d11_diag_format.hpp
/// @brief Which D3D11 diagnostic formats the skip tally counts, decided at
///        compile time for a string-literal format.
///
/// d3d11_diag and pipeline_diag run on every Map, Unmap and draw with the
/// trace off; their only work then is d3d11_skip_stat, which counts the
/// formats that report a skipped draw, a REJECT, a failure or an
/// UNIMPLEMENTED case. Classifying a format at run time meant a probe of the
/// process-wide site table per call, and that table's line was a cache miss
/// on the RHI thread's hot path (~76 ns per Unmap in D3D11FrameBench). Every
/// call site passes a literal, so the classification is a constant there:
/// the d3d11_diag / pipeline_diag macros pass it as a template argument, and
/// a format that is not a skip format never reaches the table.

namespace vitreo::winapi::inline d3d11 {

namespace diag_format_detail {
[[nodiscard]] constexpr bool contains(const char* text, const char* word) {
    for (; *text != '\0'; ++text) {
        const char* a = text;
        const char* b = word;
        while (*b != '\0' && *a == *b) {
            ++a;
            ++b;
        }
        if (*b == '\0') return true;
    }
    return false;
}
}  // namespace diag_format_detail

/// True when d3d11_skip_stat counts @p format: it reports a skipped draw, a
/// REJECT, a failure or an UNIMPLEMENTED case.
[[nodiscard]] constexpr bool diag_format_is_skip(const char* format) {
    return format != nullptr &&
           (diag_format_detail::contains(format, "skipped") ||
            diag_format_detail::contains(format, "REJECT") ||
            diag_format_detail::contains(format, "failed") ||
            diag_format_detail::contains(format, "UNIMPLEMENTED"));
}

static_assert(diag_format_is_skip("Draw skipped: no context state"));
static_assert(diag_format_is_skip("render pass creation failed rt=0x%llx"));
static_assert(diag_format_is_skip("[vitreo] UNIMPLEMENTED d3d11!X"));
static_assert(diag_format_is_skip("REJECT x"));
static_assert(!diag_format_is_skip("Unmap buffer=0x%llx bytes=%u -> zero-copy"));

}  // namespace vitreo::winapi::d3d11

/// The first argument of a diagnostic macro's argument list (its format).
#define VITREO_D3D11_DIAG_FORMAT(format, ...) format
