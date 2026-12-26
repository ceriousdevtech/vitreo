// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
// DLL registry part: Direct2D, dwrite.dll and DWriteCore.dll

#include "dll_registry_internal.hpp"

#include <cstdio>
#include <string>
#include <utility>

namespace vitreo::cli {

namespace {

// Direct2D: DPI provider, DWrite link, d2d1.dll registration and binding.
void register_d2d1_dll(RuntimeContext& ctx, winapi::ThunkRegistry& reg) {
    ctx.d2d1_mgr.set_dpi_provider([&ctx] {
        const float dpi = static_cast<float>(ctx.u32_ext_mgr.system_dpi());
        return std::pair<float, float>{dpi, dpi};
    });
    ctx.d2d1_mgr.set_dwrite(&ctx.dwrite_mgr);
    const auto d2d_registered = reg.register_dll(
        "d2d1.dll", winapi::create_d2d1_thunks(ctx.d2d1_mgr));
    if (d2d_registered.is_err() || !ctx.d2d1_mgr.bind_thunks(reg)) {
        std::fprintf(stderr, "[vitreo] Direct2D thunk binding failed\n");
    }
}

[[nodiscard]] GuestAddr address_or_zero(const VResult<GuestAddr>& result) {
    return result.is_ok() ? result.value() : GuestAddr{0};
}

/// dwrite.dll factory, analyzer, rendering-params, fallback and family thunk lookups.
struct DWriteFactoryThunkLookups {
    VResult<GuestAddr> query_interface;
    VResult<GuestAddr> add_ref;
    VResult<GuestAddr> release;
    VResult<GuestAddr> get_system_font_collection;
    VResult<GuestAddr> create_custom_font_collection;
    VResult<GuestAddr> register_font_collection_loader;
    VResult<GuestAddr> unregister_font_collection_loader;
    VResult<GuestAddr> create_font_file_reference;
    VResult<GuestAddr> create_custom_font_file_reference;
    VResult<GuestAddr> register_font_file_loader;
    VResult<GuestAddr> unregister_font_file_loader;
    VResult<GuestAddr> get_gdi_interop;
    VResult<GuestAddr> create_rendering_params;
    VResult<GuestAddr> create_monitor_rendering_params;
    VResult<GuestAddr> create_typography;
    VResult<GuestAddr> create_text_analyzer;
    VResult<GuestAddr> typography_add_font_feature;
    VResult<GuestAddr> typography_get_font_feature_count;
    VResult<GuestAddr> typography_get_font_feature;
    VResult<GuestAddr> analyzer_analyze_script;
    VResult<GuestAddr> analyzer_analyze_bidi;
    VResult<GuestAddr> analyzer_analyze_number_substitution;
    VResult<GuestAddr> analyzer_analyze_line_breakpoints;
    VResult<GuestAddr> analyzer_get_glyphs;
    VResult<GuestAddr> analyzer_get_glyph_placements;
    VResult<GuestAddr> analyzer_get_gdi_compatible_glyph_placements;
    VResult<GuestAddr> rendering_params_get_gamma;
    VResult<GuestAddr> rendering_params_get_enhanced_contrast;
    VResult<GuestAddr> rendering_params_get_clear_type_level;
    VResult<GuestAddr> rendering_params_get_pixel_geometry;
    VResult<GuestAddr> rendering_params_get_rendering_mode;
    VResult<GuestAddr> gdi_create_font_from_logfont;
    VResult<GuestAddr> gdi_convert_font_to_logfont;
    VResult<GuestAddr> gdi_convert_font_face_to_logfont;
    VResult<GuestAddr> gdi_create_font_face_from_hdc;
    VResult<GuestAddr> create_glyph_run_analysis;
    VResult<GuestAddr> create_glyph_run_analysis2;
    VResult<GuestAddr> analysis_get_alpha_texture_bounds;
    VResult<GuestAddr> analysis_create_alpha_texture;
    VResult<GuestAddr> analysis_get_alpha_blend_params;
    VResult<GuestAddr> get_system_font_fallback;
    VResult<GuestAddr> create_font_fallback_builder;
    VResult<GuestAddr> get_system_font_set;
    VResult<GuestAddr> get_font_download_queue;
    VResult<GuestAddr> font_set_get_font_count;
    VResult<GuestAddr> font_set_get_matching_fonts_family;
    VResult<GuestAddr> font_set_get_matching_fonts_properties;
    VResult<GuestAddr> fallback_builder_add_mapping;
    VResult<GuestAddr> fallback_builder_add_mappings;
    VResult<GuestAddr> fallback_builder_create_font_fallback;
    VResult<GuestAddr> download_queue_is_empty;
    VResult<GuestAddr> download_queue_begin_download;
    VResult<GuestAddr> download_queue_get_generation_count;
    VResult<GuestAddr> fallback_map_characters;
    VResult<GuestAddr> create_number_substitution;
    VResult<GuestAddr> get_font_family_count;
    VResult<GuestAddr> get_font_family;
    VResult<GuestAddr> find_family_name;
    VResult<GuestAddr> family_get_names;
    VResult<GuestAddr> family_get_font_count;
    VResult<GuestAddr> family_get_font;
};

/// dwrite.dll font, face, strings, file, loader and stream thunk lookups.
struct DWriteFontThunkLookups {
    VResult<GuestAddr> get_first_matching_font;
    VResult<GuestAddr> font_get_family;
    VResult<GuestAddr> font_get_weight;
    VResult<GuestAddr> font_get_stretch;
    VResult<GuestAddr> font_get_style;
    VResult<GuestAddr> font_is_symbol;
    VResult<GuestAddr> font_get_face_names;
    VResult<GuestAddr> font_get_simulations;
    VResult<GuestAddr> font_get_metrics;
    VResult<GuestAddr> font_create_font_face;
    VResult<GuestAddr> face_get_type;
    VResult<GuestAddr> face_get_files;
    VResult<GuestAddr> face_get_index;
    VResult<GuestAddr> face_get_simulations;
    VResult<GuestAddr> face_is_symbol;
    VResult<GuestAddr> face_get_metrics;
    VResult<GuestAddr> face_get_glyph_count;
    VResult<GuestAddr> face_get_design_glyph_metrics;
    VResult<GuestAddr> face_get_gdi_compatible_glyph_metrics;
    VResult<GuestAddr> face_get_gdi_compatible_glyph_advances;
    VResult<GuestAddr> face_get_gdi_compatible_metrics;
    VResult<GuestAddr> face_get_gdi_compatible_metrics1;
    VResult<GuestAddr> font_get_informational_strings;
    VResult<GuestAddr> create_font_face;
    VResult<GuestAddr> face_get_font_axis_value_count;
    VResult<GuestAddr> face_get_font_axis_values;
    VResult<GuestAddr> face_has_variations;
    VResult<GuestAddr> face_get_font_resource;
    VResult<GuestAddr> resource_get_font_file;
    VResult<GuestAddr> resource_get_font_face_index;
    VResult<GuestAddr> resource_get_font_axis_count;
    VResult<GuestAddr> resource_get_default_font_axis_values;
    VResult<GuestAddr> resource_get_font_axis_ranges;
    VResult<GuestAddr> resource_get_font_axis_attributes;
    VResult<GuestAddr> resource_get_axis_names;
    VResult<GuestAddr> resource_get_axis_value_name_count;
    VResult<GuestAddr> resource_get_axis_value_names;
    VResult<GuestAddr> resource_create_font_face;
    VResult<GuestAddr> face_get_glyph_indices;
    VResult<GuestAddr> face_try_get_font_table;
    VResult<GuestAddr> face_release_font_table;
    VResult<GuestAddr> face_get_glyph_run_outline;
    VResult<GuestAddr> face_get_metrics1;
    VResult<GuestAddr> face_get_caret_metrics;
    VResult<GuestAddr> face_get_unicode_ranges;
    VResult<GuestAddr> face_get_design_glyph_advances;
    VResult<GuestAddr> face_get_kerning_pair_adjustments;
    VResult<GuestAddr> face_get_recommended_rendering_mode;
    VResult<GuestAddr> face_get_recommended_rendering_mode1;
    VResult<GuestAddr> face_get_recommended_rendering_mode2;
    VResult<GuestAddr> face_get_weight;
    VResult<GuestAddr> face_get_stretch;
    VResult<GuestAddr> face_get_style;
    VResult<GuestAddr> face_get_panose;
    VResult<GuestAddr> face_get_family_names;
    VResult<GuestAddr> face_get_face_names;
    VResult<GuestAddr> face_get_family_names_locale;
    VResult<GuestAddr> face_get_face_names_locale;
    VResult<GuestAddr> face_get_informational_strings;
    VResult<GuestAddr> face_has_character;
    VResult<GuestAddr> face_is_local;
    VResult<GuestAddr> face_are_local;
    VResult<GuestAddr> face_equals;
    VResult<GuestAddr> strings_get_count;
    VResult<GuestAddr> strings_find_locale_name;
    VResult<GuestAddr> strings_get_locale_name_length;
    VResult<GuestAddr> strings_get_locale_name;
    VResult<GuestAddr> strings_get_string_length;
    VResult<GuestAddr> strings_get_string;
    VResult<GuestAddr> file_get_reference_key;
    VResult<GuestAddr> file_get_loader;
    VResult<GuestAddr> file_analyze;
    VResult<GuestAddr> local_loader_get_path_length;
    VResult<GuestAddr> local_loader_get_path;
    VResult<GuestAddr> local_loader_get_last_write_time;
    VResult<GuestAddr> local_loader_create_stream_from_key;
    VResult<GuestAddr> stream_read_file_fragment;
    VResult<GuestAddr> stream_release_file_fragment;
    VResult<GuestAddr> stream_get_file_size;
    VResult<GuestAddr> stream_get_last_write_time;
};

[[nodiscard]] DWriteFactoryThunkLookups lookup_dwrite_factory_thunks(const winapi::ThunkRegistry& reg) {
    return DWriteFactoryThunkLookups{
        .query_interface = reg.get_thunk_address("dwrite.dll", "_DWrite_QueryInterface"),
        .add_ref = reg.get_thunk_address("dwrite.dll", "_DWrite_AddRef"),
        .release = reg.get_thunk_address("dwrite.dll", "_DWrite_Release"),
        .get_system_font_collection = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_GetSystemFontCollection"),
        .create_custom_font_collection = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_CreateCustomFontCollection"),
        .register_font_collection_loader = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_RegisterFontCollectionLoader"),
        .unregister_font_collection_loader = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_UnregisterFontCollectionLoader"),
        .create_font_file_reference = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_CreateFontFileReference"),
        .create_custom_font_file_reference = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_CreateCustomFontFileReference"),
        .register_font_file_loader = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_RegisterFontFileLoader"),
        .unregister_font_file_loader = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_UnregisterFontFileLoader"),
        .get_gdi_interop = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_GetGdiInterop"),
        .create_rendering_params = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_CreateRenderingParams"),
        .create_monitor_rendering_params = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_CreateMonitorRenderingParams"),
        .create_typography = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_CreateTypography"),
        .create_text_analyzer = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_CreateTextAnalyzer"),
        .typography_add_font_feature = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_TypographyAddFontFeature"),
        .typography_get_font_feature_count = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_TypographyGetFontFeatureCount"),
        .typography_get_font_feature = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_TypographyGetFontFeature"),
        .analyzer_analyze_script = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_AnalyzerAnalyzeScript"),
        .analyzer_analyze_bidi = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_AnalyzerAnalyzeBidi"),
        .analyzer_analyze_number_substitution = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_AnalyzerAnalyzeNumberSubstitution"),
        .analyzer_analyze_line_breakpoints = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_AnalyzerAnalyzeLineBreakpoints"),
        .analyzer_get_glyphs = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_AnalyzerGetGlyphs"),
        .analyzer_get_glyph_placements = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_AnalyzerGetGlyphPlacements"),
        .analyzer_get_gdi_compatible_glyph_placements = reg.get_thunk_address(
            "dwrite.dll",
            "_DWrite_AnalyzerGetGdiCompatibleGlyphPlacements"),
        .rendering_params_get_gamma = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_RenderingParamsGetGamma"),
        .rendering_params_get_enhanced_contrast = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_RenderingParamsGetEnhancedContrast"),
        .rendering_params_get_clear_type_level = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_RenderingParamsGetClearTypeLevel"),
        .rendering_params_get_pixel_geometry = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_RenderingParamsGetPixelGeometry"),
        .rendering_params_get_rendering_mode = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_RenderingParamsGetRenderingMode"),
        .gdi_create_font_from_logfont = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_GdiCreateFontFromLOGFONT"),
        .gdi_convert_font_to_logfont = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_GdiConvertFontToLOGFONT"),
        .gdi_convert_font_face_to_logfont = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_GdiConvertFontFaceToLOGFONT"),
        .gdi_create_font_face_from_hdc = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_GdiCreateFontFaceFromHdc"),
        .create_glyph_run_analysis = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_CreateGlyphRunAnalysis"),
        .create_glyph_run_analysis2 = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_CreateGlyphRunAnalysis2"),
        .analysis_get_alpha_texture_bounds = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_AnalysisGetAlphaTextureBounds"),
        .analysis_create_alpha_texture = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_AnalysisCreateAlphaTexture"),
        .analysis_get_alpha_blend_params = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_AnalysisGetAlphaBlendParams"),
        .get_system_font_fallback = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_GetSystemFontFallback"),
        .create_font_fallback_builder = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_CreateFontFallbackBuilder"),
        .get_system_font_set = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_GetSystemFontSet"),
        .get_font_download_queue = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_GetFontDownloadQueue"),
        .font_set_get_font_count = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FontSetGetFontCount"),
        .font_set_get_matching_fonts_family = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FontSetGetMatchingFontsFamily"),
        .font_set_get_matching_fonts_properties = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FontSetGetMatchingFontsProperties"),
        .fallback_builder_add_mapping = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FallbackBuilderAddMapping"),
        .fallback_builder_add_mappings = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FallbackBuilderAddMappings"),
        .fallback_builder_create_font_fallback = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FallbackBuilderCreateFontFallback"),
        .download_queue_is_empty = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_DownloadQueueIsEmpty"),
        .download_queue_begin_download = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_DownloadQueueBeginDownload"),
        .download_queue_get_generation_count = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_DownloadQueueGetGenerationCount"),
        .fallback_map_characters = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FallbackMapCharacters"),
        .create_number_substitution = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_CreateNumberSubstitution"),
        .get_font_family_count = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_GetFontFamilyCount"),
        .get_font_family = reg.get_thunk_address("dwrite.dll", "_DWrite_GetFontFamily"),
        .find_family_name = reg.get_thunk_address("dwrite.dll", "_DWrite_FindFamilyName"),
        .family_get_names = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FamilyGetNames"),
        .family_get_font_count = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FamilyGetFontCount"),
        .family_get_font = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FamilyGetFont"),
    };
}

void assign_dwrite_factory_thunks(const DWriteFactoryThunkLookups& r,
    winapi::DWriteManager::MethodThunks& method_thunks) {
    method_thunks.query_interface = address_or_zero(r.query_interface);
    method_thunks.add_ref = address_or_zero(r.add_ref);
    method_thunks.release = address_or_zero(r.release);
    method_thunks.get_system_font_collection =
        address_or_zero(r.get_system_font_collection);
    method_thunks.create_custom_font_collection =
        address_or_zero(r.create_custom_font_collection);
    method_thunks.register_font_collection_loader =
        address_or_zero(r.register_font_collection_loader);
    method_thunks.unregister_font_collection_loader =
        address_or_zero(r.unregister_font_collection_loader);
    method_thunks.create_font_file_reference =
        address_or_zero(r.create_font_file_reference);
    method_thunks.create_custom_font_file_reference =
        address_or_zero(r.create_custom_font_file_reference);
    method_thunks.register_font_file_loader =
        address_or_zero(r.register_font_file_loader);
    method_thunks.unregister_font_file_loader =
        address_or_zero(r.unregister_font_file_loader);
    method_thunks.get_gdi_interop = address_or_zero(r.get_gdi_interop);
    method_thunks.create_rendering_params =
        address_or_zero(r.create_rendering_params);
    method_thunks.create_monitor_rendering_params =
        address_or_zero(r.create_monitor_rendering_params);
    method_thunks.create_typography = address_or_zero(r.create_typography);
    method_thunks.create_text_analyzer =
        address_or_zero(r.create_text_analyzer);
    method_thunks.typography_add_font_feature =
        address_or_zero(r.typography_add_font_feature);
    method_thunks.typography_get_font_feature_count =
        address_or_zero(r.typography_get_font_feature_count);
    method_thunks.typography_get_font_feature =
        address_or_zero(r.typography_get_font_feature);
    method_thunks.analyzer_analyze_script =
        address_or_zero(r.analyzer_analyze_script);
    method_thunks.analyzer_analyze_bidi =
        address_or_zero(r.analyzer_analyze_bidi);
    method_thunks.analyzer_analyze_number_substitution =
        address_or_zero(r.analyzer_analyze_number_substitution);
    method_thunks.analyzer_analyze_line_breakpoints =
        address_or_zero(r.analyzer_analyze_line_breakpoints);
    method_thunks.analyzer_get_glyphs =
        address_or_zero(r.analyzer_get_glyphs);
    method_thunks.analyzer_get_glyph_placements =
        address_or_zero(r.analyzer_get_glyph_placements);
    method_thunks.analyzer_get_gdi_compatible_glyph_placements =
        address_or_zero(r.analyzer_get_gdi_compatible_glyph_placements);
    method_thunks.rendering_params_get_gamma =
        address_or_zero(r.rendering_params_get_gamma);
    method_thunks.rendering_params_get_enhanced_contrast =
        address_or_zero(r.rendering_params_get_enhanced_contrast);
    method_thunks.rendering_params_get_clear_type_level =
        address_or_zero(r.rendering_params_get_clear_type_level);
    method_thunks.rendering_params_get_pixel_geometry =
        address_or_zero(r.rendering_params_get_pixel_geometry);
    method_thunks.rendering_params_get_rendering_mode =
        address_or_zero(r.rendering_params_get_rendering_mode);
    method_thunks.gdi_create_font_from_logfont =
        address_or_zero(r.gdi_create_font_from_logfont);
    method_thunks.gdi_convert_font_to_logfont =
        address_or_zero(r.gdi_convert_font_to_logfont);
    method_thunks.gdi_convert_font_face_to_logfont =
        address_or_zero(r.gdi_convert_font_face_to_logfont);
    method_thunks.gdi_create_font_face_from_hdc =
        address_or_zero(r.gdi_create_font_face_from_hdc);
    method_thunks.create_glyph_run_analysis =
        address_or_zero(r.create_glyph_run_analysis);
    method_thunks.create_glyph_run_analysis2 =
        address_or_zero(r.create_glyph_run_analysis2);
    method_thunks.analysis_get_alpha_texture_bounds =
        address_or_zero(r.analysis_get_alpha_texture_bounds);
    method_thunks.analysis_create_alpha_texture =
        address_or_zero(r.analysis_create_alpha_texture);
    method_thunks.analysis_get_alpha_blend_params =
        address_or_zero(r.analysis_get_alpha_blend_params);
    method_thunks.get_system_font_fallback =
        address_or_zero(r.get_system_font_fallback);
    method_thunks.create_font_fallback_builder =
        address_or_zero(r.create_font_fallback_builder);
    method_thunks.get_system_font_set =
        address_or_zero(r.get_system_font_set);
    method_thunks.get_font_download_queue =
        address_or_zero(r.get_font_download_queue);
    method_thunks.font_set_get_font_count =
        address_or_zero(r.font_set_get_font_count);
    method_thunks.font_set_get_matching_fonts_family =
        address_or_zero(r.font_set_get_matching_fonts_family);
    method_thunks.font_set_get_matching_fonts_properties =
        address_or_zero(r.font_set_get_matching_fonts_properties);
    method_thunks.fallback_builder_add_mapping =
        address_or_zero(r.fallback_builder_add_mapping);
    method_thunks.fallback_builder_add_mappings =
        address_or_zero(r.fallback_builder_add_mappings);
    method_thunks.fallback_builder_create_font_fallback =
        address_or_zero(r.fallback_builder_create_font_fallback);
    method_thunks.download_queue_is_empty =
        address_or_zero(r.download_queue_is_empty);
    method_thunks.download_queue_begin_download =
        address_or_zero(r.download_queue_begin_download);
    method_thunks.download_queue_get_generation_count =
        address_or_zero(r.download_queue_get_generation_count);
    method_thunks.fallback_map_characters =
        address_or_zero(r.fallback_map_characters);
    method_thunks.create_number_substitution =
        address_or_zero(r.create_number_substitution);
    method_thunks.get_font_family_count =
        address_or_zero(r.get_font_family_count);
    method_thunks.get_font_family = address_or_zero(r.get_font_family);
    method_thunks.find_family_name = address_or_zero(r.find_family_name);
    method_thunks.family_get_names = address_or_zero(r.family_get_names);
    method_thunks.family_get_font_count =
        address_or_zero(r.family_get_font_count);
    method_thunks.family_get_font = address_or_zero(r.family_get_font);
}

[[nodiscard]] DWriteFontThunkLookups lookup_dwrite_font_thunks(const winapi::ThunkRegistry& reg) {
    return DWriteFontThunkLookups{
        .get_first_matching_font = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_GetFirstMatchingFont"),
        .font_get_family = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FontGetFamily"),
        .font_get_weight = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FontGetWeight"),
        .font_get_stretch = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FontGetStretch"),
        .font_get_style = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FontGetStyle"),
        .font_is_symbol = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FontIsSymbolFont"),
        .font_get_face_names = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FontGetFaceNames"),
        .font_get_simulations = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FontGetSimulations"),
        .font_get_metrics = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FontGetMetrics"),
        .font_create_font_face = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FontCreateFontFace"),
        .face_get_type = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FaceGetType"),
        .face_get_files = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FaceGetFiles"),
        .face_get_index = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FaceGetIndex"),
        .face_get_simulations = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FaceGetSimulations"),
        .face_is_symbol = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FaceIsSymbolFont"),
        .face_get_metrics = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FaceGetMetrics"),
        .face_get_glyph_count = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FaceGetGlyphCount"),
        .face_get_design_glyph_metrics = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FaceGetDesignGlyphMetrics"),
        .face_get_gdi_compatible_glyph_metrics = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FaceGetGdiCompatibleGlyphMetrics"),
        .face_get_gdi_compatible_glyph_advances = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FaceGetGdiCompatibleGlyphAdvances"),
        .face_get_gdi_compatible_metrics = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FaceGetGdiCompatibleMetrics"),
        .face_get_gdi_compatible_metrics1 = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FaceGetGdiCompatibleMetrics1"),
        .font_get_informational_strings = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FontGetInformationalStrings"),
        .create_font_face = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_CreateFontFace"),
        .face_get_font_axis_value_count = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FaceGetFontAxisValueCount"),
        .face_get_font_axis_values = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FaceGetFontAxisValues"),
        .face_has_variations = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FaceHasVariations"),
        .face_get_font_resource = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FaceGetFontResource"),
        .resource_get_font_file = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_ResourceGetFontFile"),
        .resource_get_font_face_index = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_ResourceGetFontFaceIndex"),
        .resource_get_font_axis_count = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_ResourceGetFontAxisCount"),
        .resource_get_default_font_axis_values = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_ResourceGetDefaultFontAxisValues"),
        .resource_get_font_axis_ranges = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_ResourceGetFontAxisRanges"),
        .resource_get_font_axis_attributes = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_ResourceGetFontAxisAttributes"),
        .resource_get_axis_names = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_ResourceGetAxisNames"),
        .resource_get_axis_value_name_count = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_ResourceGetAxisValueNameCount"),
        .resource_get_axis_value_names = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_ResourceGetAxisValueNames"),
        .resource_create_font_face = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_ResourceCreateFontFace"),
        .face_get_glyph_indices = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FaceGetGlyphIndices"),
        .face_try_get_font_table = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FaceTryGetFontTable"),
        .face_release_font_table = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FaceReleaseFontTable"),
        .face_get_glyph_run_outline = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FaceGetGlyphRunOutline"),
        .face_get_metrics1 = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FaceGetMetrics1"),
        .face_get_caret_metrics = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FaceGetCaretMetrics"),
        .face_get_unicode_ranges = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FaceGetUnicodeRanges"),
        .face_get_design_glyph_advances = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FaceGetDesignGlyphAdvances"),
        .face_get_kerning_pair_adjustments = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FaceGetKerningPairAdjustments"),
        .face_get_recommended_rendering_mode = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FaceGetRecommendedRenderingMode"),
        .face_get_recommended_rendering_mode1 = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FaceGetRecommendedRenderingMode1"),
        .face_get_recommended_rendering_mode2 = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FaceGetRecommendedRenderingMode2"),
        .face_get_weight = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FaceGetWeight"),
        .face_get_stretch = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FaceGetStretch"),
        .face_get_style = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FaceGetStyle"),
        .face_get_panose = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FaceGetPanose"),
        .face_get_family_names = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FaceGetFamilyNames"),
        .face_get_face_names = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FaceGetFaceNames"),
        .face_get_family_names_locale = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FaceGetFamilyNamesLocale"),
        .face_get_face_names_locale = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FaceGetFaceNamesLocale"),
        .face_get_informational_strings = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FaceGetInformationalStrings"),
        .face_has_character = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FaceHasCharacter"),
        .face_is_local = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FaceIsLocal"),
        .face_are_local = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FaceAreLocal"),
        .face_equals = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FaceEquals"),
        .strings_get_count = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_StringsGetCount"),
        .strings_find_locale_name = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_StringsFindLocaleName"),
        .strings_get_locale_name_length = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_StringsGetLocaleNameLength"),
        .strings_get_locale_name = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_StringsGetLocaleName"),
        .strings_get_string_length = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_StringsGetStringLength"),
        .strings_get_string = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_StringsGetString"),
        .file_get_reference_key = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FileGetReferenceKey"),
        .file_get_loader = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FileGetLoader"),
        .file_analyze = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_FileAnalyze"),
        .local_loader_get_path_length = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_LocalLoaderGetPathLength"),
        .local_loader_get_path = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_LocalLoaderGetPath"),
        .local_loader_get_last_write_time = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_LocalLoaderGetLastWriteTime"),
        .local_loader_create_stream_from_key = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_LocalLoaderCreateStreamFromKey"),
        .stream_read_file_fragment = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_StreamReadFileFragment"),
        .stream_release_file_fragment = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_StreamReleaseFileFragment"),
        .stream_get_file_size = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_StreamGetFileSize"),
        .stream_get_last_write_time = reg.get_thunk_address(
            "dwrite.dll", "_DWrite_StreamGetLastWriteTime"),
    };
}

void assign_dwrite_font_thunks(const DWriteFontThunkLookups& r,
    winapi::DWriteManager::MethodThunks& method_thunks) {
    method_thunks.get_first_matching_font =
        address_or_zero(r.get_first_matching_font);
    method_thunks.font_get_family = address_or_zero(r.font_get_family);
    method_thunks.font_get_weight = address_or_zero(r.font_get_weight);
    method_thunks.font_get_stretch = address_or_zero(r.font_get_stretch);
    method_thunks.font_get_style = address_or_zero(r.font_get_style);
    method_thunks.font_is_symbol_font = address_or_zero(r.font_is_symbol);
    method_thunks.font_get_face_names =
        address_or_zero(r.font_get_face_names);
    method_thunks.font_get_simulations =
        address_or_zero(r.font_get_simulations);
    method_thunks.font_get_metrics = address_or_zero(r.font_get_metrics);
    method_thunks.font_create_font_face =
        address_or_zero(r.font_create_font_face);
    method_thunks.face_get_type = address_or_zero(r.face_get_type);
    method_thunks.face_get_files = address_or_zero(r.face_get_files);
    method_thunks.face_get_index = address_or_zero(r.face_get_index);
    method_thunks.face_get_simulations =
        address_or_zero(r.face_get_simulations);
    method_thunks.face_is_symbol_font = address_or_zero(r.face_is_symbol);
    method_thunks.face_get_metrics = address_or_zero(r.face_get_metrics);
    method_thunks.face_get_glyph_count =
        address_or_zero(r.face_get_glyph_count);
    method_thunks.face_get_design_glyph_metrics =
        address_or_zero(r.face_get_design_glyph_metrics);
    method_thunks.face_get_gdi_compatible_glyph_metrics =
        address_or_zero(r.face_get_gdi_compatible_glyph_metrics);
    method_thunks.face_get_gdi_compatible_glyph_advances = address_or_zero(r.face_get_gdi_compatible_glyph_advances);
    method_thunks.face_get_gdi_compatible_metrics = address_or_zero(r.face_get_gdi_compatible_metrics);
    method_thunks.face_get_gdi_compatible_metrics1 = address_or_zero(r.face_get_gdi_compatible_metrics1);
    method_thunks.font_get_informational_strings = address_or_zero(r.font_get_informational_strings);
    method_thunks.create_font_face = address_or_zero(r.create_font_face);
    method_thunks.face_get_font_axis_value_count = address_or_zero(r.face_get_font_axis_value_count);
    method_thunks.face_get_font_axis_values = address_or_zero(r.face_get_font_axis_values);
    method_thunks.face_has_variations = address_or_zero(r.face_has_variations);
    method_thunks.face_get_font_resource = address_or_zero(r.face_get_font_resource);
    method_thunks.resource_get_font_file = address_or_zero(r.resource_get_font_file);
    method_thunks.resource_get_font_face_index = address_or_zero(r.resource_get_font_face_index);
    method_thunks.resource_get_font_axis_count = address_or_zero(r.resource_get_font_axis_count);
    method_thunks.resource_get_default_font_axis_values = address_or_zero(r.resource_get_default_font_axis_values);
    method_thunks.resource_get_font_axis_ranges = address_or_zero(r.resource_get_font_axis_ranges);
    method_thunks.resource_get_font_axis_attributes = address_or_zero(r.resource_get_font_axis_attributes);
    method_thunks.resource_get_axis_names = address_or_zero(r.resource_get_axis_names);
    method_thunks.resource_get_axis_value_name_count = address_or_zero(r.resource_get_axis_value_name_count);
    method_thunks.resource_get_axis_value_names = address_or_zero(r.resource_get_axis_value_names);
    method_thunks.resource_create_font_face = address_or_zero(r.resource_create_font_face);
    method_thunks.face_get_glyph_indices =
        address_or_zero(r.face_get_glyph_indices);
    method_thunks.face_try_get_font_table =
        address_or_zero(r.face_try_get_font_table);
    method_thunks.face_release_font_table =
        address_or_zero(r.face_release_font_table);
    method_thunks.face_get_glyph_run_outline =
        address_or_zero(r.face_get_glyph_run_outline);
    method_thunks.face_get_metrics1 = address_or_zero(r.face_get_metrics1);
    method_thunks.face_get_caret_metrics =
        address_or_zero(r.face_get_caret_metrics);
    method_thunks.face_get_unicode_ranges =
        address_or_zero(r.face_get_unicode_ranges);
    method_thunks.face_get_design_glyph_advances =
        address_or_zero(r.face_get_design_glyph_advances);
    method_thunks.face_get_kerning_pair_adjustments =
        address_or_zero(r.face_get_kerning_pair_adjustments);
    method_thunks.face_get_recommended_rendering_mode =
        address_or_zero(r.face_get_recommended_rendering_mode);
    method_thunks.face_get_recommended_rendering_mode1 =
        address_or_zero(r.face_get_recommended_rendering_mode1);
    method_thunks.face_get_recommended_rendering_mode2 =
        address_or_zero(r.face_get_recommended_rendering_mode2);
    method_thunks.face_get_weight = address_or_zero(r.face_get_weight);
    method_thunks.face_get_stretch = address_or_zero(r.face_get_stretch);
    method_thunks.face_get_style = address_or_zero(r.face_get_style);
    method_thunks.face_get_panose = address_or_zero(r.face_get_panose);
    method_thunks.face_get_family_names =
        address_or_zero(r.face_get_family_names);
    method_thunks.face_get_face_names =
        address_or_zero(r.face_get_face_names);
    method_thunks.face_get_family_names_locale =
        address_or_zero(r.face_get_family_names_locale);
    method_thunks.face_get_face_names_locale =
        address_or_zero(r.face_get_face_names_locale);
    method_thunks.face_get_informational_strings =
        address_or_zero(r.face_get_informational_strings);
    method_thunks.face_has_character =
        address_or_zero(r.face_has_character);
    method_thunks.face_is_local = address_or_zero(r.face_is_local);
    method_thunks.face_are_local = address_or_zero(r.face_are_local);
    method_thunks.face_equals = address_or_zero(r.face_equals);
    method_thunks.strings_get_count = address_or_zero(r.strings_get_count);
    method_thunks.strings_find_locale_name =
        address_or_zero(r.strings_find_locale_name);
    method_thunks.strings_get_locale_name_length =
        address_or_zero(r.strings_get_locale_name_length);
    method_thunks.strings_get_locale_name =
        address_or_zero(r.strings_get_locale_name);
    method_thunks.strings_get_string_length =
        address_or_zero(r.strings_get_string_length);
    method_thunks.strings_get_string = address_or_zero(r.strings_get_string);
    method_thunks.file_get_reference_key =
        address_or_zero(r.file_get_reference_key);
    method_thunks.file_get_loader = address_or_zero(r.file_get_loader);
    method_thunks.file_analyze = address_or_zero(r.file_analyze);
    method_thunks.local_loader_get_path_length =
        address_or_zero(r.local_loader_get_path_length);
    method_thunks.local_loader_get_path =
        address_or_zero(r.local_loader_get_path);
    method_thunks.local_loader_get_last_write_time =
        address_or_zero(r.local_loader_get_last_write_time);
    method_thunks.local_loader_create_stream_from_key =
        address_or_zero(r.local_loader_create_stream_from_key);
    method_thunks.stream_read_file_fragment =
        address_or_zero(r.stream_read_file_fragment);
    method_thunks.stream_release_file_fragment =
        address_or_zero(r.stream_release_file_fragment);
    method_thunks.stream_get_file_size =
        address_or_zero(r.stream_get_file_size);
    method_thunks.stream_get_last_write_time =
        address_or_zero(r.stream_get_last_write_time);
}

[[nodiscard]] bool dwrite_method_thunks_complete(
    const DWriteFactoryThunkLookups& f, const DWriteFontThunkLookups& g) {
    bool complete = f.query_interface.is_ok() && f.add_ref.is_ok() &&
                    f.release.is_ok() && f.get_system_font_collection.is_ok() &&
                    f.create_custom_font_collection.is_ok() &&
                    f.register_font_collection_loader.is_ok() &&
                    f.unregister_font_collection_loader.is_ok() &&
                    f.create_font_file_reference.is_ok() &&
                    f.create_custom_font_file_reference.is_ok() &&
                    f.register_font_file_loader.is_ok() &&
                    f.unregister_font_file_loader.is_ok() &&
                    f.get_gdi_interop.is_ok() &&
                    f.create_rendering_params.is_ok() &&
                    f.create_monitor_rendering_params.is_ok() &&
                    f.create_typography.is_ok() &&
                    f.create_text_analyzer.is_ok() &&
                    f.typography_add_font_feature.is_ok() &&
                    f.typography_get_font_feature_count.is_ok() &&
                    f.typography_get_font_feature.is_ok() &&
                    f.analyzer_analyze_script.is_ok() &&
                    f.analyzer_analyze_bidi.is_ok() &&
                    f.analyzer_analyze_number_substitution.is_ok() &&
                    f.analyzer_analyze_line_breakpoints.is_ok() &&
                    f.analyzer_get_glyphs.is_ok() &&
                    f.analyzer_get_glyph_placements.is_ok() &&
                    f.analyzer_get_gdi_compatible_glyph_placements.is_ok() &&
                    f.rendering_params_get_gamma.is_ok() &&
                    f.rendering_params_get_enhanced_contrast.is_ok() &&
                    f.rendering_params_get_clear_type_level.is_ok() &&
                    f.rendering_params_get_pixel_geometry.is_ok() &&
                    f.rendering_params_get_rendering_mode.is_ok() &&
                    f.create_glyph_run_analysis.is_ok() &&
                    f.analysis_get_alpha_texture_bounds.is_ok() &&
                    f.analysis_create_alpha_texture.is_ok() &&
                    f.analysis_get_alpha_blend_params.is_ok() &&
                    f.get_system_font_fallback.is_ok() &&
                    f.create_font_fallback_builder.is_ok() &&
                    f.get_system_font_set.is_ok() &&
                    f.get_font_download_queue.is_ok() &&
                    f.font_set_get_font_count.is_ok() &&
                    f.font_set_get_matching_fonts_family.is_ok() &&
                    f.font_set_get_matching_fonts_properties.is_ok() &&
                    f.fallback_builder_add_mapping.is_ok() &&
                    f.fallback_builder_add_mappings.is_ok() &&
                    f.fallback_builder_create_font_fallback.is_ok() &&
                    f.download_queue_is_empty.is_ok() &&
                    f.download_queue_begin_download.is_ok() &&
                    f.download_queue_get_generation_count.is_ok() &&
                    f.fallback_map_characters.is_ok() &&
                    f.create_number_substitution.is_ok() &&
                    f.get_font_family_count.is_ok() &&
                    f.get_font_family.is_ok() && f.find_family_name.is_ok() &&
                    f.family_get_names.is_ok() &&
                    f.family_get_font_count.is_ok() &&
                    f.family_get_font.is_ok() &&
                    g.get_first_matching_font.is_ok() &&
                    g.font_get_family.is_ok() && g.font_get_weight.is_ok() &&
                    g.font_get_stretch.is_ok() && g.font_get_style.is_ok() &&
                    g.font_is_symbol.is_ok() &&
                    g.font_get_simulations.is_ok() &&
                    g.font_get_metrics.is_ok() &&
                    g.font_create_font_face.is_ok() &&
                    g.face_get_type.is_ok() && g.face_get_files.is_ok() &&
                    g.face_get_index.is_ok() &&
                    g.face_get_simulations.is_ok() &&
                    g.face_is_symbol.is_ok() &&
                    g.face_get_metrics.is_ok() &&
                    g.face_get_glyph_count.is_ok() &&
                    g.face_get_design_glyph_metrics.is_ok() &&
                    g.face_get_gdi_compatible_glyph_metrics.is_ok() &&
                    g.face_get_gdi_compatible_glyph_advances.is_ok() &&
                    g.face_get_gdi_compatible_metrics.is_ok() &&
                    g.face_get_gdi_compatible_metrics1.is_ok() &&
                    g.font_get_informational_strings.is_ok() &&
                    g.create_font_face.is_ok() &&
                    g.face_get_font_axis_value_count.is_ok() &&
                    g.face_get_font_axis_values.is_ok() &&
                    g.face_has_variations.is_ok() &&
                    g.face_get_font_resource.is_ok() &&
                    g.resource_get_font_file.is_ok() &&
                    g.resource_get_font_face_index.is_ok() &&
                    g.resource_get_font_axis_count.is_ok() &&
                    g.resource_get_default_font_axis_values.is_ok() &&
                    g.resource_get_font_axis_ranges.is_ok() &&
                    g.resource_get_font_axis_attributes.is_ok() &&
                    g.resource_get_axis_names.is_ok() &&
                    g.resource_get_axis_value_name_count.is_ok() &&
                    g.resource_get_axis_value_names.is_ok() &&
                    g.resource_create_font_face.is_ok() &&
                    g.face_get_glyph_indices.is_ok() &&
                    g.face_try_get_font_table.is_ok() &&
                    g.face_release_font_table.is_ok() &&
                    g.face_get_glyph_run_outline.is_ok() &&
                    g.face_get_metrics1.is_ok() &&
                    g.face_get_caret_metrics.is_ok() &&
                    g.face_get_unicode_ranges.is_ok() &&
                    g.face_get_design_glyph_advances.is_ok() &&
                    g.face_get_kerning_pair_adjustments.is_ok() &&
                    g.face_get_recommended_rendering_mode.is_ok() &&
                    g.face_get_recommended_rendering_mode1.is_ok() &&
                    g.face_get_recommended_rendering_mode2.is_ok() &&
                    g.face_get_weight.is_ok() &&
                    g.face_get_stretch.is_ok() && g.face_get_style.is_ok() &&
                    g.face_get_panose.is_ok() &&
                    g.face_get_family_names.is_ok() &&
                    g.face_get_face_names.is_ok() &&
                    g.face_get_family_names_locale.is_ok() &&
                    g.face_get_face_names_locale.is_ok() &&
                    g.face_get_informational_strings.is_ok() &&
                    g.face_has_character.is_ok() &&
                    g.face_is_local.is_ok() && g.face_are_local.is_ok() &&
                    g.face_equals.is_ok();
    complete = complete && g.strings_get_count.is_ok() &&
               g.strings_find_locale_name.is_ok() &&
               g.strings_get_locale_name_length.is_ok() &&
               g.strings_get_locale_name.is_ok() &&
               g.strings_get_string_length.is_ok() &&
               g.strings_get_string.is_ok() &&
               g.file_get_reference_key.is_ok() &&
               g.file_get_loader.is_ok() && g.file_analyze.is_ok() &&
               g.local_loader_get_path_length.is_ok() &&
               g.local_loader_get_path.is_ok() &&
               g.local_loader_get_last_write_time.is_ok() &&
               g.local_loader_create_stream_from_key.is_ok() &&
               g.stream_read_file_fragment.is_ok() &&
               g.stream_release_file_fragment.is_ok() &&
               g.stream_get_file_size.is_ok() &&
               g.stream_get_last_write_time.is_ok();
    return complete;
}

// Text format/layout factory thunks and the per-slot vtable thunks.
void resolve_dwrite_text_thunks(const winapi::ThunkRegistry& reg,
    winapi::DWriteManager::MethodThunks& method_thunks, bool& complete) {
    const auto thunk = [&](const char* name) {
        const auto address = reg.get_thunk_address("dwrite.dll", name);
        if (address.is_err()) complete = false;
        return address.is_ok() ? address.value() : GuestAddr{0};
    };
    method_thunks.create_text_format = thunk("_DWrite_CreateTextFormat");
    method_thunks.create_text_layout = thunk("_DWrite_CreateTextLayout");
    method_thunks.create_gdi_compatible_text_layout =
        thunk("_DWrite_CreateGdiCompatibleTextLayout");
    method_thunks.create_ellipsis_trimming_sign = thunk("_DWrite_CreateEllipsisTrimmingSign");
    const auto slots = [&](const char* prefix, auto& table) {
        for (u32 slot = 3; slot < table.size(); ++slot) {
            table[slot] = thunk((std::string(prefix) + std::to_string(slot)).c_str());
        }
    };
    slots("_DWrite_TextFormat_", method_thunks.text_format);
    slots("_DWrite_TextLayout_", method_thunks.text_layout);
    slots("_DWrite_InlineObject_", method_thunks.inline_object);
}

// Shared NotImpl/ReturnZero stubs, one per argument count.
void resolve_dwrite_stub_thunks(const winapi::ThunkRegistry& reg,
    winapi::DWriteManager::MethodThunks& method_thunks, bool& complete) {
    for (const u32 arg_count : winapi::DWRITE_NOT_IMPL_ARG_COUNTS) {
        const std::string name =
            "_DWrite_NotImpl" + std::to_string(arg_count);
        const auto thunk = reg.get_thunk_address("dwrite.dll", name);
        if (thunk.is_err()) {
            complete = false;
            break;
        }
        method_thunks.not_impl_by_arg_count[arg_count] = thunk.value();
    }
    for (const u32 arg_count : winapi::DWRITE_RETURN_ZERO_ARG_COUNTS) {
        const std::string name =
            "_DWrite_ReturnZero" + std::to_string(arg_count);
        const auto thunk = reg.get_thunk_address("dwrite.dll", name);
        if (thunk.is_err()) {
            complete = false;
            break;
        }
        method_thunks.return_zero_by_arg_count[arg_count] = thunk.value();
    }
}

} // namespace

void register_dwrite_dlls(RuntimeContext& ctx) {
    auto& reg = ctx.thunk_registry;

    register_d2d1_dll(ctx, reg);

    // -- DWrite.dll --
    {
        (void)reg.register_dll("dwrite.dll", winapi::create_dwrite_thunks(ctx.dwrite_mgr));
        const DWriteFactoryThunkLookups factory = lookup_dwrite_factory_thunks(reg);
        winapi::DWriteManager::MethodThunks method_thunks{};
        assign_dwrite_factory_thunks(factory, method_thunks);
        const DWriteFontThunkLookups font = lookup_dwrite_font_thunks(reg);
        assign_dwrite_font_thunks(font, method_thunks);
        bool complete = dwrite_method_thunks_complete(factory, font);
        resolve_dwrite_text_thunks(reg, method_thunks, complete);
        resolve_dwrite_stub_thunks(reg, method_thunks, complete);
        if (complete) ctx.dwrite_mgr.set_method_thunks(std::move(method_thunks));

        // DWriteCore.dll. Guests import this instead of dwrite.dll.
        // Same factory surface (DWriteCoreCreateFactory and shared method
        // thunks).
        (void)reg.register_dll(
            "DWriteCore.dll", winapi::create_dwrite_thunks(ctx.dwrite_mgr));
    }
}

} // namespace vitreo::cli
