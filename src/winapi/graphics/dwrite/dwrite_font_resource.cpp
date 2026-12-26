// SPDX-License-Identifier: LGPL-2.1-only
/// @file dwrite_font_resource.cpp
/// @brief IDWriteFontFace5 variation queries (GetFontAxisValueCount,
///        GetFontAxisValues, HasVariations, GetFontResource) and
///        IDWriteFontResource.
///
/// Contract: Learn IDWriteFontFace5, IDWriteFontResource,
/// DWRITE_FONT_AXIS_VALUE, DWRITE_FONT_AXIS_RANGE,
/// DWRITE_FONT_AXIS_ATTRIBUTES; OpenType fvar, OS/2 and post. Measured by
/// tools/oracle_probe/dwrite_font_resource_probe.cpp
/// (tests/oracle_data/dwrite_font_resource.x64.expected):
///  - A face's axis list is its fvar axes in fvar order, then whichever of
///    wght, wdth, ital and slnt fvar lacks, derived from the face (OS/2 weight
///    and width class, italic style, post italicAngle; a simulated oblique
///    reports ital 0, slnt 0). A static face therefore has 4 axes.
///  - GetFontAxisValues and GetDefaultFontAxisValues with fewer slots than
///    axes are E_NOT_SUFFICIENT_BUFFER; more slots are fine.
///  - HasVariations is TRUE exactly when the font has fvar axes.
///  - A derived axis's range is its value; it is neither variable nor hidden
///    and its name is empty. Axis indices past the list are E_INVALIDARG.
///  - CreateFontFace starts from the defaults, takes each given value for a
///    variable axis clamped to its range and ignores the rest (a fixed axis,
///    an unknown tag); simulations above 3 are E_INVALIDARG.

#include "winapi/graphics/dwrite/dwrite_internal.hpp"

#include "core/memory/guest_memory.hpp"
#include "winapi/graphics/dwrite/font_backend.hpp"
#include "winapi/core/marshaler.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace vitreo::winapi::inline dwrite {
namespace {

constexpr u32 E_NOT_SUFFICIENT_BUFFER_HR = 0x8007007Au;
constexpr u32 TAG_WGHT = 0x74686777u;  // DWRITE_MAKE_FONT_AXIS_TAG('w','g','h','t')
constexpr u32 TAG_WDTH = 0x68746477u;  // 'wdth'
constexpr u32 TAG_ITAL = 0x6c617469u;  // 'ital'
constexpr u32 TAG_SLNT = 0x746e6c73u;  // 'slnt'

struct AxisInfo {
    u32 tag;
    float minimum, default_value, maximum;
    bool variable;
    bool hidden;
    u16 name_id;
};

u32 bits_of(float v) {
    u32 b = 0;
    std::memcpy(&b, &v, sizeof b);
    return b;
}

/// DWRITE_FONT_STRETCH -> the wdth percentage (OpenType usWidthClass table).
float width_percent(u32 stretch) {
    static constexpr float kPercent[] = {100, 50, 62.5f, 75, 87.5f, 100, 112.5f, 125, 150, 200};
    return stretch <= 9 ? kPercent[stretch] : 100.0f;
}

/// The post table's italicAngle (Fixed 16.16 at offset 4).
float italic_angle(const dwrite::MatchedFont& font) {
    const auto post = dwrite::font_table(font, 0x74736f70u);  // 'post'
    if (!post || post->size() < 8) return 0;
    const auto& p = *post;
    const i32 fixed = static_cast<i32>((u32{p[4]} << 24) | (u32{p[5]} << 16) | (u32{p[6]} << 8) | u32{p[7]});
    return static_cast<float>(fixed) / 65536.0f;
}

/// The face's axes: fvar's, then the derived standard ones it lacks.
std::vector<AxisInfo> axes_for(const dwrite::MatchedFont& font, u32 simulations) {
    std::vector<AxisInfo> out;
    for (const auto& a : dwrite::font_axes(font)) {
        out.push_back({a.tag, a.minimum, a.default_value, a.maximum, a.minimum < a.maximum, a.hidden, a.name_id});
    }
    const auto has = [&](u32 tag) {
        return std::any_of(out.begin(), out.end(), [&](const AxisInfo& a) { return a.tag == tag; });
    };
    const bool simulated_oblique = (simulations & 2u) != 0;
    const bool italic = font.style == 2 && !simulated_oblique;
    const auto add = [&](u32 tag, float value) {
        if (!has(tag)) out.push_back({tag, value, value, value, false, false, 0});
    };
    add(TAG_WGHT, static_cast<float>(font.weight));
    add(TAG_WDTH, width_percent(font.stretch));
    add(TAG_ITAL, italic ? 1.0f : 0.0f);
    add(TAG_SLNT, italic ? italic_angle(font) : 0.0f);
    return out;
}

/// The face's value on each axis: its instance where it has one, else the
/// default.
std::vector<std::pair<u32, float>> values_for(const dwrite::MatchedFont& font, const std::vector<AxisInfo>& axes) {
    std::vector<std::pair<u32, float>> out;
    for (const AxisInfo& a : axes) {
        float value = a.default_value;
        for (const auto& [tag, v] : font.axis_values)
            if (tag == a.tag) value = v;
        out.emplace_back(a.tag, value);
    }
    return out;
}

bool write_axis_values(Marshaler& m, GuestAddr out, const std::vector<std::pair<u32, float>>& values) {
    for (usize i = 0; i < values.size(); ++i) {
        if (m.write_u32(out + i * 8, values[i].first).is_err() ||
            m.write_u32(out + i * 8 + 4, bits_of(values[i].second)).is_err())
            return false;
    }
    return true;
}

}  // namespace

