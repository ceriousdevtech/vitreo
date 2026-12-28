// SPDX-License-Identifier: LGPL-2.1-only
/// @file tsf_profiles.cpp
/// @brief Input processor profiles, categories, display attributes and the
/// language bar.
/// Measured rows: tests/oracle_data/msctf_tsf_probe{32,64}.expected, sections
/// "profiles", "categories" and "language bar".
///
/// The profiles are the keyboard layouts user32 has loaded; Vitreo loads no
/// text services, so no profile of one exists and none can be registered.
/// A layout change made outside these interfaces does not reach
/// ITfInputProcessorProfileActivationSink.

#include "tsf_internal.hpp"

#include <algorithm>
#include <cstring>

namespace vitreo::winapi::inline msctf {
namespace tsf {

namespace {

constexpr u32 kTypeInputProcessor = 1, kTypeKeyboardLayout = 2;  // TF_PROFILETYPE_*
constexpr u32 kFlagActive = 1, kFlagEnabled = 2;                 // TF_IPP_FLAG_*
constexpr u32 kForProcess = 0x10000000u, kDontCareLanguage = 4;  // TF_IPPMF_*

struct Layout { u64 hkl; u16 language() const { return static_cast<u16>(hkl & 0xFFFFu); } };

Layout current_layout(Tsf& t, Marshaler& m) { return {t.user32(m, "GetKeyboardLayout", {0})}; }

std::vector<Layout> layouts(Tsf& t, Marshaler& m) {
    const u32 count = std::min(static_cast<u32>(t.user32(m, "GetKeyboardLayoutList", {0, 0})), 256u);
    std::vector<Layout> list;
    if (count == 0) return list;
    const u32 p = static_cast<u32>(pointer_size(m));
    Scratch s(t, m, count * p);
    if (!s.ok()) return list;
    const u32 got = std::min(static_cast<u32>(t.user32(m, "GetKeyboardLayoutList", {count, s.at()})), count);
    for (u32 i = 0; i < got; ++i) list.push_back({s.ptr_at(i * p)});
    return list;
}

bool same_layout(const Layout& a, const Layout& b) { return static_cast<u32>(a.hkl) == static_cast<u32>(b.hkl); }

/// TF_INPUTPROCESSORPROFILE of a keyboard layout.
std::vector<u8> profile_bytes(Marshaler& m, const Layout& layout, bool active) {
    const bool wide = m.cpu_is_64bit();
    std::vector<u8> b(wide ? 88 : 72);
    const auto put = [&](usize at, const auto& v) { std::memcpy(b.data() + at, &v, sizeof v); };
    put(0, kTypeKeyboardLayout);
    put(4, layout.language());
    put(40, kTipKeyboard);  // clsid and guidProfile stay GUID_NULL
    if (wide) put(72, layout.hkl);
    else put(64, static_cast<u32>(layout.hkl));
    put(wide ? 80 : 68, kFlagEnabled | (active ? kFlagActive : 0u));
    return b;
}

void write_blob(Marshaler& m, GuestAddr at, const std::vector<u8>& b) {
    (void)m.memory().write_bytes(at, reinterpret_cast<const Byte*>(b.data()), b.size());
}

/// Makes @p to the active layout and tells the thread manager's sinks.
u32 activate_layout(Tsf& t, Marshaler& m, const Layout& to, bool process) {
    const Layout from = current_layout(t, m);
    if (same_layout(from, to)) return S_OK_;
    constexpr u64 kSetForProcess = 0x100;  // KLF_SETFORPROCESS
    if (t.user32(m, "ActivateKeyboardLayout", {to.hkl, process ? kSetForProcess : 0}) == 0) return E_FAIL_;
    const auto tm = t.thread_manager();
    Scratch ids(t, m, 2 * sizeof(Guid));
    if (!tm || !ids.ok()) return S_OK_;
    write_guid(m, ids.at(sizeof(Guid)), kTipKeyboard);
    const GuestAddr none = ids.at(), category = ids.at(sizeof(Guid));
    // OnActivated(type, langid, clsid, catid, guidProfile, hkl, flags)
    for (const auto& [layout, flags] : {std::pair{from, 0u}, std::pair{to, 1u /* TF_IPSINK_FLAG_ACTIVE */}}) {
        tm->sinks.notify(t, m, Called::ITfInputProcessorProfileActivationSink, 3,
                         {kTypeKeyboardLayout, layout.language(), none, category, none, layout.hkl, flags});
    }
    return S_OK_;
}

u32 change_language(Tsf& t, Marshaler& m, Sinks& sinks, u16 language) {
    const auto list = layouts(t, m);
    const auto to = std::find_if(list.begin(), list.end(), [&](const Layout& l) { return l.language() == language; });
    if (language == 0 || to == list.end()) return E_FAIL_;
    if (current_layout(t, m).language() == language) return S_OK_;
    // ITfLanguageProfileNotifySink: OnLanguageChange(langid, BOOL* accept) 3, OnLanguageChanged 4.
    if (sinks.any(Called::ITfLanguageProfileNotifySink)) {
        Scratch accept(t, m, 4);
        if (!accept.ok()) return E_OUTOFMEMORY_;
        (void)m.write_u32(accept.at(), 1);
        sinks.notify(t, m, Called::ITfLanguageProfileNotifySink, 3, {language, accept.at()});
        if (accept.u32_at() == 0) return E_FAIL_;
    }
    if (const u32 hr = activate_layout(t, m, *to, true); failed(hr)) return hr;
    sinks.notify(t, m, Called::ITfLanguageProfileNotifySink, 4);
    return S_OK_;
}

u32 refuse(const char* what) {
    unimplemented(what);
    return E_FAIL_;
}

u32 profiles(Tsf& t, Marshaler& m, Sinks& sinks, u32 slot) {
    switch (slot) {
    case slot::ITfInputProcessorProfiles_GetCurrentLanguage: {
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return E_INVALIDARG_;
        (void)m.write_u16(out, current_layout(t, m).language());
        return S_OK_;
    }
    case slot::ITfInputProcessorProfiles_GetLanguageList: {
        const GuestAddr out = m.arg_ptr(1), count = m.arg_ptr(2);
        if (out == 0 || count == 0) return E_INVALIDARG_;
        std::vector<u16> languages;
        for (const Layout& l : layouts(t, m)) {
            if (std::find(languages.begin(), languages.end(), l.language()) == languages.end()) languages.push_back(l.language());
        }
        const GuestAddr list = t.com.co_task_mem_alloc_guest(std::max<usize>(languages.size() * 2, 2));
        (void)m.write_ptr(out, list);
        (void)m.write_u32(count, list == 0 ? 0 : static_cast<u32>(languages.size()));
        if (list == 0) return E_OUTOFMEMORY_;
        for (usize i = 0; i < languages.size(); ++i) (void)m.write_u16(list + i * 2, languages[i]);
        return S_OK_;
    }
    case slot::ITfInputProcessorProfiles_ChangeCurrentLanguage:
        return change_language(t, m, sinks, static_cast<u16>(m.arg32(1)));
    case slot::ITfInputProcessorProfiles_EnumInputProcessorInfo: {
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return E_INVALIDARG_;
        return t.give_enumerator(m, Iface::IEnumGUID, sizeof(Guid), {}, out);
    }
    case slot::ITfInputProcessorProfiles_EnumLanguageProfiles: {
        // Only text services have language profiles.
        const GuestAddr out = m.arg_ptr(2);
        if (out == 0) return E_INVALIDARG_;
        constexpr u32 kLanguageProfileBytes = 76;  // TF_LANGUAGEPROFILE
        return t.give_enumerator(m, Iface::IEnumTfLanguageProfiles, kLanguageProfileBytes, {}, out);
    }
    case slot::ITfInputProcessorProfiles_GetDefaultLanguageProfile: {
        // The layout, spelled {HKL-0000-0000-0000-000000000000}.
        const u16 language = static_cast<u16>(m.arg32(1));
        const GuestAddr clsid = m.arg_ptr(3), profile = m.arg_ptr(4);
        if (m.arg_ptr(2) == 0 || clsid == 0 || profile == 0) return E_INVALIDARG_;
        Guid id{};
        for (const Layout& l : layouts(t, m)) {
            if (l.language() != language) continue;
            const u32 value = static_cast<u32>(l.hkl);
            std::memcpy(&id, &value, sizeof value);
            break;
        }
        write_guid(m, clsid, kGuidNull);
        write_guid(m, profile, id);
        return S_OK_;
    }
    case slot::ITfInputProcessorProfiles_GetActiveLanguageProfile: {
        const auto clsid = read_guid(m, m.arg_ptr(1));
        const GuestAddr language = m.arg_ptr(2), profile = m.arg_ptr(3);
        if (!clsid || language == 0 || profile == 0) return E_INVALIDARG_;
        const bool keyboard = same(*clsid, kTipKeyboard);
        (void)m.write_u16(language, keyboard ? current_layout(t, m).language() : u16{0});
        write_guid(m, profile, kGuidNull);
        return keyboard ? S_OK_ : S_FALSE_;
    }
    case slot::ITfInputProcessorProfiles_EnableLanguageProfile: return S_OK_;
    case slot::ITfInputProcessorProfiles_IsEnabledLanguageProfile: {
        const GuestAddr out = m.arg_ptr(4);
        if (out == 0) return E_INVALIDARG_;
        (void)m.write_u32(out, 0);
        return S_OK_;
    }
    case slot::ITfInputProcessorProfiles_Unregister:
        // Measured for an unknown text service: S_OK on x86, E_FAIL on x64.
        return m.cpu_is_64bit() ? E_FAIL_ : S_OK_;
    case slot::ITfInputProcessorProfiles_Register:
    case slot::ITfInputProcessorProfiles_AddLanguageProfile:
        return refuse("ITfInputProcessorProfiles: registering a text service");
    // For a text service that is not registered, as every one is here.
    case slot::ITfInputProcessorProfiles_RemoveLanguageProfile:
    case slot::ITfInputProcessorProfiles_SetDefaultLanguageProfile:
    case slot::ITfInputProcessorProfiles_ActivateLanguageProfile:
    case slot::ITfInputProcessorProfiles_GetLanguageProfileDescription:
    case slot::ITfInputProcessorProfiles_EnableLanguageProfileByDefault:
    case slot::ITfInputProcessorProfiles_SubstituteKeyboardLayout:
    case slot::ITfInputProcessorProfilesEx_SetLanguageProfileDisplayName: return E_FAIL_;
    default: return E_NOTIMPL_;
    }
}

u32 profile_mgr(Tsf& t, Marshaler& m, u32 slot) {
    switch (slot) {
    case slot::ITfInputProcessorProfileMgr_ActivateProfile:
    case slot::ITfInputProcessorProfileMgr_DeactivateProfile:
    case slot::ITfInputProcessorProfileMgr_GetProfile: {
        const u32 type = m.arg32(1);
        const u16 language = static_cast<u16>(m.arg32(2));
        const Layout wanted{m.arg_ptr(5)};
        const bool get = slot == slot::ITfInputProcessorProfileMgr_GetProfile;
        const GuestAddr out = get ? m.arg_ptr(6) : 0;
        const u32 flags = get ? 0 : m.arg32(6);
        if (type != kTypeInputProcessor && type != kTypeKeyboardLayout) return E_INVALIDARG_;
        if (get && out == 0) return E_INVALIDARG_;
        if (type == kTypeInputProcessor) return E_FAIL_;  // none is registered
        const auto list = layouts(t, m);
        const auto found = std::find_if(list.begin(), list.end(), [&](const Layout& l) {
            return same_layout(l, wanted) && l.language() == language;
        });
        if (found == list.end()) return get ? E_INVALIDARG_ : E_FAIL_;
        const Layout now = current_layout(t, m);
        if (get) {
            write_blob(m, out, profile_bytes(m, *found, same_layout(*found, now)));
            return S_OK_;
        }
        if (slot == slot::ITfInputProcessorProfileMgr_DeactivateProfile) {
            return refuse("ITfInputProcessorProfileMgr::DeactivateProfile: a keyboard layout");
        }
        if (now.language() != language) {
            // Learn: another input language than the current one fails, or
            // with this flag waits until the user switches to it.
            if ((flags & kDontCareLanguage) == 0) return E_FAIL_;
            return refuse("ITfInputProcessorProfileMgr::ActivateProfile: TF_IPPMF_DONTCARECURRENTINPUTLANGUAGE");
        }
        return activate_layout(t, m, *found, (flags & kForProcess) != 0);
    }
    case slot::ITfInputProcessorProfileMgr_EnumProfiles: {
        const u16 language = static_cast<u16>(m.arg32(1));
        const GuestAddr out = m.arg_ptr(2);
        if (out == 0) return E_INVALIDARG_;
        const Layout now = current_layout(t, m);
        std::vector<std::vector<u8>> blocks;
        for (const Layout& l : layouts(t, m)) {
            if (language == 0 || l.language() == language) blocks.push_back(profile_bytes(m, l, same_layout(l, now)));
        }
        return t.give_enumerator(m, Iface::IEnumTfInputProcessorProfiles, m.cpu_is_64bit() ? 88 : 72,
                                 std::move(blocks), out);
    }
    case slot::ITfInputProcessorProfileMgr_GetActiveProfile: {
        const auto category = read_guid(m, m.arg_ptr(1));
        const GuestAddr out = m.arg_ptr(2);
        if (!category || out == 0 || !same(*category, kTipKeyboard)) return E_INVALIDARG_;
        write_blob(m, out, profile_bytes(m, current_layout(t, m), true));
        return S_OK_;
    }
    case slot::ITfInputProcessorProfileMgr_ReleaseInputProcessor: return S_OK_;
    case slot::ITfInputProcessorProfileMgr_RegisterProfile:
        return refuse("ITfInputProcessorProfileMgr: registering a text service");
    case slot::ITfInputProcessorProfileMgr_UnregisterProfile: return E_FAIL_;  // none is registered
    default: return E_NOTIMPL_;
    }
}

} // namespace

void Profiles::closing(Tsf& t, Marshaler& m) { sinks.clear(t, m); }

u32 Profiles::call(Tsf& t, Marshaler& m, Iface iface, u32 slot) {
    switch (iface) {
    case Iface::ITfInputProcessorProfilesEx:
    case Iface::ITfInputProcessorProfiles: return profiles(t, m, sinks, slot);
    case Iface::ITfInputProcessorProfileMgr: return profile_mgr(t, m, slot);
    case Iface::ITfInputProcessorProfileSubstituteLayout: {
        const GuestAddr out = m.arg_ptr(4);
        if (out == 0) return E_INVALIDARG_;
        (void)m.write_ptr(out, 0);
        return E_FAIL_;
    }
    case Iface::ITfSource: {
        constexpr Called accepted[] = {Called::ITfLanguageProfileNotifySink};
        return slot == slot::ITfSource_AdviseSink ? sinks.advise(t, m, accepted) : sinks.unadvise(t, m);
    }
    default: return E_NOTIMPL_;
    }
}

// ---- display attributes ------------------------------------------------------

u32 display_attribute_call(Tsf& t, Marshaler& m, u32 slot) {
    // Text services bring the attributes, so there are none.
    switch (slot) {
    case slot::ITfDisplayAttributeMgr_OnUpdateInfo:
        if (const auto tm = t.thread_manager()) {
            tm->sinks.notify(t, m, Called::ITfDisplayAttributeNotifySink, 3 /* OnUpdateInfo */);
        }
        return S_OK_;
    case slot::ITfDisplayAttributeMgr_EnumDisplayAttributeInfo: {
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return E_INVALIDARG_;
        return t.give_enumerator(m, Iface::IEnumTfDisplayAttributeInfo, {}, out);
    }
    case slot::ITfDisplayAttributeMgr_GetDisplayAttributeInfo: {
        const GuestAddr out = m.arg_ptr(2);
        if (out == 0) return E_INVALIDARG_;
        (void)m.write_ptr(out, 0);
        return E_FAIL_;
    }
    default: return E_NOTIMPL_;
    }
}
u32 DisplayAttributes::call(Tsf& t, Marshaler& m, Iface, u32 slot) { return display_attribute_call(t, m, slot); }

// ---- categories --------------------------------------------------------------

u32 category_call(Tsf& t, Marshaler& m, u32 slot) {
    const auto atom = [&](u32 id) -> std::optional<Guid> {
        std::lock_guard lock(t.atoms_mutex);
        if (id == 0 || id > t.atoms.size()) return std::nullopt;
        return t.atoms[id - 1];
    };
    switch (slot) {
    case slot::ITfCategoryMgr_RegisterGUID: {
        const auto id = read_guid(m, m.arg_ptr(1));
        const GuestAddr out = m.arg_ptr(2);
        if (!id || out == 0) return E_FAIL_;
        u32 number = 0;
        {
            std::lock_guard lock(t.atoms_mutex);
            for (usize i = 0; i < t.atoms.size(); ++i) if (same(t.atoms[i], *id)) number = static_cast<u32>(i + 1);
            if (number == 0) {
                t.atoms.push_back(*id);
                number = static_cast<u32>(t.atoms.size());
            }
        }
        (void)m.write_u32(out, number);
        return S_OK_;
    }
    case slot::ITfCategoryMgr_GetGUID: {
        const auto id = atom(m.arg32(1));
        const GuestAddr out = m.arg_ptr(2);
        if (out == 0) return E_INVALIDARG_;
        write_guid(m, out, id.value_or(kGuidNull));
        return id ? S_OK_ : E_FAIL_;
    }
    case slot::ITfCategoryMgr_IsEqualTfGuidAtom: {
        const auto id = atom(m.arg32(1));
        const auto other = read_guid(m, m.arg_ptr(2));
        const GuestAddr out = m.arg_ptr(3);
        if (out == 0 || !other) return E_INVALIDARG_;
        (void)m.write_u32(out, id && same(*id, *other) ? 1u : 0u);
        return id ? S_OK_ : E_FAIL_;
    }
    case slot::ITfCategoryMgr_GetGUIDDescription:
    case slot::ITfCategoryMgr_GetGUIDDWORD: {
        const GuestAddr out = m.arg_ptr(2);
        if (out == 0) return E_INVALIDARG_;
        if (slot == slot::ITfCategoryMgr_GetGUIDDWORD) (void)m.write_u32(out, 0);
        else (void)m.write_ptr(out, 0);
        return E_FAIL_;
    }
    case slot::ITfCategoryMgr_EnumCategoriesInItem:
    case slot::ITfCategoryMgr_EnumItemsInCategory: {
        const GuestAddr out = m.arg_ptr(2);
        if (out == 0) return E_INVALIDARG_;
        return t.give_enumerator(m, Iface::IEnumGUID, sizeof(Guid), {}, out);
    }
    case slot::ITfCategoryMgr_FindClosestCategory: {
        const GuestAddr out = m.arg_ptr(2);
        if (out == 0) return E_INVALIDARG_;
        write_guid(m, out, kGuidNull);
        return S_OK_;
    }
    case slot::ITfCategoryMgr_RegisterCategory:
    case slot::ITfCategoryMgr_RegisterGUIDDescription:
    case slot::ITfCategoryMgr_RegisterGUIDDWORD: return refuse("ITfCategoryMgr: registering for a text service");
    case slot::ITfCategoryMgr_UnregisterCategory:
    case slot::ITfCategoryMgr_UnregisterGUIDDescription:
    case slot::ITfCategoryMgr_UnregisterGUIDDWORD: return E_FAIL_;  // nothing is registered
    default: return E_NOTIMPL_;
    }
}
u32 Categories::call(Tsf& t, Marshaler& m, Iface, u32 slot) { return category_call(t, m, slot); }

// ---- language bar ------------------------------------------------------------

u32 LangBar::call(Tsf&, Marshaler& m, Iface, u32 slot) {
    // There is no language bar: it reads as hidden and has no threads.
    constexpr u32 kHidden = 8;  // TF_SFT_HIDDEN
    switch (slot) {
    case slot::ITfLangBarMgr_GetShowFloatingStatus: {
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return E_INVALIDARG_;
        (void)m.write_u32(out, kHidden);
        return S_OK_;
    }
    case slot::ITfLangBarMgr_ShowFloating:
        return m.arg32(1) == kHidden ? S_OK_ : refuse("ITfLangBarMgr::ShowFloating");
    case slot::ITfLangBarMgr_GetInputProcessorProfiles:
    case slot::ITfLangBarMgr_GetThreadLangBarItemMgr: {
        const GuestAddr out = m.arg_ptr(2);
        if (out == 0) return E_INVALIDARG_;
        (void)m.write_ptr(out, 0);
        return m.arg32(1) == 0 ? E_FAIL_ : refuse("ITfLangBarMgr: another thread's managers");
    }
    case slot::ITfLangBarMgr_AdviseEventSink:
        return m.arg_ptr(1) == 0 || m.arg_ptr(4) == 0 ? E_INVALIDARG_ : refuse("ITfLangBarMgr::AdviseEventSink");
    case slot::ITfLangBarMgr_UnadviseEventSink: return E_FAIL_;  // no sink was taken
    default: return refuse("ITfLangBarMgr: marshaling, focus and modal input");
    }
}

u32 lang_bar_item_call(Tsf& t, Marshaler& m, u32 slot) {
    switch (slot) {
    case slot::ITfLangBarItemMgr_GetItemNum: {
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return E_INVALIDARG_;
        (void)m.write_u32(out, 0);
        return S_OK_;
    }
    case slot::ITfLangBarItemMgr_EnumItems: {
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return E_INVALIDARG_;
        return t.give_enumerator(m, Iface::IEnumTfLangBarItems, {}, out);
    }
    case slot::ITfLangBarItemMgr_GetItem: {
        const GuestAddr out = m.arg_ptr(2);
        if (out == 0) return E_INVALIDARG_;
        (void)m.write_ptr(out, 0);
        return S_FALSE_;
    }
    case slot::ITfLangBarItemMgr_GetItems: {
        const u32 want = m.arg32(1);
        const GuestAddr fetched = m.arg_ptr(5);
        if (fetched != 0) (void)m.write_u32(fetched, 0);
        return want == 0 ? S_OK_ : S_FALSE_;
    }
    case slot::ITfLangBarItemMgr_GetItemFloatingRect: {
        const GuestAddr out = m.arg_ptr(3);
        if (out == 0) return E_INVALIDARG_;
        for (u32 i = 0; i < 16; i += 4) (void)m.write_u32(out + i, 0);
        return S_OK_;
    }
    case slot::ITfLangBarItemMgr_AddItem:
    case slot::ITfLangBarItemMgr_RemoveItem:
        if (m.arg_ptr(1) == 0) return E_INVALIDARG_;
        return slot == slot::ITfLangBarItemMgr_RemoveItem ? E_FAIL_ : refuse("ITfLangBarItemMgr::AddItem");
    case slot::ITfLangBarItemMgr_AdviseItemSink:
    case slot::ITfLangBarItemMgr_AdviseItemsSink: return refuse("ITfLangBarItemMgr: item sinks");
    default: return E_FAIL_;  // GetItemsStatus, UnadviseItemSink(s): nothing is known
    }
}
u32 LangBarItems::call(Tsf& t, Marshaler& m, Iface, u32 slot) { return lang_bar_item_call(t, m, slot); }

} // namespace tsf
} // namespace vitreo::winapi::msctf
