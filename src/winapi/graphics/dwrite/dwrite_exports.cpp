// SPDX-License-Identifier: LGPL-2.1-only
#include "winapi/graphics/dwrite/dwrite_internal.hpp"
#include "winapi/graphics/dwrite/dwrite_switches.hpp"

#include "capsule/vfs/vfs.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/graphics/dwrite/font_backend.hpp"
#include "winapi/graphics/gdi32/gdi32.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <sys/stat.h>
#include <iomanip>
#include <iterator>
#include <limits>
#include <sstream>
#include <string_view>
#include <unistd.h>
#include <utility>

namespace vitreo::winapi::inline dwrite {
namespace {

// Every interface method, not just the ones with hand-written diagnostics, so
// a caller that stops mid-sequence shows its last successful call.
bool dwrite_call_trace_enabled() {
    return switches::dwrite::dwrite_calls.enabled();
}

/// Every export runs serialized on the manager (invoke_serialized).
void dwrite_serialized(void* wctx, HostCall inner, Marshaler& m) {
    static_cast<DWriteManager*>(wctx)->invoke_serialized(inner, m);
}

constexpr ExportRow<DWriteManager> kDWriteFactoryExports[] = {
    row<DWriteManager, &DWriteManager::impl_DWriteCreateFactory>("DWriteCreateFactory", 0, 12),
    // DWriteCore.dll exports DWriteCoreCreateFactory with the same
    // (factoryType, iid, factory**) contract as DWriteCreateFactory.
    row<DWriteManager, &DWriteManager::impl_DWriteCreateFactory>("DWriteCoreCreateFactory", 0, 12),
    row<DWriteManager, &DWriteManager::impl_QueryInterface>("_DWrite_QueryInterface", 0, 12),
    row<DWriteManager, &DWriteManager::impl_AddRef>("_DWrite_AddRef", 0, 4),
    row<DWriteManager, &DWriteManager::impl_Release>("_DWrite_Release", 0, 4),
};

/// The _DWrite_* entries registered after the NotImpl/ReturnZero families.
constexpr ExportRow<DWriteManager> kDWriteMethodExports[] = {
    row<DWriteManager, &DWriteManager::impl_GetSystemFontCollection>("_DWrite_GetSystemFontCollection", 0, 12),
    row<DWriteManager, &DWriteManager::impl_CreateCustomFontCollection>("_DWrite_CreateCustomFontCollection", 0, 20),
    row<DWriteManager, &DWriteManager::impl_RegisterFontCollectionLoader>("_DWrite_RegisterFontCollectionLoader", 0, 8),
    row<DWriteManager, &DWriteManager::impl_UnregisterFontCollectionLoader>("_DWrite_UnregisterFontCollectionLoader", 0, 8),
    row<DWriteManager, &DWriteManager::impl_CreateFontFileReference>("_DWrite_CreateFontFileReference", 0, 16),
    row<DWriteManager, &DWriteManager::impl_CreateCustomFontFileReference>("_DWrite_CreateCustomFontFileReference", 0, 20),
    row<DWriteManager, &DWriteManager::impl_RegisterFontFileLoader>("_DWrite_RegisterFontFileLoader", 0, 8),
    row<DWriteManager, &DWriteManager::impl_UnregisterFontFileLoader>("_DWrite_UnregisterFontFileLoader", 0, 8),
    row<DWriteManager, &DWriteManager::impl_GetGdiInterop>("_DWrite_GetGdiInterop", 0, 8),
    row<DWriteManager, &DWriteManager::impl_CreateRenderingParams>("_DWrite_CreateRenderingParams", 0, 8),
    row<DWriteManager, &DWriteManager::impl_CreateMonitorRenderingParams>("_DWrite_CreateMonitorRenderingParams", 0, 12),
    row<DWriteManager, &DWriteManager::impl_CreateTypography>("_DWrite_CreateTypography", 0, 8),
    row<DWriteManager, &DWriteManager::impl_CreateTextAnalyzer>("_DWrite_CreateTextAnalyzer", 0, 8),
    row<DWriteManager, &DWriteManager::impl_TypographyAddFontFeature>("_DWrite_TypographyAddFontFeature", 0, 12),
    row<DWriteManager, &DWriteManager::impl_TypographyGetFontFeatureCount>("_DWrite_TypographyGetFontFeatureCount", 0, 4),
    row<DWriteManager, &DWriteManager::impl_TypographyGetFontFeature>("_DWrite_TypographyGetFontFeature", 0, 12),
    row<DWriteManager, &DWriteManager::impl_AnalyzerAnalyzeScript>("_DWrite_AnalyzerAnalyzeScript", 0, 20),
    row<DWriteManager, &DWriteManager::impl_AnalyzerAnalyzeBidi>("_DWrite_AnalyzerAnalyzeBidi", 0, 20),
    row<DWriteManager, &DWriteManager::impl_AnalyzerAnalyzeNumberSubstitution>("_DWrite_AnalyzerAnalyzeNumberSubstitution", 0, 20),
    row<DWriteManager, &DWriteManager::impl_AnalyzerAnalyzeLineBreakpoints>("_DWrite_AnalyzerAnalyzeLineBreakpoints", 0, 20),
    row<DWriteManager, &DWriteManager::impl_AnalyzerGetGlyphs>("_DWrite_AnalyzerGetGlyphs", 0, 72),
    row<DWriteManager, &DWriteManager::impl_AnalyzerGetGlyphPlacements>("_DWrite_AnalyzerGetGlyphPlacements", 0, 76),
    row<DWriteManager, &DWriteManager::impl_AnalyzerGetGdiCompatibleGlyphPlacements>("_DWrite_AnalyzerGetGdiCompatibleGlyphPlacements", 0, 88),
    row<DWriteManager, &DWriteManager::impl_RenderingParamsGetGamma>("_DWrite_RenderingParamsGetGamma", 0, 4),
    row<DWriteManager, &DWriteManager::impl_RenderingParamsGetEnhancedContrast>("_DWrite_RenderingParamsGetEnhancedContrast", 0, 4),
    row<DWriteManager, &DWriteManager::impl_RenderingParamsGetClearTypeLevel>("_DWrite_RenderingParamsGetClearTypeLevel", 0, 4),
    row<DWriteManager, &DWriteManager::impl_RenderingParamsGetPixelGeometry>("_DWrite_RenderingParamsGetPixelGeometry", 0, 4),
    row<DWriteManager, &DWriteManager::impl_RenderingParamsGetRenderingMode>("_DWrite_RenderingParamsGetRenderingMode", 0, 4),
    // IDWriteGdiInterop slots 3-5: x86 stdcall bytes include `this`.
    row<DWriteManager, &DWriteManager::impl_GdiCreateFontFromLogfont>("_DWrite_GdiCreateFontFromLOGFONT", 0, 12),
    row<DWriteManager, &DWriteManager::impl_GdiConvertFontToLogfont>("_DWrite_GdiConvertFontToLOGFONT", 0, 16),
    row<DWriteManager, &DWriteManager::impl_GdiConvertFontFaceToLogfont>("_DWrite_GdiConvertFontFaceToLOGFONT", 0, 12),
    row<DWriteManager, &DWriteManager::impl_GdiCreateFontFaceFromHdc>("_DWrite_GdiCreateFontFaceFromHdc", 0, 12),
    row<DWriteManager, &DWriteManager::impl_CreateGlyphRunAnalysis>("_DWrite_CreateGlyphRunAnalysis", 0, 36),
    row<DWriteManager, &DWriteManager::impl_CreateGlyphRunAnalysis2>("_DWrite_CreateGlyphRunAnalysis2", 0, 40),
    row<DWriteManager, &DWriteManager::impl_AnalysisGetAlphaTextureBounds>("_DWrite_AnalysisGetAlphaTextureBounds", 0, 12),
    row<DWriteManager, &DWriteManager::impl_AnalysisCreateAlphaTexture>("_DWrite_AnalysisCreateAlphaTexture", 0, 20),
    row<DWriteManager, &DWriteManager::impl_AnalysisGetAlphaBlendParams>("_DWrite_AnalysisGetAlphaBlendParams", 0, 20),
    row<DWriteManager, &DWriteManager::impl_GetSystemFontFallback>("_DWrite_GetSystemFontFallback", 0, 8),
    row<DWriteManager, &DWriteManager::impl_CreateFontFallbackBuilder>("_DWrite_CreateFontFallbackBuilder", 0, 8),
    row<DWriteManager, &DWriteManager::impl_GetSystemFontSet>("_DWrite_GetSystemFontSet", 0, 8),
    row<DWriteManager, &DWriteManager::impl_GetFontDownloadQueue>("_DWrite_GetFontDownloadQueue", 0, 8),
    row<DWriteManager, &DWriteManager::impl_FontSetGetFontCount>("_DWrite_FontSetGetFontCount", 0, 4),
    row<DWriteManager, &DWriteManager::impl_FontSetGetMatchingFontsFamily>("_DWrite_FontSetGetMatchingFontsFamily", 0, 24),
    row<DWriteManager, &DWriteManager::impl_FontSetGetMatchingFontsProperties>("_DWrite_FontSetGetMatchingFontsProperties", 0, 16),
    row<DWriteManager, &DWriteManager::impl_FallbackBuilderAddMapping>("_DWrite_FallbackBuilderAddMapping", 0, 36),
    row<DWriteManager, &DWriteManager::impl_FallbackBuilderAddMappings>("_DWrite_FallbackBuilderAddMappings", 0, 8),
    row<DWriteManager, &DWriteManager::impl_FallbackBuilderCreateFontFallback>("_DWrite_FallbackBuilderCreateFontFallback", 0, 8),
    row<DWriteManager, &DWriteManager::impl_DownloadQueueIsEmpty>("_DWrite_DownloadQueueIsEmpty", 0, 4),
    row<DWriteManager, &DWriteManager::impl_DownloadQueueBeginDownload>("_DWrite_DownloadQueueBeginDownload", 0, 8),
    row<DWriteManager, &DWriteManager::impl_DownloadQueueGetGenerationCount>("_DWrite_DownloadQueueGetGenerationCount", 0, 4),
    row<DWriteManager, &DWriteManager::impl_CreateNumberSubstitution>("_DWrite_CreateNumberSubstitution", 0, 20),
    row<DWriteManager, &DWriteManager::impl_FallbackMapCharacters>("_DWrite_FallbackMapCharacters", 0, 48),
    row<DWriteManager, &DWriteManager::impl_GetFontFamilyCount>("_DWrite_GetFontFamilyCount", 0, 4),
    row<DWriteManager, &DWriteManager::impl_GetFontFamily>("_DWrite_GetFontFamily", 0, 12),
    row<DWriteManager, &DWriteManager::impl_FindFamilyName>("_DWrite_FindFamilyName", 0, 16),
    row<DWriteManager, &DWriteManager::impl_FamilyGetFontCount>("_DWrite_FamilyGetFontCount", 0, 4),
    row<DWriteManager, &DWriteManager::impl_FamilyGetFont>("_DWrite_FamilyGetFont", 0, 12),
    row<DWriteManager, &DWriteManager::impl_FamilyGetNames>("_DWrite_FamilyGetNames", 0, 8),
    row<DWriteManager, &DWriteManager::impl_GetFirstMatchingFont>("_DWrite_GetFirstMatchingFont", 0, 20),
    row<DWriteManager, &DWriteManager::impl_FontGetFamily>("_DWrite_FontGetFamily", 0, 8),
    row<DWriteManager, &DWriteManager::impl_FontGetWeight>("_DWrite_FontGetWeight", 0, 4),
    row<DWriteManager, &DWriteManager::impl_FontGetStretch>("_DWrite_FontGetStretch", 0, 4),
    row<DWriteManager, &DWriteManager::impl_FontGetStyle>("_DWrite_FontGetStyle", 0, 4),
    row<DWriteManager, &DWriteManager::impl_FontIsSymbolFont>("_DWrite_FontIsSymbolFont", 0, 4),
    row<DWriteManager, &DWriteManager::impl_FontGetFaceNames>("_DWrite_FontGetFaceNames", 0, 8),
    row<DWriteManager, &DWriteManager::impl_FontGetSimulations>("_DWrite_FontGetSimulations", 0, 4),
    row<DWriteManager, &DWriteManager::impl_FontGetMetrics>("_DWrite_FontGetMetrics", 0, 8),
    row<DWriteManager, &DWriteManager::impl_FontCreateFontFace>("_DWrite_FontCreateFontFace", 0, 8),
    row<DWriteManager, &DWriteManager::impl_FaceGetType>("_DWrite_FaceGetType", 0, 4),
    row<DWriteManager, &DWriteManager::impl_FaceGetFiles>("_DWrite_FaceGetFiles", 0, 12),
    row<DWriteManager, &DWriteManager::impl_FaceGetIndex>("_DWrite_FaceGetIndex", 0, 4),
    row<DWriteManager, &DWriteManager::impl_FaceGetSimulations>("_DWrite_FaceGetSimulations", 0, 4),
    row<DWriteManager, &DWriteManager::impl_FaceIsSymbolFont>("_DWrite_FaceIsSymbolFont", 0, 4),
    row<DWriteManager, &DWriteManager::impl_FaceGetMetrics>("_DWrite_FaceGetMetrics", 0, 8),
    row<DWriteManager, &DWriteManager::impl_FaceGetGlyphCount>("_DWrite_FaceGetGlyphCount", 0, 4),
    row<DWriteManager, &DWriteManager::impl_FaceGetDesignGlyphMetrics>("_DWrite_FaceGetDesignGlyphMetrics", 0, 20),
    row<DWriteManager, &DWriteManager::impl_FaceGetGdiCompatibleGlyphMetrics>("_DWrite_FaceGetGdiCompatibleGlyphMetrics", 0, 36),
    row<DWriteManager, &DWriteManager::impl_FaceGetGdiCompatibleGlyphAdvances>("_DWrite_FaceGetGdiCompatibleGlyphAdvances", 0, 36),
    row<DWriteManager, &DWriteManager::impl_FaceGetGdiCompatibleMetrics>("_DWrite_FaceGetGdiCompatibleMetrics", 0, 20),
    row<DWriteManager, &DWriteManager::impl_FaceGetGdiCompatibleMetrics1>("_DWrite_FaceGetGdiCompatibleMetrics1", 0, 20),
    row<DWriteManager, &DWriteManager::impl_FontGetInformationalStrings>("_DWrite_FontGetInformationalStrings", 0, 16),
    row<DWriteManager, &DWriteManager::impl_CreateFontFace>("_DWrite_CreateFontFace", 0, 28),
    row<DWriteManager, &DWriteManager::impl_FaceGetFontAxisValueCount>("_DWrite_FaceGetFontAxisValueCount", 0, 4),
    row<DWriteManager, &DWriteManager::impl_FaceGetFontAxisValues>("_DWrite_FaceGetFontAxisValues", 0, 12),
    row<DWriteManager, &DWriteManager::impl_FaceHasVariations>("_DWrite_FaceHasVariations", 0, 4),
    row<DWriteManager, &DWriteManager::impl_FaceGetFontResource>("_DWrite_FaceGetFontResource", 0, 8),
    row<DWriteManager, &DWriteManager::impl_ResourceGetFontFile>("_DWrite_ResourceGetFontFile", 0, 8),
    row<DWriteManager, &DWriteManager::impl_ResourceGetFontFaceIndex>("_DWrite_ResourceGetFontFaceIndex", 0, 4),
    row<DWriteManager, &DWriteManager::impl_ResourceGetFontAxisCount>("_DWrite_ResourceGetFontAxisCount", 0, 4),
    row<DWriteManager, &DWriteManager::impl_ResourceGetDefaultFontAxisValues>("_DWrite_ResourceGetDefaultFontAxisValues", 0, 12),
    row<DWriteManager, &DWriteManager::impl_ResourceGetFontAxisRanges>("_DWrite_ResourceGetFontAxisRanges", 0, 12),
    row<DWriteManager, &DWriteManager::impl_ResourceGetFontAxisAttributes>("_DWrite_ResourceGetFontAxisAttributes", 0, 8),
    row<DWriteManager, &DWriteManager::impl_ResourceGetAxisNames>("_DWrite_ResourceGetAxisNames", 0, 12),
    row<DWriteManager, &DWriteManager::impl_ResourceGetAxisValueNameCount>("_DWrite_ResourceGetAxisValueNameCount", 0, 8),
    row<DWriteManager, &DWriteManager::impl_ResourceGetAxisValueNames>("_DWrite_ResourceGetAxisValueNames", 0, 20),
    row<DWriteManager, &DWriteManager::impl_ResourceCreateFontFace>("_DWrite_ResourceCreateFontFace", 0, 20),
    row<DWriteManager, &DWriteManager::impl_FaceGetGlyphIndices>("_DWrite_FaceGetGlyphIndices", 0, 16),
    row<DWriteManager, &DWriteManager::impl_FaceTryGetFontTable>("_DWrite_FaceTryGetFontTable", 0, 24),
    row<DWriteManager, &DWriteManager::impl_FaceReleaseFontTable>("_DWrite_FaceReleaseFontTable", 0, 8),
    row<DWriteManager, &DWriteManager::impl_FaceGetGlyphRunOutline>("_DWrite_FaceGetGlyphRunOutline", 0, 36),
    row<DWriteManager, &DWriteManager::impl_FaceGetMetrics1>("_DWrite_FaceGetMetrics1", 0, 8),
    row<DWriteManager, &DWriteManager::impl_FaceGetCaretMetrics>("_DWrite_FaceGetCaretMetrics", 0, 8),
    row<DWriteManager, &DWriteManager::impl_FaceGetUnicodeRanges>("_DWrite_FaceGetUnicodeRanges", 0, 16),
    row<DWriteManager, &DWriteManager::impl_FaceGetDesignGlyphAdvances>("_DWrite_FaceGetDesignGlyphAdvances", 0, 20),
    row<DWriteManager, &DWriteManager::impl_FaceGetKerningPairAdjustments>("_DWrite_FaceGetKerningPairAdjustments", 0, 16),
    row<DWriteManager, &DWriteManager::impl_FaceGetRecommendedRenderingMode>("_DWrite_FaceGetRecommendedRenderingMode", 0, 24),
    row<DWriteManager, &DWriteManager::impl_FaceGetRecommendedRenderingMode1>("_DWrite_FaceGetRecommendedRenderingMode1", 0, 36),
    row<DWriteManager, &DWriteManager::impl_FaceGetRecommendedRenderingMode2>("_DWrite_FaceGetRecommendedRenderingMode2", 0, 44),
    row<DWriteManager, &DWriteManager::impl_FaceGetWeight>("_DWrite_FaceGetWeight", 0, 4),
    row<DWriteManager, &DWriteManager::impl_FaceGetStretch>("_DWrite_FaceGetStretch", 0, 4),
    row<DWriteManager, &DWriteManager::impl_FaceGetStyle>("_DWrite_FaceGetStyle", 0, 4),
    row<DWriteManager, &DWriteManager::impl_FaceGetPanose>("_DWrite_FaceGetPanose", 0, 8),
    row<DWriteManager, &DWriteManager::impl_FaceGetFamilyNames>("_DWrite_FaceGetFamilyNames", 0, 8),
    row<DWriteManager, &DWriteManager::impl_FaceGetFaceNames>("_DWrite_FaceGetFaceNames", 0, 8),
    row<DWriteManager, &DWriteManager::impl_FaceGetFamilyNamesLocale>("_DWrite_FaceGetFamilyNamesLocale", 0, 12),
    row<DWriteManager, &DWriteManager::impl_FaceGetFaceNamesLocale>("_DWrite_FaceGetFaceNamesLocale", 0, 12),
    row<DWriteManager, &DWriteManager::impl_FaceGetInformationalStrings>("_DWrite_FaceGetInformationalStrings", 0, 16),
    row<DWriteManager, &DWriteManager::impl_FaceHasCharacter>("_DWrite_FaceHasCharacter", 0, 8),
    row<DWriteManager, &DWriteManager::impl_FaceIsLocal>("_DWrite_FaceIsLocal", 0, 8),
    row<DWriteManager, &DWriteManager::impl_FaceAreLocal>("_DWrite_FaceAreLocal", 0, 20),
    row<DWriteManager, &DWriteManager::impl_FaceEquals>("_DWrite_FaceEquals", 0, 8),
    row<DWriteManager, &DWriteManager::impl_StringsGetCount>("_DWrite_StringsGetCount", 0, 4),
    row<DWriteManager, &DWriteManager::impl_StringsFindLocaleName>("_DWrite_StringsFindLocaleName", 0, 16),
    row<DWriteManager, &DWriteManager::impl_StringsGetLocaleNameLength>("_DWrite_StringsGetLocaleNameLength", 0, 12),
    row<DWriteManager, &DWriteManager::impl_StringsGetLocaleName>("_DWrite_StringsGetLocaleName", 0, 16),
    row<DWriteManager, &DWriteManager::impl_StringsGetStringLength>("_DWrite_StringsGetStringLength", 0, 12),
    row<DWriteManager, &DWriteManager::impl_StringsGetString>("_DWrite_StringsGetString", 0, 16),
    row<DWriteManager, &DWriteManager::impl_FileGetReferenceKey>("_DWrite_FileGetReferenceKey", 0, 12),
    row<DWriteManager, &DWriteManager::impl_FileGetLoader>("_DWrite_FileGetLoader", 0, 8),
    row<DWriteManager, &DWriteManager::impl_FileAnalyze>("_DWrite_FileAnalyze", 0, 20),
    row<DWriteManager, &DWriteManager::impl_LocalLoaderGetPathLength>("_DWrite_LocalLoaderGetPathLength", 0, 16),
    row<DWriteManager, &DWriteManager::impl_LocalLoaderGetPath>("_DWrite_LocalLoaderGetPath", 0, 20),
    row<DWriteManager, &DWriteManager::impl_LocalLoaderGetLastWriteTime>("_DWrite_LocalLoaderGetLastWriteTime", 0, 16),
    row<DWriteManager, &DWriteManager::impl_LocalLoaderCreateStreamFromKey>("_DWrite_LocalLoaderCreateStreamFromKey", 0, 16),
    row<DWriteManager, &DWriteManager::impl_StreamReadFileFragment>("_DWrite_StreamReadFileFragment", 0, 28),
    row<DWriteManager, &DWriteManager::impl_StreamReleaseFileFragment>("_DWrite_StreamReleaseFileFragment", 0, 8),
    row<DWriteManager, &DWriteManager::impl_StreamGetFileSize>("_DWrite_StreamGetFileSize", 0, 8),
    row<DWriteManager, &DWriteManager::impl_StreamGetLastWriteTime>("_DWrite_StreamGetLastWriteTime", 0, 8),
    row<DWriteManager, &DWriteManager::impl_CreateTextFormat>("_DWrite_CreateTextFormat", 0, 36),
    row<DWriteManager, &DWriteManager::impl_CreateTextLayout>("_DWrite_CreateTextLayout", 0, 28),
    row<DWriteManager, &DWriteManager::impl_CreateGdiCompatibleTextLayout>("_DWrite_CreateGdiCompatibleTextLayout", 0, 40),
    row<DWriteManager, &DWriteManager::impl_CreateEllipsisTrimmingSign>("_DWrite_CreateEllipsisTrimmingSign", 0, 12),
};

} // namespace

DllExports create_dwrite_thunks(DWriteManager& manager) {
    DllExports exports;
    append_rows(exports, kDWriteFactoryExports, manager);
    const auto add_not_impl = [&exports, &manager](
                                  std::string name, u16 stdcall_bytes) {
        exports.entries.push_back({std::move(name), 0,
            [&manager, argument_count = static_cast<u32>(
                           stdcall_bytes / sizeof(u32))](
                Marshaler& m) {
                manager.impl_NotImpl(m, argument_count);
            },
            stdcall_bytes});
    };
    for (const u32 arg_count : DWRITE_NOT_IMPL_ARG_COUNTS) {
        add_not_impl(
            "_DWrite_NotImpl" + std::to_string(arg_count),
            static_cast<u16>(arg_count * sizeof(u32)));
    }
    for (const u32 arg_count : DWRITE_RETURN_ZERO_ARG_COUNTS) {
        exports.entries.push_back(
            {"_DWrite_ReturnZero" + std::to_string(arg_count), 0,
             [&manager](Marshaler& m) { manager.impl_ReturnZero(m); },
             static_cast<u16>(arg_count * sizeof(u32))});
    }
    append_rows(exports, kDWriteMethodExports, manager);
    // Text objects: one thunk per slot (IUnknown slots use the shared ones),
    // stdcall byte counts from dwrite_text_contract.inc.
    const auto add_text = [&](const char* prefix, const auto& methods,
                              DWriteManager::TextInterface kind) {
        for (u32 slot = 3; slot < std::size(methods); ++slot) {
            exports.entries.push_back({std::string(prefix) + std::to_string(slot), 0,
                [&manager, kind, slot](Marshaler& m) { manager.text_method(m, kind, slot); },
                methods[slot].bytes});
        }
    };
    add_text("_DWrite_TextFormat_", dwrite_text_contract::text_format_methods,
             DWriteManager::TextInterface::Format);
    add_text("_DWrite_TextLayout_", dwrite_text_contract::text_layout_methods,
             DWriteManager::TextInterface::Layout);
    add_text("_DWrite_InlineObject_", dwrite_text_contract::inline_object_methods,
             DWriteManager::TextInterface::InlineObject);
    wrap_each(exports, &dwrite_serialized, &manager, &wrap_every_entry);
    if (dwrite_call_trace_enabled()) {
        // Per-entry state (the name), so a closure per entry; `handler` is an
        // ExportHandler, whatever backs the entry.
        for (auto& entry : exports.entries) {
            entry.handler = [name = entry.name, handler = entry.handler](
                                Marshaler& m) {
                dwrite_diag_printf("[dwrite-call] %s self=0x%llx\n",
                                   name.c_str(),
                                   static_cast<unsigned long long>(
                                       m.arg_ptr(0)));
                handler(m);
            };
        }
    }
    return exports;
}

} // namespace vitreo::winapi::dwrite
