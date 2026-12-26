#pragma once

#include "winapi/core/thunk_registry.hpp"
#include "winapi/fwd.hpp"

#include <functional>
#include <vector>

namespace vitreo::winapi::inline shlwapi {

/// Appends StrPBrk, PathFindFileName, PathStripPath, PathGetDriveNumber,
/// PathCompactPathEx, PathCompactPath, PathRelativePathTo, PathIsPrefix,
/// PathMakePretty, PathAddExtension, StrToInt, StrToIntEx,
/// StrToInt64Ex, StrRChr, StrRChrI, StrStr, StrStrI, PathRemoveBackslash,
/// PathRemoveExtension, PathSkipRoot and PathRemoveArgs (A and W), StrStrNW and StrStrNIW to
/// the SHLWAPI exports. Behaviour Learn leaves open is measured by
/// tools/oracle_probe/shlwapi_path_extras_probe.c,
/// tools/oracle_probe/shlwapi_str_extras_probe.c and
/// tools/oracle_probe/shlwapi_format_path_probe.c.
void add_shlwapi_path_extras(DllExports& exports);

/// The process's GDI, which PathCompactPath measures text with (set once at
/// process start; without it PathCompactPath fails with FALSE and a one-time
/// UNIMPLEMENTED line).
void set_shlwapi_gdi(GdiManager* gdi);

/// The text measurements PathCompactPath makes on its DC (measured with
/// tools/oracle_probe/shlwapi_compact_trace_probe.c): the extent of a run
/// of path units (GetTextExtentPoint), and how many leading units of a run
/// fit in a pixel budget (GetGlyphIndices + GetTextExtentExPointI's nFit,
/// which reports every unit as fitting when the budget is negative).
struct CompactPathMeasure {
    std::function<i32(const std::vector<u16>&)> extent;
    std::function<usize(const std::vector<u16>&, i32 max_extent)> fit;
};

/// PathCompactPath's in-place edit of @p buffer, which holds the path
/// (@p length units), its terminator and whatever follows in the caller's
/// buffer. Returns how many leading units of @p buffer may have been
/// written (0 when the path already fits in @p dx).
usize compact_path_in_place(std::vector<u16>& buffer, usize length, i32 dx,
                            const CompactPathMeasure& measure);

} // namespace vitreo::winapi::shlwapi
