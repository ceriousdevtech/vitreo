// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mfplat/mf_transform_registry.hpp"

#include "winapi/media/mfplat/mf_attribute_store.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_registry_access.hpp"
#include "winapi/media/mfplat/mf_transform_catalogue.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "vitreo/hresult.hpp"

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstring>

namespace vitreo::winapi::inline mfplat {

namespace {

constexpr u32 S_OK_HR = 0;
constexpr u32 E_POINTER_HR = 0x80004003u;
constexpr u32 E_INVALIDARG_HR = 0x80070057u;
constexpr u32 E_OUTOFMEMORY_HR = 0x8007000Eu;
/// HRESULT_FROM_WIN32(ERROR_NOT_FOUND): recorded "MFTUnregisterLocal(factory-a)
/// again -> 80070490", "MFTUnregisterLocalByCLSID twice -> 80070490".
constexpr u32 HR_NOT_FOUND = 0x80070490u;

/// Production always provides MfPlatServices::registry (run_callbacks_media);
/// its absence is a host wiring defect, never a guest-visible Windows case.
/// It is reported once per call site and fails as E_UNEXPECTED (winerror.h
/// "Catastrophic failure"), the same for MFTRegister and MFTUnregister.
constexpr u32 E_UNEXPECTED_HR = 0x8000FFFFu;
u32 missing_registry(std::once_flag& once, const char* api) {
    assert(false && "MfPlatServices::registry is not set");
    std::call_once(once, [api] {
        std::fprintf(stderr, "[vitreo] host invariant violated: mfplat!%s without a registry service\n", api);
    });
    return E_UNEXPECTED_HR;
}

bool read_guest_string(Marshaler& m, GuestAddr p, std::u16string& out) {
    out.clear();
    for (u32 i = 0; i < 0x8000; ++i) {
        auto c = m.read_u16(p + i * 2);
        if (c.is_err()) return false;
        if (c.value() == 0) return true;
        out.push_back(static_cast<char16_t>(c.value()));
    }
    return false;
}

std::wstring join(std::wstring_view a, std::wstring_view b) {
    std::wstring s(a);
    s += L"\\";
    s += b;
    return s;
}

bool is_dword(const std::optional<MfRegistry::Value>& v) {
    return v && v->reg_type == kRegDword && v->data.size() == 4;
}

/// A guest IMFAttributes' items as the registry's AFMI blob (IUnknown items
/// are not serialised, as MFGetAttributesAsBlob leaves them out).
std::vector<u8> attributes_blob(MfRuntime& rt, Marshaler& m, GuestAddr attrs, u32& hr) {
    hr = S_OK_HR;
    if (attrs == 0) return {};
    auto items = MfAttributeStore::read_any(rt, m, attrs, hr);
    if (!items) return {};
    MfAttributeStore store(rt);
    std::vector<MfAttributeStore::Item> plain;
    for (auto& it : *items) {
        if (it.vt != kVtUnknown) plain.push_back(std::move(it));
    }
    store.assign(m, plain);
    return store.to_blob_bytes();
}

} // namespace

MfTransformRegistry::MfTransformRegistry(MfRuntime& rt) : m_rt(rt) { mft_install_packaged(*this); }

// ---------------------------------------------------------------------------
// Persistent registrations
// ---------------------------------------------------------------------------

namespace {

/// The values MFTRegister writes for @p r.
/// Recorded "InputTypes absent=1 ... OutputTypes absent=0": a key may lack a
/// type array; MFTRegister with no types of a direction writes none. Recorded
/// "MFTFlags: REG_DWORD=5" of 57 keys: the in-box SYNCMFT keys carry none, and
/// enumeration reads a missing value as 0.
std::vector<std::pair<const wchar_t*, MfRegistry::Value>> persistent_values(const MftRegistration& r) {
    std::vector<std::pair<const wchar_t*, MfRegistry::Value>> values;
    values.emplace_back(L"", MfRegistry::Value{kRegSz, mf_reg_sz(r.name)});
    if (!r.inputs.empty())
        values.emplace_back(L"InputTypes", MfRegistry::Value{kRegBinary, mft_types_to_blob(r.inputs)});
    if (!r.outputs.empty())
        values.emplace_back(L"OutputTypes", MfRegistry::Value{kRegBinary, mft_types_to_blob(r.outputs)});
    if (r.flags != 0) {
        std::vector<u8> d(4);
        std::memcpy(d.data(), &r.flags, 4);
        values.emplace_back(L"MFTFlags", MfRegistry::Value{kRegDword, std::move(d)});
    }
    if (!r.attributes_blob.empty())
        values.emplace_back(L"Attributes", MfRegistry::Value{kRegBinary, r.attributes_blob});
    return values;
}

std::wstring category_entry_key(const MftRegistration& r) {
    return join(join(kMftCategoriesKey, mft_clsid_key_text(r.category)), mft_clsid_key_text(*r.clsid));
}

} // namespace

u32 MfTransformRegistry::write_persistent(MfRegistry& reg, const MftRegistration& r, bool wow32) {
    if (!r.clsid) return E_INVALIDARG_HR;
    const std::wstring key = join(kMftTransformsKey, mft_clsid_key_text(*r.clsid));
    // Re-registration replaces the entry (registry semantics): the old key
    // and every category subkey of this CLSID go first.
    (void)reg.delete_tree(key, wow32);
    for (const auto& cat : reg.subkeys(kMftCategoriesKey, wow32)) {
        const std::wstring cat_key = join(kMftCategoriesKey, cat);
        for (const auto& sub : reg.subkeys(cat_key, wow32)) {
            auto g = mft_parse_guid_text(std::wstring_view(sub));
            if (g && *g == *r.clsid) (void)reg.delete_tree(join(cat_key, sub), wow32);
        }
    }
    u32 e = 0;
    for (const auto& [name, value] : persistent_values(r)) {
        if (e == 0) e = reg.set(key, name, value, wow32);
    }
    if (e == 0) e = reg.create_key(category_entry_key(r), wow32);
    return hresult_from_win32(e);
}

bool MfTransformRegistry::persistent_is_current(MfRegistry& reg, const MftRegistration& r, bool wow32) {
    if (!r.clsid || !reg.key_exists(category_entry_key(r), wow32)) return false;
    const std::wstring key = join(kMftTransformsKey, mft_clsid_key_text(*r.clsid));
    const auto want = persistent_values(r);
    if (reg.value_names(key, wow32).size() != want.size()) return false;
    for (const auto& [name, value] : want) {
        const auto have = reg.query(key, name, wow32);
        if (!have || have->reg_type != value.reg_type || have->data != value.data) return false;
    }
    return true;
}

u32 MfTransformRegistry::register_persistent(Marshaler& m, const MfGuid& clsid, const MfGuid& category,
                                             GuestAddr name, u32 flags, u32 c_in, GuestAddr in, u32 c_out,
                                             GuestAddr out, GuestAddr attributes) {
    MfRegistry* reg = registry();
    static std::once_flag once;
    if (reg == nullptr) return missing_registry(once, "MFTRegister");
    MftRegistration r;
    r.source = MftSource::Persistent;
    r.clsid = clsid;
    r.category = category;
    r.flags = flags;
    // MFTRegisterLocal's recorded "NULL name -> 80004003" is the rule for the
    // name argument of every registration call.
    if (name == 0 || !read_guest_string(m, name, r.name)) return E_POINTER_HR;
    auto ins = mft_read_guest_types(m, in, c_in);
    if (ins.hr != S_OK_HR) return ins.hr;
    auto outs = mft_read_guest_types(m, out, c_out);
    if (outs.hr != S_OK_HR) return outs.hr;
    r.inputs = std::move(ins.types);
    r.outputs = std::move(outs.types);
    u32 hr = S_OK_HR;
    r.attributes_blob = attributes_blob(m_rt, m, attributes, hr);
    if (hr & 0x80000000u) return hr;
    // Learn MFTRegister: a 32-bit process registers in the 32-bit view.
    return write_persistent(*reg, r, !m.cpu_is_64bit());
}

std::optional<std::wstring> MfTransformRegistry::find_transform_key(const MfGuid& clsid, bool wow32) const {
    MfRegistry* reg = registry();
    if (reg == nullptr) return std::nullopt;
    for (const auto& k : reg->subkeys(kMftTransformsKey, wow32)) {
        auto g = mft_parse_guid_text(std::wstring_view(k));
        if (g && *g == clsid) return k;
    }
    return std::nullopt;
}

u32 MfTransformRegistry::unregister_persistent(Marshaler& m, const MfGuid& clsid) {
    MfRegistry* reg = registry();
    static std::once_flag once;
    if (reg == nullptr) return missing_registry(once, "MFTUnregister");
    const bool wow32 = !m.cpu_is_64bit();
    if (auto k = find_transform_key(clsid, wow32)) (void)reg->delete_tree(join(kMftTransformsKey, *k), wow32);
    for (const auto& cat : reg->subkeys(kMftCategoriesKey, wow32)) {
        const std::wstring cat_key = join(kMftCategoriesKey, cat);
        for (const auto& sub : reg->subkeys(cat_key, wow32)) {
            auto g = mft_parse_guid_text(std::wstring_view(sub));
            if (g && *g == clsid) (void)reg->delete_tree(join(cat_key, sub), wow32);
        }
    }
    // Recorded "MFTUnregister(probe-a never registered) -> 00000000".
    return S_OK_HR;
}

namespace {

/// One Transforms\<clsid> key as a registration. Treatment of malformed data
/// a guest installer may have written with RegSetValueExW (never a crash,
/// never a partial registration of the rest of the list):
///   - (Default) not REG_SZ: empty name;
///   - InputTypes / OutputTypes not REG_BINARY or not a multiple of 32
///     bytes: treated as absent (no types of that direction);
///   - MFTFlags not a 4-byte REG_DWORD: treated as 0;
///   - Attributes not REG_BINARY or not an AFMI blob: treated as absent.
MftRegistration read_entry(MfRegistry& reg, const std::wstring& key, const MfGuid& clsid, const MfGuid& category,
                           bool wow32, u64 order) {
    MftRegistration r;
    r.source = MftSource::Persistent;
    r.clsid = clsid;
    r.category = category;
    r.order = order;
    if (auto v = reg.query(key, L"", wow32); v && v->reg_type == kRegSz) r.name = mf_reg_sz_text(v->data);
    for (int dir = 0; dir < 2; ++dir) {
        auto v = reg.query(key, dir == 0 ? L"InputTypes" : L"OutputTypes", wow32);
        if (!v || v->reg_type != kRegBinary) continue;
        if (auto t = mft_types_from_blob(v->data)) (dir == 0 ? r.inputs : r.outputs) = std::move(*t);
    }
    if (auto v = reg.query(key, L"MFTFlags", wow32); is_dword(v)) std::memcpy(&r.flags, v->data.data(), 4);
    if (auto v = reg.query(key, L"Attributes", wow32); v && v->reg_type == kRegBinary) {
        if (auto items = MfAttributeStore::parse_blob(v->data)) {
            r.attributes_blob = v->data;
            for (const auto& it : *items) {
                if (it.key == mft::MFT_CODEC_MERIT_Attribute && it.vt == kVtUi4) r.merit = it.u32v;
            }
        }
    }
    return r;
}

} // namespace

std::vector<MftRegistration> MfTransformRegistry::read_persistent(const MfGuid& category, bool wow32) const {
    std::vector<MftRegistration> out;
    MfRegistry* reg = registry();
    if (reg == nullptr) return out;
    // CLSID -> Transforms key name, whatever its text form.
    std::vector<std::pair<MfGuid, std::wstring>> keys;
    for (const auto& k : reg->subkeys(kMftTransformsKey, wow32)) {
        if (auto g = mft_parse_guid_text(std::wstring_view(k))) keys.emplace_back(*g, k);
    }
    const bool all = category == MfGuid{};
    u64 order = 0;
    for (const auto& cat : reg->subkeys(kMftCategoriesKey, wow32)) {
        auto cg = mft_parse_guid_text(std::wstring_view(cat));
        if (!cg || (!all && *cg != category)) continue;
        for (const auto& sub : reg->subkeys(join(kMftCategoriesKey, cat), wow32)) {
            auto g = mft_parse_guid_text(std::wstring_view(sub));
            if (!g) continue;
            auto k = std::find_if(keys.begin(), keys.end(), [&](const auto& p) { return p.first == *g; });
            // A Categories entry without its Transforms key is skipped.
            if (k == keys.end()) continue;
            out.push_back(read_entry(*reg, join(kMftTransformsKey, k->second), *g, *cg, wow32, order++));
        }
    }
    return out;
}

u32 MfTransformRegistry::get_info(Marshaler& m, const MfGuid& clsid, GuestAddr name_out, GuestAddr in_out,
                                  GuestAddr c_in_out, GuestAddr out_out, GuestAddr c_out_out, GuestAddr attrs_out) {
    // Recorded: every output is cleared first ("MFTGetInfo(CLSID_MSH265DecoderMFT)
    // -> 80070002 name=null in=null nin=0 out=null nout=0 attrs=null"), a count
    // is written even without its array ("pcIn with NULL ppIn -> 00000000
    // nin=0"), and an array without its count faults after the array pointer
    // was cleared ("ppIn with NULL pcIn: exception c0000005 in=null").
    const auto clear_ptr = [&](GuestAddr p) { return p == 0 || m.write_ptr(p, 0).is_ok(); };
    const auto store_u32 = [&](GuestAddr p, u32 v) {
        if (m.write_u32(p, v).is_ok()) return true;
        (void)m.raise_access_violation(true, p);
        return false;
    };
    if (!clear_ptr(name_out)) return E_POINTER_HR;
    if (!clear_ptr(in_out)) return E_POINTER_HR;
    if ((in_out != 0 || c_in_out != 0) && !store_u32(c_in_out, 0)) return E_POINTER_HR;
    if (!clear_ptr(out_out)) return E_POINTER_HR;
    if ((out_out != 0 || c_out_out != 0) && !store_u32(c_out_out, 0)) return E_POINTER_HR;
    if (!clear_ptr(attrs_out)) return E_POINTER_HR;

    MfRegistry* reg = registry();
    const bool wow32 = !m.cpu_is_64bit();
    auto key = find_transform_key(clsid, wow32);
    // Recorded: an unregistered CLSID is HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND).
    if (reg == nullptr || !key) return hresult_from_win32(kErrorFileNotFound);
    const MftRegistration r = read_entry(*reg, join(kMftTransformsKey, *key), clsid, MfGuid{}, wow32, 0);

    std::vector<GuestAddr> owned;
    const auto fail = [&](u32 hr) {
        for (GuestAddr p : owned) m_rt.task_free(p);
        (void)clear_ptr(name_out);
        (void)clear_ptr(in_out);
        (void)clear_ptr(out_out);
        return hr;
    };
    if (name_out != 0) {
        const GuestAddr p = m_rt.task_alloc((r.name.size() + 1) * 2);
        if (p == 0) return fail(E_OUTOFMEMORY_HR);
        owned.push_back(p);
        const auto b = mf_reg_sz(r.name);
        if (m.memory().write_bytes(p, b.data(), b.size()).is_err() || m.write_ptr(name_out, p).is_err())
            return fail(E_POINTER_HR);
    }
    for (int dir = 0; dir < 2; ++dir) {
        const auto& types = dir == 0 ? r.inputs : r.outputs;
        const GuestAddr arr_out = dir == 0 ? in_out : out_out;
        const GuestAddr cnt_out = dir == 0 ? c_in_out : c_out_out;
        if (arr_out == 0) continue;
        GuestAddr p = 0;
        if (!types.empty()) {
            p = m_rt.task_alloc(types.size() * kMftTypeInfoBytes);
            if (p == 0) return fail(E_OUTOFMEMORY_HR);
            owned.push_back(p);
            if (!mft_write_guest_types(m, p, types)) return fail(E_POINTER_HR);
        }
        if (m.write_ptr(arr_out, p).is_err()) return fail(E_POINTER_HR);
        (void)m.write_u32(cnt_out, static_cast<u32>(types.size()));
    }
    if (attrs_out != 0) {
        // Recorded "attrs=set attrs count=0" for keys without Attributes.
        auto obj = std::make_shared<MfAttributeObject>(m_rt);
        if (!r.attributes_blob.empty()) (void)obj->attrs.from_blob_bytes(m, r.attributes_blob);
        const GuestAddr cell = m_rt.table.create(m, obj, MfIface::Attributes);
        if (cell == 0) return fail(E_OUTOFMEMORY_HR);
        (void)m.write_ptr(attrs_out, cell);
    }
    return S_OK_HR;
}

// ---------------------------------------------------------------------------
// Process-local registrations
// ---------------------------------------------------------------------------

u32 MfTransformRegistry::register_local(Marshaler& m, GuestAddr factory, const MfGuid* clsid,
                                        const MfGuid& category, GuestAddr name, u32 flags, u32 c_in,
                                        GuestAddr in, u32 c_out, GuestAddr out) {
    // Recorded "MFTRegisterLocalByCLSID(GUID_NULL) -> 80070057".
    if (clsid != nullptr && *clsid == MfGuid{}) return E_INVALIDARG_HR;
    MftRegistration r;
    r.source = MftSource::Local;
    r.category = category;
    r.flags = flags;
    // Recorded "MFTRegisterLocal NULL name -> 80004003".
    if (name == 0 || !read_guest_string(m, name, r.name)) return E_POINTER_HR;
    auto ins = mft_read_guest_types(m, in, c_in);
    if (ins.hr != S_OK_HR) return ins.hr;
    auto outs = mft_read_guest_types(m, out, c_out);
    if (outs.hr != S_OK_HR) return outs.hr;
    r.inputs = std::move(ins.types);
    r.outputs = std::move(outs.types);
    if (clsid != nullptr) {
        r.clsid = *clsid;
    } else {
        // Recorded "MFTRegisterLocal(NULL factory) -> 00000000": accepted;
        // there is no factory to enumerate or activate, so nothing is kept.
        if (factory == 0) return S_OK_HR;
        r.class_factory = factory;
        // Recorded "MFTRegisterLocal(factory-a, Flags=0) -> 00000000 refs+1".
        m_rt.add_ref(m, factory);
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    r.order = ++m_local_seq;
    if (factory != 0) {
        // Recorded "MFTRegisterLocal(factory-a) twice -> 00000000 entries 1 -> 1"
        // and "MFTUnregisterLocal(factory-a) -> 00000000 refs-2": one entry,
        // holding a reference per registration, updated to the latest call.
        for (auto& e : m_local) {
            if (e.reg.class_factory == factory) {
                r.order = e.reg.order;
                e.reg = std::move(r);
                ++e.factory_refs;
                return S_OK_HR;
            }
        }
    }
    m_local.push_back(LocalEntry{std::move(r), factory != 0 ? 1u : 0u, ++m_entry_ids, 0});
    return S_OK_HR;
}

void MfTransformRegistry::retire_locked(std::vector<LocalEntry>& removed, std::vector<LocalEntry>& release) {
    for (auto& e : removed) {
        if (e.pins != 0) m_retired.push_back(std::move(e));
        else release.push_back(std::move(e));
    }
    removed.clear();
}

void MfTransformRegistry::release_entries(Marshaler& m, std::vector<LocalEntry>& entries) {
    // Released with no lock held: a guest Release may re-enter.
    for (auto& e : entries) {
        for (u32 i = 0; i < e.factory_refs; ++i) (void)m_rt.release(m, e.reg.class_factory);
    }
    entries.clear();
}

u32 MfTransformRegistry::unregister_local(Marshaler& m, GuestAddr factory) {
    std::vector<LocalEntry> gone;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        std::vector<LocalEntry> removed;
        if (factory == 0) {
            // mfapi.h: NULL unregisters every local MFT; recorded S_OK with
            // and without entries.
            removed.swap(m_local);
        } else {
            auto it = std::find_if(m_local.begin(), m_local.end(),
                                   [&](const LocalEntry& e) { return e.reg.class_factory == factory; });
            if (it == m_local.end()) return HR_NOT_FOUND;
            removed.push_back(std::move(*it));
            m_local.erase(it);
        }
        retire_locked(removed, gone);
    }
    release_entries(m, gone);
    return S_OK_HR;
}

void MfTransformRegistry::unpin(Marshaler& m, const std::vector<u64>& ids) {
    std::vector<LocalEntry> gone;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (u64 id : ids) {
            auto live = std::find_if(m_local.begin(), m_local.end(), [&](const LocalEntry& e) { return e.id == id; });
            if (live != m_local.end()) {
                --live->pins;
                continue;
            }
            auto ret = std::find_if(m_retired.begin(), m_retired.end(), [&](const LocalEntry& e) { return e.id == id; });
            if (ret == m_retired.end()) continue;
            if (--ret->pins == 0) {
                gone.push_back(std::move(*ret));
                m_retired.erase(ret);
            }
        }
    }
    release_entries(m, gone);
}

