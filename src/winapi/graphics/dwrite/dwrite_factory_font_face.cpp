// SPDX-License-Identifier: LGPL-2.1-only
/// @file dwrite_factory_font_face.cpp
/// @brief IDWriteFactory::CreateFontFace (vtable slot 9).
///
/// HRESULT CreateFontFace(DWRITE_FONT_FACE_TYPE fontFaceType,
///     UINT32 numberOfFiles, IDWriteFontFile* const* fontFiles,
///     UINT32 faceIndex, DWRITE_FONT_SIMULATIONS fontFaceSimulationFlags,
///     IDWriteFontFace** fontFace)
///
/// Contract: Learn IDWriteFactory::CreateFontFace, DWRITE_FONT_FACE_TYPE,
/// DWRITE_FONT_SIMULATIONS, with the rules measured by
/// tools/oracle_probe/dwrite_create_font_face_probe.cpp
/// (tests/oracle_data/dwrite_create_font_face.{x86,x64}.expected, x86 = x64):
///  - CFF (0) and TRUETYPE (1) take one single-face file and face index 0;
///    the face reports the type asked for. A collection file is
///    DWRITE_E_FILEFORMAT, any other index E_INVALIDARG.
///  - TRUETYPE_COLLECTION (2) takes one collection file and an index below
///    its face count (else E_INVALIDARG); a single-face file is
///    DWRITE_E_FILEFORMAT.
///  - UNKNOWN (6) detects the file: a collection gives type 2 at index 0
///    only, a single face type 0.
///  - RAW_CFF (7) is DWRITE_E_UNSUPPORTEDOPERATION (E_INVALIDARG for a
///    face index other than 0); TYPE1, VECTOR, BITMAP
///    and values past RAW_CFF are E_INVALIDARG.
///  - numberOfFiles other than 1 or simulation flags above 3 are
///    E_INVALIDARG; a file that holds no font is DWRITE_E_FILEFORMAT.
///  - *fontFace is NULL on every failure.

#include "winapi/graphics/dwrite/dwrite_internal.hpp"

#include "core/memory/guest_memory.hpp"
#include "winapi/graphics/dwrite/font_backend.hpp"
#include "winapi/core/marshaler.hpp"

namespace vitreo::winapi::inline dwrite {

void DWriteManager::impl_CreateFontFace(Marshaler& m) {
    constexpr u32 DWRITE_E_UNSUPPORTEDOPERATION = 0x88985009u;
    const u32 type = static_cast<u32>(m.arg(1));
    const u32 file_count = static_cast<u32>(m.arg(2));
    const GuestAddr files_address = m.arg_ptr(3);
    const u32 index = static_cast<u32>(m.arg(4));
    const u32 simulations = static_cast<u32>(m.arg(5));
    const GuestAddr out = m.arg_ptr(6);
    if (out == 0 || m.write_ptr(out, 0).is_err()) {
        (void)m.raise_access_violation(true, out);
        return;
    }
    const auto factory = m_objects.find(m.arg_ptr(0));
    if (factory == m_objects.end() || factory->second.type != ObjectType::Factory) {
        m.set_return(E_INVALIDARG);
        return;
    }
    if (type == 7) {
        // A face index other than 0 is refused first.
        m.set_return(index != 0 ? E_INVALIDARG : DWRITE_E_UNSUPPORTEDOPERATION);
        return;
    }
    if ((type != 0 && type != 1 && type != 2 && type != 6) || file_count != 1 || simulations > 3) {
        m.set_return(E_INVALIDARG);
        return;
    }
    const auto file_address = read_pointer(files_address);
    if (file_address.is_err()) {
        (void)m.raise_access_violation(false, files_address);
        return;
    }
    const auto file = m_objects.find(file_address.value());
    if (file == m_objects.end() || file->second.type != ObjectType::FontFile) {
        m.set_return(E_INVALIDARG);
        return;
    }
    constexpr usize SCRATCH_SIZE = GUEST_PAGE_SIZE;
    const GuestAddr scratch_address = m_memory.find_free_gap(0x6B000000ull, SCRATCH_SIZE);
    if (scratch_address == 0 ||
        m_memory.map_region(scratch_address, SCRATCH_SIZE, MemoryProtection::ReadWrite).is_err()) {
        m.set_return(E_OUTOFMEMORY);
        return;
    }
    struct ScratchMapping {
        GuestMemory& memory;
        GuestAddr address;
        ~ScratchMapping() { (void)memory.unmap_region(address, GUEST_PAGE_SIZE); }
    } scratch{m_memory, scratch_address};
    auto [load_hr, parsed] = load_font_file(file->second, scratch_address);
    if ((load_hr & 0x80000000u) != 0) {
        m.set_return(load_hr);
        return;
    }
    if (!parsed || parsed->empty()) {
        m.set_return(DWRITE_E_FILEFORMAT);
        return;
    }
    const bool collection = parsed->size() > 1;
    u32 reported_type = type;
    if (type == 6) {
        if (collection && index != 0) {
            m.set_return(E_INVALIDARG);
            return;
        }
        reported_type = collection ? 2u : 0u;
    } else if (type == 2) {
        if (!collection) {
            m.set_return(DWRITE_E_FILEFORMAT);
            return;
        }
        if (index >= parsed->size()) {
            m.set_return(E_INVALIDARG);
            return;
        }
    } else {
        if (index != 0) {
            m.set_return(E_INVALIDARG);
            return;
        }
        if (collection) {
            m.set_return(DWRITE_E_FILEFORMAT);
            return;
        }
    }
    dwrite::MatchedFont font = (*parsed)[collection ? index : 0];
    font.face_type = reported_type;
    font.face_index = collection ? index : 0;
    const usize family_index = ensure_family_index(font.family_name);
    const GuestAddr face = create_object(ObjectType::FontFace, family_index, font);
    if (face == 0) {
        m.set_return(E_OUTOFMEMORY);
        return;
    }
    m_objects.at(face).simulations = simulations;
    if (m.write_ptr(out, face).is_err()) {
        m_objects.erase(face);
        m.set_return(E_POINTER);
        return;
    }
    if (dwrite_diag_enabled()) {
        dwrite_diag_printf("[dwrite-diag] Factory::CreateFontFace type=%u index=%u sims=%u -> face=0x%llx\n", type,
                           index, simulations, static_cast<unsigned long long>(face));
    }
    m.set_return(S_OK);
}

}  // namespace vitreo::winapi::dwrite