// UINT32 IDWriteFontFace5::GetFontAxisValueCount()
void DWriteManager::impl_FaceGetFontAxisValueCount(Marshaler& m) {
    const auto face = m_objects.find(m.arg_ptr(0));
    if (face == m_objects.end() || face->second.type != ObjectType::FontFace) return m.set_return(0);
    m.set_return(static_cast<u32>(axes_for(face->second.font, face->second.simulations).size()));
}

// HRESULT IDWriteFontFace5::GetFontAxisValues(DWRITE_FONT_AXIS_VALUE*, UINT32)
void DWriteManager::impl_FaceGetFontAxisValues(Marshaler& m) {
    const auto face = m_objects.find(m.arg_ptr(0));
    const GuestAddr out = m.arg_ptr(1);
    const u32 count = static_cast<u32>(m.arg(2));
    if (face == m_objects.end() || face->second.type != ObjectType::FontFace) return m.set_return(E_INVALIDARG);
    const auto axes = axes_for(face->second.font, face->second.simulations);
    if (count < axes.size()) return m.set_return(E_NOT_SUFFICIENT_BUFFER_HR);
    if (!write_axis_values(m, out, values_for(face->second.font, axes))) return m.set_return(E_POINTER);
    m.set_return(S_OK);
}

// BOOL IDWriteFontFace5::HasVariations() / IDWriteFontResource::HasVariations()
void DWriteManager::impl_FaceHasVariations(Marshaler& m) {
    const auto object = m_objects.find(m.arg_ptr(0));
    if (object == m_objects.end() ||
        (object->second.type != ObjectType::FontFace && object->second.type != ObjectType::FontResource))
        return m.set_return(0);
    m.set_return(dwrite::font_axes(object->second.font).empty() ? 0u : 1u);
}

// HRESULT IDWriteFontFace5::GetFontResource(IDWriteFontResource**)
void DWriteManager::impl_FaceGetFontResource(Marshaler& m) {
    const auto face = m_objects.find(m.arg_ptr(0));
    const GuestAddr out = m.arg_ptr(1);
    if (out == 0) return m.set_return(E_POINTER);
    (void)m.write_ptr(out, 0);
    if (face == m_objects.end() || face->second.type != ObjectType::FontFace) return m.set_return(E_INVALIDARG);
    dwrite::MatchedFont font = face->second.font;
    font.axis_values.clear();  // the resource is the file's face, not an instance
    const usize family_index = face->second.family_index;
    const auto family_fonts = face->second.family_fonts;
    const GuestAddr resource = create_object(ObjectType::FontResource, family_index, std::move(font));
    if (resource == 0) return m.set_return(E_OUTOFMEMORY);
    m_objects.at(resource).family_fonts = family_fonts;
    if (m.write_ptr(out, resource).is_err()) {
        m_objects.erase(resource);
        return m.set_return(E_POINTER);
    }
    m.set_return(S_OK);
}

// HRESULT IDWriteFontResource::GetFontFile(IDWriteFontFile**)
void DWriteManager::impl_ResourceGetFontFile(Marshaler& m) {
    const auto resource = m_objects.find(m.arg_ptr(0));
    const GuestAddr out = m.arg_ptr(1);
    if (out == 0) return m.set_return(E_POINTER);
    (void)m.write_ptr(out, 0);
    if (resource == m_objects.end() || resource->second.type != ObjectType::FontResource)
        return m.set_return(E_INVALIDARG);
    auto path = publish_font_file(resource->second.font);
    if (!path) return m.set_return(DWRITE_E_FILEFORMAT);
    const GuestAddr file = create_local_font_file(*path);
    if (file == 0 || m.write_ptr(out, file).is_err()) {
        if (file != 0) m_objects.erase(file);
        return m.set_return(E_OUTOFMEMORY);
    }
    m.set_return(S_OK);
}