u32 MfTransformRegistry::unregister_local_by_clsid(Marshaler& m, const MfGuid& clsid) {
    (void)m;
    // Recorded "MFTUnregisterLocalByCLSID(GUID_NULL) with a factory
    // registration -> 80070057 factory-a=1".
    if (clsid == MfGuid{}) return E_INVALIDARG_HR;
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = std::find_if(m_local.begin(), m_local.end(), [&](const LocalEntry& e) {
        return e.reg.class_factory == 0 && e.reg.clsid && *e.reg.clsid == clsid;
    });
    if (it == m_local.end()) return HR_NOT_FOUND;
    m_local.erase(it);
    return S_OK_HR;
}

void MfTransformRegistry::clear_local(Marshaler& m) { (void)unregister_local(m, 0); }

usize MfTransformRegistry::local_count() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_local.size();
}

// ---------------------------------------------------------------------------
// Packaged registrations and host classes
// ---------------------------------------------------------------------------

void MfTransformRegistry::register_host_class(const MfGuid& clsid, HostFactory f) {
    std::lock_guard<std::mutex> lock(m_mutex);
    for (auto& [g, h] : m_host_classes) {
        if (g == clsid) { h = std::move(f); return; }
    }
    m_host_classes.emplace_back(clsid, std::move(f));
}

std::optional<MfTransformRegistry::HostFactory> MfTransformRegistry::host_class(const MfGuid& clsid) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const auto& [g, h] : m_host_classes) {
        if (g == clsid) return h;
    }
    return std::nullopt;
}

void MfTransformRegistry::add_packaged(MftRegistration r) {
    std::lock_guard<std::mutex> lock(m_mutex);
    r.source = MftSource::Packaged;
    r.order = m_packaged.size();
    for (auto& p : m_packaged) {
        if (p.name == r.name) { r.order = p.order; p = std::move(r); return; }
    }
    m_packaged.push_back(std::move(r));
}

void MfTransformRegistry::register_packaged_host(std::u16string_view name, HostFactory f) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_packaged_hosts[std::u16string(name)] = std::move(f);
}

std::optional<MfTransformRegistry::HostFactory> MfTransformRegistry::packaged_host(std::u16string_view name) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_packaged_hosts.find(std::u16string(name));
    if (it == m_packaged_hosts.end()) return std::nullopt;
    return it->second;
}

MfTransformRegistry::Snapshot MfTransformRegistry::snapshot(const MfGuid& category, bool wow32) const {
    Snapshot s;
    const bool all = category == MfGuid{};
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto& e : m_local) {
            if (all || e.reg.category == category) s.local.push_back(e.reg);
        }
        for (const auto& p : m_packaged) {
            if (all || p.category == category) s.packaged.push_back(p);
        }
    }
    // The registry is read with no MF lock held.
    s.persistent = read_persistent(category, wow32);
    return s;
}

MfTransformRegistry::Snapshot MfTransformRegistry::snapshot_for_activation(Marshaler& m, const MfGuid& category,
                                                                           bool wow32) {
    Snapshot s;
    const bool all = category == MfGuid{};
    std::vector<u64> pinned;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto& e : m_local) {
            if (!all && e.reg.category != category) continue;
            s.local.push_back(e.reg);
            if (e.reg.class_factory != 0) {
                // Host bookkeeping only: the registry's references cannot be
                // released until this snapshot's own AddRef below is done.
                ++e.pins;
                pinned.push_back(e.id);
                s.factory_refs.push_back(e.reg.class_factory);
            }
        }
        for (const auto& p : m_packaged) {
            if (all || p.category == category) s.packaged.push_back(p);
        }
    }
    // The guest AddRefs run with no lock held, on factories the pins keep alive.
    for (GuestAddr f : s.factory_refs) m_rt.add_ref(m, f);
    unpin(m, pinned);
    s.persistent = read_persistent(category, wow32);
    return s;
}

} // namespace vitreo::winapi::mfplat