// UINT32 IDWriteFontResource::GetFontFaceIndex()
void DWriteManager::impl_ResourceGetFontFaceIndex(Marshaler& m) {
    const auto resource = m_objects.find(m.arg_ptr(0));
    m.set_return(resource != m_objects.end() && resource->second.type == ObjectType::FontResource
                     ? resource->second.font.face_index
                     : 0u);
}

// UINT32 IDWriteFontResource::GetFontAxisCount()
void DWriteManager::impl_ResourceGetFontAxisCount(Marshaler& m) {
    const auto resource = m_objects.find(m.arg_ptr(0));
    if (resource == m_objects.end() || resource->second.type != ObjectType::FontResource) return m.set_return(0);
    m.set_return(static_cast<u32>(axes_for(resource->second.font, 0).size()));
}

// HRESULT GetDefaultFontAxisValues(DWRITE_FONT_AXIS_VALUE*, UINT32)
void DWriteManager::impl_ResourceGetDefaultFontAxisValues(Marshaler& m) {
    const auto resource = m_objects.find(m.arg_ptr(0));
    const GuestAddr out = m.arg_ptr(1);
    const u32 count = static_cast<u32>(m.arg(2));
    if (resource == m_objects.end() || resource->second.type != ObjectType::FontResource)
        return m.set_return(E_INVALIDARG);
    const auto axes = axes_for(resource->second.font, 0);
    if (count < axes.size()) return m.set_return(E_NOT_SUFFICIENT_BUFFER_HR);
    std::vector<std::pair<u32, float>> defaults;
    for (const AxisInfo& a : axes) defaults.emplace_back(a.tag, a.default_value);
    if (!write_axis_values(m, out, defaults)) return m.set_return(E_POINTER);
    m.set_return(S_OK);
}

// HRESULT GetFontAxisRanges(DWRITE_FONT_AXIS_RANGE*, UINT32)
void DWriteManager::impl_ResourceGetFontAxisRanges(Marshaler& m) {
    const auto resource = m_objects.find(m.arg_ptr(0));
    const GuestAddr out = m.arg_ptr(1);
    const u32 count = static_cast<u32>(m.arg(2));
    if (resource == m_objects.end() || resource->second.type != ObjectType::FontResource)
        return m.set_return(E_INVALIDARG);
    const auto axes = axes_for(resource->second.font, 0);
    if (count < axes.size()) return m.set_return(E_NOT_SUFFICIENT_BUFFER_HR);
    for (usize i = 0; i < axes.size(); ++i) {
        if (m.write_u32(out + i * 12, axes[i].tag).is_err() ||
            m.write_u32(out + i * 12 + 4, bits_of(axes[i].minimum)).is_err() ||
            m.write_u32(out + i * 12 + 8, bits_of(axes[i].maximum)).is_err())
            return m.set_return(E_POINTER);
    }
    m.set_return(S_OK);
}

// DWRITE_FONT_AXIS_ATTRIBUTES GetFontAxisAttributes(UINT32 axisIndex):
// VARIABLE 1, HIDDEN 2.
void DWriteManager::impl_ResourceGetFontAxisAttributes(Marshaler& m) {
    const auto resource = m_objects.find(m.arg_ptr(0));
    const u32 index = static_cast<u32>(m.arg(1));
    if (resource == m_objects.end() || resource->second.type != ObjectType::FontResource) return m.set_return(0);
    const auto axes = axes_for(resource->second.font, 0);
    if (index >= axes.size()) return m.set_return(0);
    m.set_return((axes[index].variable ? 1u : 0u) | (axes[index].hidden ? 2u : 0u));
}

// HRESULT GetAxisNames(UINT32 axisIndex, IDWriteLocalizedStrings**)
void DWriteManager::impl_ResourceGetAxisNames(Marshaler& m) {
    const auto resource = m_objects.find(m.arg_ptr(0));
    const u32 index = static_cast<u32>(m.arg(1));
    const GuestAddr out = m.arg_ptr(2);
    if (out == 0) return m.set_return(E_POINTER);
    (void)m.write_ptr(out, 0);
    if (resource == m_objects.end() || resource->second.type != ObjectType::FontResource)
        return m.set_return(E_INVALIDARG);
    const auto axes = axes_for(resource->second.font, 0);
    if (index >= axes.size()) return m.set_return(E_INVALIDARG);
    std::vector<std::pair<std::u16string, std::u16string>> entries =
        axes[index].name_id != 0 ? name_entries(resource->second.font, axes[index].name_id)
                                 : std::vector<std::pair<std::u16string, std::u16string>>{};
    if (entries.empty()) entries.emplace_back(u"en-us", u"");  // a derived axis: an empty name
    const GuestAddr strings = create_object(ObjectType::LocalizedStrings, resource->second.family_index);
    if (strings == 0) return m.set_return(E_OUTOFMEMORY);
    auto& created = m_objects.at(strings);
    created.localized_value = entries.front().second;
    created.localized_entries = std::move(entries);
    if (m.write_ptr(out, strings).is_err()) {
        m_objects.erase(strings);
        return m.set_return(E_POINTER);
    }
    m.set_return(S_OK);
}

// UINT32 GetAxisValueNameCount(UINT32 axisIndex) and
// HRESULT GetAxisValueNames(UINT32 axisIndex, UINT32 axisValueIndex,
//     DWRITE_FONT_AXIS_RANGE*, IDWriteLocalizedStrings**): the STAT table's
// axis value names, which Vitreo does not read yet. Windows reports them for
// a variable font (3 opsz and 5 wght names for Segoe UI Variable Text) and
// none for derived axes; Vitreo reports none and says so once.
void DWriteManager::impl_ResourceGetAxisValueNameCount(Marshaler& m) {
    const auto resource = m_objects.find(m.arg_ptr(0));
    if (resource != m_objects.end() && resource->second.type == ObjectType::FontResource &&
        !dwrite::font_axes(resource->second.font).empty()) {
        static std::atomic_flag warned = ATOMIC_FLAG_INIT;
        if (!warned.test_and_set())
            std::fprintf(stderr,
                         "[vitreo] UNIMPLEMENTED dwrite!IDWriteFontResource::GetAxisValueNameCount: STAT axis "
                         "value names (reports 0)\n");
    }
    m.set_return(0);
}

void DWriteManager::impl_ResourceGetAxisValueNames(Marshaler& m) {
    const GuestAddr names_out = m.arg_ptr(4);
    if (names_out != 0) (void)m.write_ptr(names_out, 0);
    m.set_return(E_INVALIDARG);  // no value index exists (GetAxisValueNameCount is 0)
}

// HRESULT CreateFontFace(DWRITE_FONT_SIMULATIONS, DWRITE_FONT_AXIS_VALUE const*,
//     UINT32, IDWriteFontFace5**)
void DWriteManager::impl_ResourceCreateFontFace(Marshaler& m) {
    const auto resource = m_objects.find(m.arg_ptr(0));
    const u32 simulations = static_cast<u32>(m.arg(1));
    const GuestAddr values_address = m.arg_ptr(2);
    const u32 count = static_cast<u32>(m.arg(3));
    const GuestAddr out = m.arg_ptr(4);
    if (out == 0) return m.set_return(E_POINTER);
    (void)m.write_ptr(out, 0);
    if (resource == m_objects.end() || resource->second.type != ObjectType::FontResource || simulations > 3 ||
        (count != 0 && values_address == 0))
        return m.set_return(E_INVALIDARG);
    dwrite::MatchedFont font = resource->second.font;
    const auto axes = axes_for(font, 0);
    std::vector<std::pair<u32, float>> instance;
    for (const AxisInfo& a : axes)
        if (a.variable) instance.emplace_back(a.tag, a.default_value);
    for (u32 i = 0; i < count; ++i) {
        const auto tag = m.read_u32(values_address + i * 8);
        const auto bits = m.read_u32(values_address + i * 8 + 4);
        if (tag.is_err() || bits.is_err()) return m.set_return(E_INVALIDARG);
        const float value = float_from_bits(bits.value());
        for (const AxisInfo& a : axes) {
            if (a.tag != tag.value() || !a.variable || !std::isfinite(value)) continue;
            for (auto& [t, v] : instance)
                if (t == a.tag) v = std::clamp(value, a.minimum, a.maximum);
        }
    }
    font.axis_values = std::move(instance);
    if (!font.axis_values.empty()) {
        // The instance's own weight is what a guest reads back.
        for (const auto& [t, v] : font.axis_values)
            if (t == TAG_WGHT) font.weight = static_cast<u32>(std::lround(v));
    }
    const GuestAddr face = create_object(ObjectType::FontFace, resource->second.family_index, std::move(font));
    if (face == 0) return m.set_return(E_OUTOFMEMORY);
    m_objects.at(face).simulations = simulations;
    m_objects.at(face).family_fonts = resource->second.family_fonts;
    if (m.write_ptr(out, face).is_err()) {
        m_objects.erase(face);
        return m.set_return(E_POINTER);
    }
    m.set_return(S_OK);
}

}  // namespace vitreo::winapi::dwrite
