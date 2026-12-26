// SPDX-License-Identifier: LGPL-2.1-only
/// @file com_system_monikers.cpp
/// @brief MkParseDisplayName and the monikers it builds: the file moniker,
///        the class moniker ("clsid:"), the "new:" moniker and the generic
///        composite.
///
/// Contract: Learn "MkParseDisplayName" / "IMoniker" and
/// tools/oracle_probe/ole_moniker_storage_date_probe.c, measured in
/// tests/oracle_data/ole_moniker_storage_date_probe{32,64}.expected ("parse"):
///  - a NULL argument or an empty name is E_INVALIDARG with pchEaten and
///    ppmk untouched; otherwise both are cleared first;
///  - "@ProgID..." hands the whole name to the ProgID class object's
///    IParseDisplayName (CO_E_CLASSSTRING for an unknown ProgID, the
///    CoGetClassObject failure otherwise, e.g. E_NOINTERFACE);
///    "@clsid:" and "@device:" are the class and device monikers;
///  - "clsid:" + a GUID (braces optional) + an optional ':' is a class moniker
///    (display "clsid:XXXXXXXX-...:", MKSYS_CLASSMONIKER), MK_E_SYNTAX for a
///    malformed GUID; "new:" + GUID is the new moniker (not a system
///    moniker, display "new:{GUID}"), CO_E_CLASSSTRING for a malformed one;
///    "device:" is a device moniker; "file:" + path a file moniker; another
///    "ProgID:" prefix whose class object has no IParseDisplayName is parsed
///    as a path;
///  - a path is a file moniker for its longest prefix (ending at a '!' or the
///    end) naming an existing file ('/' becomes '\'); none is MK_E_CANTOPENFILE
///    for a drive or rooted path and MK_E_SYNTAX otherwise;
///  - text after a prefix is parsed by the object the prefix names; when that
///    fails, ppmk is the prefix's moniker and pchEaten its length (a file
///    without a registered class: MK_E_INVALIDEXTENSION).

#include "com_core.hpp"
#include "com_system_monikers.hpp"
#include "ole_guid_internal.hpp"
#include "system_device_enum.hpp"

#include "capsule/registry/registry.hpp"
#include "capsule/vfs/vfs.hpp"
#include "winapi/core/guest_text.hpp"
#include "winapi/core/marshaler.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace vitreo::winapi::inline ole32 {

namespace {

constexpr u32 kSOk = 0;
constexpr u32 kSFalse = 1;
constexpr u32 kENotImpl = 0x80004001u;
constexpr u32 kENoInterface = 0x80004002u;
constexpr u32 kEPointer = 0x80004003u;
constexpr u32 kEInvalidArg = 0x80070057u;
constexpr u32 kEOutOfMemory = 0x8007000Eu;
constexpr u32 kMkSReducedToSelf = 0x000401E2u;
constexpr u32 kMkENeedGeneric = 0x800401E2u;
constexpr u32 kMkESyntax = 0x800401E4u;
constexpr u32 kMkEInvalidExtension = 0x800401E6u;
constexpr u32 kMkECantOpenFile = 0x800401EAu;
constexpr u32 kCoEClassString = 0x800401F3u;
constexpr u32 kClsctxAll = 0x17u;  // CLSCTX_ALL (objbase.h)

// MKSYS_* (objidl.h).
constexpr u32 kMksysNone = 0;
constexpr u32 kMksysGenericComposite = 1;
constexpr u32 kMksysFileMoniker = 2;
constexpr u32 kMksysClassMoniker = 7;

constexpr Guid kIidIMoniker{0x0000000Fu, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr Guid kIidIEnumMoniker{0x00000102u, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr Guid kIidIParseDisplayName{0x0000011Au, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr Guid kClsidFileMoniker{0x00000303u, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr Guid kClsidCompositeMoniker{0x00000309u, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr Guid kClsidClassMoniker{0x0000031Au, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr Guid kClsidNewMoniker{0xECABAFC6u, 0x7F19, 0x11D2, {0x97, 0x8E, 0x00, 0x00, 0xF8, 0x75, 0x7E, 0x2A}};

enum class Kind : u8 { File, Class, New, Composite };

struct Moniker {
    u32 refs = 1;
    Kind kind = Kind::File;
    std::u16string path;           ///< File: the path as displayed
    Guid clsid{};                  ///< Class / New
    std::vector<GuestAddr> parts;  ///< Composite: components, left to right (each referenced)
};

struct Enumerator {
    u32 refs = 1;
    std::vector<GuestAddr> parts;  ///< referenced
    usize position = 0;
};

struct State {
    std::mutex mutex;
    std::unordered_map<GuestAddr, Moniker> monikers;
    std::unordered_map<GuestAddr, Enumerator> enums;
    GuestAddr vtables[2][2] = {};  ///< [moniker, enum][is64]
};

State& state_of(const ComCoreManager& mgr) {
    static std::mutex lock;
    static std::unordered_map<const ComCoreManager*, std::unique_ptr<State>> states;
    std::lock_guard guard(lock);
    auto& slot = states[&mgr];
    if (!slot) slot = std::make_unique<State>();
    return *slot;
}

void unimplemented_once(const std::string& what) {
    static std::mutex lock;
    static std::vector<std::string> seen;
    std::lock_guard guard(lock);
    if (std::find(seen.begin(), seen.end(), what) != seen.end()) return;
    seen.push_back(what);
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED ole32!%s\n", what.c_str());
}

constexpr std::array<std::string_view, 23> kMonikerMethods{{
    "Vitreo_SysMoniker_QueryInterface", "Vitreo_SysMoniker_AddRef", "Vitreo_SysMoniker_Release",
    "Vitreo_SysMoniker_GetClassID", "Vitreo_SysMoniker_IsDirty", "Vitreo_SysMoniker_Load",
    "Vitreo_SysMoniker_Save", "Vitreo_SysMoniker_GetSizeMax", "Vitreo_SysMoniker_BindToObject",
    "Vitreo_SysMoniker_BindToStorage", "Vitreo_SysMoniker_Reduce", "Vitreo_SysMoniker_ComposeWith",
    "Vitreo_SysMoniker_Enum", "Vitreo_SysMoniker_IsEqual", "Vitreo_SysMoniker_Hash",
    "Vitreo_SysMoniker_IsRunning", "Vitreo_SysMoniker_GetTimeOfLastChange", "Vitreo_SysMoniker_Inverse",
    "Vitreo_SysMoniker_CommonPrefixWith", "Vitreo_SysMoniker_RelativePathTo",
    "Vitreo_SysMoniker_GetDisplayName", "Vitreo_SysMoniker_ParseDisplayName",
    "Vitreo_SysMoniker_IsSystemMoniker"}};
// stdcall argument bytes on x86, `this` included (objidl.h IMonikerVtbl).
constexpr std::array<u16, 23> kMonikerArgBytes{{12, 4, 4, 8, 4, 8, 12, 8, 20, 20, 20, 16, 12, 8, 8, 16,
                                                16, 8, 12, 12, 16, 24, 8}};
constexpr std::array<std::string_view, 7> kEnumMethods{{
    "Vitreo_SysMonikerEnum_QueryInterface", "Vitreo_SysMonikerEnum_AddRef", "Vitreo_SysMonikerEnum_Release",
    "Vitreo_SysMonikerEnum_Next", "Vitreo_SysMonikerEnum_Skip", "Vitreo_SysMonikerEnum_Reset",
    "Vitreo_SysMonikerEnum_Clone"}};
constexpr std::array<u16, 7> kEnumArgBytes{{12, 4, 4, 16, 8, 4, 8}};

std::u16string lower(std::u16string_view s) {
    std::u16string out(s);
    for (auto& c : out)
        if (c >= u'A' && c <= u'Z') c = static_cast<char16_t>(c + 32);
    return out;
}

std::u16string to_u16(std::string_view s) { return std::u16string(s.begin(), s.end()); }

std::string to_ascii(std::u16string_view s) {
    std::string out;
    for (const char16_t c : s) out.push_back(c < 0x80 ? static_cast<char>(c) : '?');
    return out;
}

/// "XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX" (no braces, upper case).
std::u16string bare_guid(const Guid& g) {
    const std::string braced = format_guid(g);
    return to_u16(std::string_view(braced).substr(1, braced.size() - 2));
}

/// A GUID at the front of @p text, braced or not; the characters it used.
std::optional<usize> leading_guid(std::u16string_view text, Guid& out) {
    if (!text.empty() && text[0] == u'{') {
        if (text.size() < 38 || text[37] != u'}') return std::nullopt;
        if (!parse_guid_string(to_ascii(text.substr(0, 38)), out)) return std::nullopt;
        return 38;
    }
    if (text.size() < 36) return std::nullopt;
    if (!parse_guid_string("{" + to_ascii(text.substr(0, 36)) + "}", out)) return std::nullopt;
    return 36;
}

u64 fnv(std::u16string_view s) {
    u32 h = 2166136261u;
    for (const char16_t c : lower(s)) {
        h ^= static_cast<u32>(c);
        h *= 16777619u;
    }
    return h;
}

} // namespace

// ---------------------------------------------------------------------------
// Object construction
// ---------------------------------------------------------------------------

namespace {

GuestAddr vtable_for(ComCoreManager& mgr, Marshaler& m, State& st, usize which) {
    const usize b = m.cpu_is_64bit() ? 1 : 0;
    std::lock_guard lock(st.mutex);
    if (st.vtables[which][b] != 0) return st.vtables[which][b];
    std::vector<std::string_view> names;
    if (which == 0) names.assign(kMonikerMethods.begin(), kMonikerMethods.end());
    else names.assign(kEnumMethods.begin(), kEnumMethods.end());
    const GuestAddr holder = mgr.allocate_builtin_object(m, names);
    if (holder == 0) return 0;
    st.vtables[which][b] = static_cast<GuestAddr>(m.read_ptr(holder).value_or(0));
    return st.vtables[which][b];
}

GuestAddr new_object(ComCoreManager& mgr, Marshaler& m, State& st, usize which) {
    const GuestAddr vtable = vtable_for(mgr, m, st, which);
    if (vtable == 0) return 0;
    const GuestAddr object = mgr.co_task_mem_alloc_guest(m.cpu_is_64bit() ? 8 : 4);
    if (object == 0) return 0;
    if (m.write_ptr(object, vtable).is_err()) {
        mgr.co_task_mem_free_guest(object);
        return 0;
    }
    return object;
}

GuestAddr new_moniker(ComCoreManager& mgr, Marshaler& m, Moniker value) {
    State& st = state_of(mgr);
    const GuestAddr object = new_object(mgr, m, st, 0);
    if (object == 0) return 0;
    std::lock_guard lock(st.mutex);
    st.monikers.emplace(object, std::move(value));
    return object;
}

/// A generic composite of @p left then @p right (each AddRef'd); our own
/// composites are flattened into their components.
GuestAddr make_composite(ComCoreManager& mgr, Marshaler& m, GuestAddr left, GuestAddr right) {
    State& st = state_of(mgr);
    std::vector<GuestAddr> parts;
    for (const GuestAddr side : {left, right}) {
        bool flattened = false;
        {
            std::lock_guard lock(st.mutex);
            auto it = st.monikers.find(side);
            if (it != st.monikers.end() && it->second.kind == Kind::Composite) {
                parts.insert(parts.end(), it->second.parts.begin(), it->second.parts.end());
                flattened = true;
            }
        }
        if (!flattened) parts.push_back(side);
    }
    for (const GuestAddr p : parts) (void)mgr.guest_iunknown_addref(m, p);
    Moniker composite;
    composite.kind = Kind::Composite;
    composite.parts = parts;
    const GuestAddr object = new_moniker(mgr, m, std::move(composite));
    if (object == 0)
        for (const GuestAddr p : parts) mgr.guest_iunknown_release(m, p);
    return object;
}

/// IMoniker::GetDisplayName of any moniker, as text (empty on failure).
std::optional<std::u16string> display_name_of(ComCoreManager& mgr, Marshaler& m, GuestAddr moniker, GuestAddr bc) {
    const GuestAddr out = mgr.co_task_mem_alloc_guest(8);
    if (out == 0) return std::nullopt;
    (void)m.write_ptr(out, 0);
    const u64 args[4] = {moniker, bc, 0, out};
    const u32 hr = mgr.call_guest_slot(m, moniker, 20, args, 4);
    const GuestAddr text = static_cast<GuestAddr>(m.read_ptr(out).value_or(0));
    mgr.co_task_mem_free_guest(out);
    if ((hr & 0x80000000u) != 0 || text == 0) return std::nullopt;
    auto value = guest_text::read_u16z(m.memory(), text, 32767, guest_text::OnFault::Fail, guest_text::OnCap::Truncate);
    mgr.co_task_mem_free_guest(text);
    return value;
}

GuestAddr co_task_wide(ComCoreManager& mgr, Marshaler& m, std::u16string_view text) {
    const GuestAddr at = mgr.co_task_mem_alloc_guest((text.size() + 1) * 2);
    if (at == 0) return 0;
    for (usize i = 0; i < text.size(); ++i) (void)m.write_u16(at + static_cast<GuestAddr>(i * 2), text[i]);
    (void)m.write_u16(at + static_cast<GuestAddr>(text.size() * 2), 0);
    return at;
}

/// CoGetClassObject(@p clsid, CLSCTX_ALL, NULL, IID_IParseDisplayName).
u32 class_parser(ComCoreManager& mgr, Marshaler& m, const Guid& clsid, GuestAddr& parser) {
    parser = 0;
    const GuestAddr block = mgr.co_task_mem_alloc_guest(48);
    if (block == 0) return kEOutOfMemory;
    (void)m.write_struct(block, clsid);
    (void)m.write_struct(block + 16, kIidIParseDisplayName);
    (void)m.write_ptr(block + 32, 0);
    bool ok = false;
    const u32 hr = mgr.call_export(m, "ole32.dll", "CoGetClassObject", {block, kClsctxAll, 0, block + 16, block + 32}, ok);
    parser = static_cast<GuestAddr>(m.read_ptr(block + 32).value_or(0));
    mgr.co_task_mem_free_guest(block);
    if (!ok) return kENotImpl;
    if ((hr & 0x80000000u) != 0) parser = 0;
    return hr;
}

/// IParseDisplayName::ParseDisplayName(pbc, @p text) through @p parser.
u32 parse_with(ComCoreManager& mgr, Marshaler& m, GuestAddr parser, GuestAddr bc, std::u16string_view text,
               u32& eaten, GuestAddr& out) {
    eaten = 0;
    out = 0;
    const GuestAddr name = co_task_wide(mgr, m, text);
    const GuestAddr outs = mgr.co_task_mem_alloc_guest(16);
    if (name == 0 || outs == 0) {
        if (name) mgr.co_task_mem_free_guest(name);
        if (outs) mgr.co_task_mem_free_guest(outs);
        return kEOutOfMemory;
    }
    (void)m.write_u32(outs, 0);
    (void)m.write_ptr(outs + 8, 0);
    const u64 args[5] = {parser, bc, name, outs, outs + 8};
    const u32 hr = mgr.call_guest_slot(m, parser, 3, args, 5);
    eaten = m.read_u32(outs).value_or(0);
    out = static_cast<GuestAddr>(m.read_ptr(outs + 8).value_or(0));
    mgr.co_task_mem_free_guest(name);
    mgr.co_task_mem_free_guest(outs);
    return hr;
}

/// HKCR\.ext -> ProgID -> CLSID: the class a file's extension names.
std::optional<Guid> extension_class(ComCoreManager& mgr, std::u16string_view path) {
    capsule::Registry* reg = mgr.registry();
    if (reg == nullptr) return std::nullopt;
    const usize slash = path.find_last_of(u"\\/");
    const usize dot = path.rfind(u'.');
    if (dot == std::u16string_view::npos || (slash != std::u16string_view::npos && dot < slash)) return std::nullopt;
    const std::wstring ext(path.begin() + static_cast<std::ptrdiff_t>(dot), path.end());
    auto key = reg->open_key(capsule::HKEY_CLASSES_ROOT, ext, false);
    if (key.is_err()) return std::nullopt;
    auto value = reg->query_value(key.value(), L"");
    reg->close_key(key.value());
    if (value.is_err() || !std::holds_alternative<std::wstring>(value.value().data)) return std::nullopt;
    const std::wstring& progid = std::get<std::wstring>(value.value().data);
    Guid clsid{};
    if (mgr.clsid_from_progid_text(std::u16string(progid.begin(), progid.end()), clsid) != kSOk) return std::nullopt;
    return clsid;
}

bool is_existing_file(ComCoreManager& mgr, const std::u16string& path) {
    capsule::Vfs* vfs = mgr.vfs();
    if (vfs == nullptr) return false;
    auto st = vfs->stat(std::string(path.begin(), path.end()));
    return st.is_ok() && (st.value().attributes & capsule::FileAttributes::Directory) == capsule::FileAttributes::None;
}

} // namespace

// ---------------------------------------------------------------------------
// MkParseDisplayName
// ---------------------------------------------------------------------------

namespace {

struct ParseResult {
    u32 hr = kMkESyntax;
    u32 eaten = 0;
    GuestAddr moniker = 0;
};

/// Text after a prefix moniker: parsed by the object @p clsid names.
ParseResult parse_rest(ComCoreManager& mgr, Marshaler& m, GuestAddr bc, ParseResult head, const Guid& clsid,
                       std::u16string_view rest) {
    if (rest.empty()) return head;
    GuestAddr parser = 0;
    const u32 hr = class_parser(mgr, m, clsid, parser);
    if ((hr & 0x80000000u) != 0) {
        head.hr = hr;
        return head;
    }
    u32 eaten = 0;
    GuestAddr right = 0;
    const u32 parsed = parse_with(mgr, m, parser, bc, rest, eaten, right);
    mgr.guest_iunknown_release(m, parser);
    if ((parsed & 0x80000000u) != 0 || right == 0) {
        head.hr = (parsed & 0x80000000u) != 0 ? parsed : kMkESyntax;
        return head;
    }
    const GuestAddr composite = make_composite(mgr, m, head.moniker, right);
    mgr.guest_iunknown_release(m, right);
    if (composite == 0) {
        head.hr = kEOutOfMemory;
        return head;
    }
    mgr.guest_iunknown_release(m, head.moniker);
    return ParseResult{kSOk, head.eaten + eaten, composite};
}

ParseResult parse_class(ComCoreManager& mgr, Marshaler& m, GuestAddr bc, std::u16string_view text, usize prefix) {
    Guid clsid{};
    const auto used = leading_guid(text.substr(prefix), clsid);
    if (!used) return {};
    usize end = prefix + *used;
    if (end < text.size() && text[end] == u':') ++end;
    Moniker value;
    value.kind = Kind::Class;
    value.clsid = clsid;
    const GuestAddr object = new_moniker(mgr, m, std::move(value));
    if (object == 0) return {kEOutOfMemory, 0, 0};
    return parse_rest(mgr, m, bc, ParseResult{kSOk, static_cast<u32>(end), object}, clsid, text.substr(end));
}

ParseResult parse_new(ComCoreManager& mgr, Marshaler& m, std::u16string_view text, usize prefix) {
    Guid clsid{};
    const auto used = leading_guid(text.substr(prefix), clsid);
    if (!used) return {kCoEClassString, 0, 0};
    const usize end = prefix + *used;
    if (end != text.size()) {
        unimplemented_once("MkParseDisplayName: text after a \"new:\" moniker");
        return {kMkESyntax, 0, 0};
    }
    Moniker value;
    value.kind = Kind::New;
    value.clsid = clsid;
    const GuestAddr object = new_moniker(mgr, m, std::move(value));
    if (object == 0) return {kEOutOfMemory, 0, 0};
    return {kSOk, static_cast<u32>(end), object};
}

ParseResult parse_path(ComCoreManager& mgr, Marshaler& m, GuestAddr /*bc*/, std::u16string_view text, usize prefix) {
    const std::u16string_view path = text.substr(prefix);
    const bool drive = path.size() >= 2 && ((path[0] | 0x20) >= u'a' && (path[0] | 0x20) <= u'z') && path[1] == u':';
    const bool rooted = !path.empty() && (path[0] == u'\\' || path[0] == u'/');
    // Candidate ends: the whole text, then each '!' from the right.
    std::vector<usize> ends{path.size()};
    for (usize i = path.size(); i-- > 0;)
        if (path[i] == u'!') ends.push_back(i);
    for (const usize end : ends) {
        if (end == 0) continue;
        std::u16string candidate(path.substr(0, end));
        std::replace(candidate.begin(), candidate.end(), u'/', u'\\');
        if (!is_existing_file(mgr, candidate)) continue;
        Moniker value;
        value.kind = Kind::File;
        value.path = candidate;
        const GuestAddr object = new_moniker(mgr, m, std::move(value));
        if (object == 0) return {kEOutOfMemory, 0, 0};
        ParseResult head{kSOk, static_cast<u32>(prefix + end), object};
        const std::u16string_view rest = path.substr(end);
        if (rest.empty()) return head;
        // The rest is parsed by the file's object, which needs its class.
        const auto clsid = extension_class(mgr, candidate);
        if (!clsid) {
            head.hr = kMkEInvalidExtension;
            return head;
        }
        unimplemented_once("MkParseDisplayName: items of a file whose class is registered (binding the file object)");
        head.hr = kENotImpl;
        return head;
    }
    return {drive || rooted ? kMkECantOpenFile : kMkESyntax, 0, 0};
}

ParseResult parse_display_name(ComCoreManager& mgr, Marshaler& m, GuestAddr bc, std::u16string_view text) {
    const auto prefix_is = [&](usize at, std::u16string_view name) {
        return text.size() >= at + name.size() + 1 && lower(text.substr(at, name.size())) == name &&
               text[at + name.size()] == u':';
    };
    const auto device = [&](usize /*prefix*/) -> ParseResult {
        u32 eaten = 0;
        GuestAddr object = 0;
        const u32 hr = devenum_parse_display_name(mgr, m, text, eaten, object);
        return {hr, eaten, object};
    };
    if (text[0] == u'@') {
        if (prefix_is(1, u"clsid")) return parse_class(mgr, m, bc, text, 7);
        const usize colon = text.find(u':');
        const std::u16string progid(text.substr(1, colon == std::u16string_view::npos ? std::u16string_view::npos : colon - 1));
        // ProgID "device" is CLSID_CDeviceMoniker, whose parser is devenum's
        // (measured: "@device" alone and "@device:nonsense" are MK_E_SYNTAX).
        if (lower(progid) == u"device") return device(0);
        Guid clsid{};
        if (mgr.clsid_from_progid_text(progid, clsid) != kSOk) return {kCoEClassString, 0, 0};
        GuestAddr parser = 0;
        const u32 hr = class_parser(mgr, m, clsid, parser);
        if ((hr & 0x80000000u) != 0) return {hr, 0, 0};
        ParseResult r;
        r.hr = parse_with(mgr, m, parser, bc, text, r.eaten, r.moniker);
        mgr.guest_iunknown_release(m, parser);
        return r;
    }
    if (prefix_is(0, u"clsid")) return parse_class(mgr, m, bc, text, 6);
    if (prefix_is(0, u"new")) return parse_new(mgr, m, text, 4);
    if (prefix_is(0, u"device")) return device(7);
    if (prefix_is(0, u"file")) {
        ParseResult r = parse_path(mgr, m, bc, text, 5);
        if (r.hr == kMkECantOpenFile && r.moniker == 0 && text.size() == 5) r.hr = kMkESyntax;
        return r;
    }
    // "ProgID:..." whose class object parses names.
    const usize colon = text.find(u':');
    if (colon != std::u16string_view::npos && colon >= 2) {
        Guid clsid{};
        if (mgr.clsid_from_progid_text(std::u16string(text.substr(0, colon)), clsid) == kSOk) {
            GuestAddr parser = 0;
            if ((class_parser(mgr, m, clsid, parser) & 0x80000000u) == 0 && parser != 0) {
                ParseResult r;
                r.hr = parse_with(mgr, m, parser, bc, text, r.eaten, r.moniker);
                mgr.guest_iunknown_release(m, parser);
                return r;
            }
        }
    }
    return parse_path(mgr, m, bc, text, 0);
}

} // namespace

u32 ComCoreManager::mk_parse_display_name(Marshaler& m) {
    // HRESULT MkParseDisplayName(LPBC pbc, LPCOLESTR szUserName,
    //     ULONG* pchEaten, LPMONIKER* ppmk)
    const GuestAddr bc = m.arg_ptr(0);
    const GuestAddr name = m.arg_ptr(1);
    const GuestAddr eaten_ptr = m.arg_ptr(2);
    const GuestAddr out = m.arg_ptr(3);
    if (bc == 0 || name == 0 || eaten_ptr == 0 || out == 0) return kEInvalidArg;
    auto text = guest_text::read_u16z(m.memory(), name, 32767, guest_text::OnFault::Fail, guest_text::OnCap::Truncate);
    if (!text) return kEPointer;
    if (text->empty()) return kEInvalidArg;
    (void)m.write_u32(eaten_ptr, 0);
    (void)m.write_ptr(out, 0);
    const ParseResult r = parse_display_name(*this, m, bc, *text);
    (void)m.write_u32(eaten_ptr, r.eaten);
    (void)m.write_ptr(out, r.moniker);
    return r.hr;
}

// ---------------------------------------------------------------------------
// IMoniker / IEnumMoniker methods
// ---------------------------------------------------------------------------

namespace {

u32 moniker_method(ComCoreManager& mgr, Marshaler& m, u32 slot) {
    State& st = state_of(mgr);
    const GuestAddr self = m.arg_ptr(0);
    std::unique_lock lock(st.mutex);
    auto it = st.monikers.find(self);
    if (it == st.monikers.end()) return kEInvalidArg;
    Moniker& mk = it->second;
    switch (slot) {
    case 0: {  // QueryInterface(riid, ppv)
        const GuestAddr out = m.arg_ptr(2);
        auto iid = m.read_struct<Guid>(m.arg_ptr(1));
        if (out == 0) return kEPointer;
        if (iid.is_err()) return kEInvalidArg;
        if (guid_equal(iid.value(), IID_IUNKNOWN) || guid_equal(iid.value(), kIID_IPersist) ||
            guid_equal(iid.value(), kIID_IPersistStream) || guid_equal(iid.value(), kIidIMoniker)) {
            ++mk.refs;
            (void)m.write_ptr(out, self);
            return kSOk;
        }
        (void)m.write_ptr(out, 0);
        return kENoInterface;
    }
    case 1: return ++mk.refs;
    case 2: {
        const u32 refs = --mk.refs;
        if (refs == 0) {
            std::vector<GuestAddr> parts = std::move(mk.parts);
            st.monikers.erase(it);
            lock.unlock();
            for (const GuestAddr p : parts) mgr.guest_iunknown_release(m, p);
            mgr.co_task_mem_free_guest(self);
        }
        return refs;
    }
    case 3: {  // GetClassID(pClassID)
        const Guid& id = mk.kind == Kind::File ? kClsidFileMoniker
                         : mk.kind == Kind::Class ? kClsidClassMoniker
                         : mk.kind == Kind::New ? kClsidNewMoniker : kClsidCompositeMoniker;
        return m.write_struct(m.arg_ptr(1), id).is_ok() ? kSOk : kEPointer;
    }
    case 4: return kSFalse;  // IsDirty: never modified after construction
    case 8: {  // BindToObject(pbc, pmkToLeft, riidResult, ppvResult)
        const GuestAddr bc = m.arg_ptr(1);
        const GuestAddr left = m.arg_ptr(2);
        const GuestAddr riid = m.arg_ptr(3);
        const GuestAddr out = m.arg_ptr(4);
        if (out == 0) return kEPointer;
        (void)m.write_ptr(out, 0);
        const Kind kind = mk.kind;
        const Guid clsid = mk.clsid;
        const std::vector<GuestAddr> parts = mk.parts;
        lock.unlock();
        if (kind == Kind::Class || kind == Kind::New) {
            if (left != 0) {
                unimplemented_once("IMoniker::BindToObject: a class or new moniker with a moniker to its left");
                return kENotImpl;
            }
            const GuestAddr block = mgr.co_task_mem_alloc_guest(16);
            if (block == 0) return kEOutOfMemory;
            (void)m.write_struct(block, clsid);
            bool ok = false;
            const u32 hr = kind == Kind::Class
                ? mgr.call_export(m, "ole32.dll", "CoGetClassObject", {block, kClsctxAll, 0, riid, out}, ok)
                : mgr.call_export(m, "ole32.dll", "CoCreateInstance", {block, 0, kClsctxAll, riid, out}, ok);
            mgr.co_task_mem_free_guest(block);
            return ok ? hr : kENotImpl;
        }
        if (kind == Kind::Composite && parts.size() >= 2) {
            // The rightmost component binds with the rest as its left context.
            GuestAddr rest = parts.front();
            (void)mgr.guest_iunknown_addref(m, rest);
            for (usize i = 1; i + 1 < parts.size(); ++i) {
                const GuestAddr next = make_composite(mgr, m, rest, parts[i]);
                mgr.guest_iunknown_release(m, rest);
                rest = next;
                if (rest == 0) return kEOutOfMemory;
            }
            const u64 args[5] = {parts.back(), bc, rest, riid, out};
            const u32 hr = mgr.call_guest_slot(m, parts.back(), 8, args, 5);
            mgr.guest_iunknown_release(m, rest);
            return hr;
        }
        unimplemented_once("IMoniker::BindToObject on a file moniker (GetClassFile + IPersistFile::Load)");
        return kENotImpl;
    }
    case 10: {  // Reduce(pbc, dwReduceHowFar, ppmkToLeft, ppmkReduced)
        const GuestAddr out = m.arg_ptr(4);
        if (out == 0) return kEPointer;
        ++mk.refs;
        (void)m.write_ptr(out, self);
        return kMkSReducedToSelf;
    }
    case 11: {  // ComposeWith(pmkRight, fOnlyIfNotGeneric, ppmkComposite)
        const GuestAddr right = m.arg_ptr(1);
        const bool only_if_not_generic = m.arg32(2) != 0;
        const GuestAddr out = m.arg_ptr(3);
        if (out == 0) return kEPointer;
        (void)m.write_ptr(out, 0);
        if (right == 0) return kEInvalidArg;
        if (only_if_not_generic) return kMkENeedGeneric;
        lock.unlock();
        const GuestAddr composite = make_composite(mgr, m, self, right);
        if (composite == 0) return kEOutOfMemory;
        (void)m.write_ptr(out, composite);
        return kSOk;
    }
    case 12: {  // Enum(fForward, ppenumMoniker)
        const bool forward = m.arg32(1) != 0;
        const GuestAddr out = m.arg_ptr(2);
        if (out == 0) return kEPointer;
        (void)m.write_ptr(out, 0);
        if (mk.kind != Kind::Composite) return kSOk;
        std::vector<GuestAddr> parts = mk.parts;
        if (!forward) std::reverse(parts.begin(), parts.end());
        lock.unlock();
        const GuestAddr object = new_object(mgr, m, st, 1);
        if (object == 0) return kEOutOfMemory;
        for (const GuestAddr p : parts) (void)mgr.guest_iunknown_addref(m, p);
        {
            std::lock_guard guard(st.mutex);
            st.enums.emplace(object, Enumerator{1, std::move(parts), 0});
        }
        (void)m.write_ptr(out, object);
        return kSOk;
    }
    case 13: {  // IsEqual(pmkOtherMoniker)
        const GuestAddr other = m.arg_ptr(1);
        auto o = st.monikers.find(other);
        if (o == st.monikers.end() || o->second.kind != mk.kind) return kSFalse;
        if (mk.kind == Kind::File) return lower(mk.path) == lower(o->second.path) ? kSOk : kSFalse;
        if (mk.kind != Kind::Composite) return guid_equal(mk.clsid, o->second.clsid) ? kSOk : kSFalse;
        if (mk.parts.size() != o->second.parts.size()) return kSFalse;
        const std::vector<GuestAddr> a = mk.parts, b = o->second.parts;
        lock.unlock();
        for (usize i = 0; i < a.size(); ++i) {
            const u64 args[2] = {a[i], b[i]};
            if (mgr.call_guest_slot(m, a[i], 13, args, 2) != kSOk) return kSFalse;
        }
        return kSOk;
    }
    case 14: {  // Hash(pdwHash)
        u64 h = 0;
        if (mk.kind == Kind::File) h = fnv(mk.path);
        else if (mk.kind != Kind::Composite) h = fnv(bare_guid(mk.clsid));
        else for (const GuestAddr p : mk.parts) h = h * 31 + p;
        return m.write_u32(m.arg_ptr(1), static_cast<u32>(h)).is_ok() ? kSOk : kEPointer;
    }
    case 20: {  // GetDisplayName(pbc, pmkToLeft, ppszDisplayName)
        const GuestAddr bc = m.arg_ptr(1);
        const GuestAddr out = m.arg_ptr(3);
        if (out == 0) return kEPointer;
        (void)m.write_ptr(out, 0);
        std::u16string text;
        if (mk.kind == Kind::File) {
            text = mk.path;
        } else if (mk.kind == Kind::Class) {
            text = u"clsid:" + bare_guid(mk.clsid) + u":";
        } else if (mk.kind == Kind::New) {
            text = u"new:" + to_u16(format_guid(mk.clsid));
        } else {
            const std::vector<GuestAddr> parts = mk.parts;
            lock.unlock();
            for (const GuestAddr p : parts) {
                auto part = display_name_of(mgr, m, p, bc);
                if (!part) return kEOutOfMemory;
                text += *part;
            }
        }
        if (lock.owns_lock()) lock.unlock();
        const GuestAddr buffer = co_task_wide(mgr, m, text);
        if (buffer == 0) return kEOutOfMemory;
        (void)m.write_ptr(out, buffer);
        return kSOk;
    }
    case 22: {  // IsSystemMoniker(pdwMksys)
        const u32 kind = mk.kind == Kind::File ? kMksysFileMoniker
                         : mk.kind == Kind::Class ? kMksysClassMoniker
                         : mk.kind == Kind::Composite ? kMksysGenericComposite : kMksysNone;
        if (m.write_u32(m.arg_ptr(1), kind).is_err()) return kEPointer;
        return mk.kind == Kind::New ? kSFalse : kSOk;
    }
    default:
        break;
    }
    static constexpr std::array<const char*, 23> names{{
        "", "", "", "", "", "Load", "Save", "GetSizeMax", "", "BindToStorage", "", "", "", "", "",
        "IsRunning", "GetTimeOfLastChange", "Inverse", "CommonPrefixWith", "RelativePathTo", "",
        "ParseDisplayName", ""}};
    unimplemented_once(std::string("IMoniker::") + names[slot] + " on a file, class, new or composite moniker");
    return kENotImpl;
}

u32 enum_method(ComCoreManager& mgr, Marshaler& m, u32 slot) {
    State& st = state_of(mgr);
    const GuestAddr self = m.arg_ptr(0);
    std::unique_lock lock(st.mutex);
    auto it = st.enums.find(self);
    if (it == st.enums.end()) return kEInvalidArg;
    Enumerator& e = it->second;
    switch (slot) {
    case 0: {
        const GuestAddr out = m.arg_ptr(2);
        auto iid = m.read_struct<Guid>(m.arg_ptr(1));
        if (out == 0) return kEPointer;
        if (iid.is_ok() && (guid_equal(iid.value(), IID_IUNKNOWN) || guid_equal(iid.value(), kIidIEnumMoniker))) {
            ++e.refs;
            (void)m.write_ptr(out, self);
            return kSOk;
        }
        (void)m.write_ptr(out, 0);
        return kENoInterface;
    }
    case 1: return ++e.refs;
    case 2: {
        const u32 refs = --e.refs;
        if (refs == 0) {
            std::vector<GuestAddr> parts = std::move(e.parts);
            st.enums.erase(it);
            lock.unlock();
            for (const GuestAddr p : parts) mgr.guest_iunknown_release(m, p);
            mgr.co_task_mem_free_guest(self);
        }
        return refs;
    }
    case 3: {  // Next(celt, rgelt, pceltFetched)
        const u32 count = m.arg32(1);
        const GuestAddr out = m.arg_ptr(2);
        const GuestAddr fetched_ptr = m.arg_ptr(3);
        if (out == 0 || (count > 1 && fetched_ptr == 0)) return kEInvalidArg;
        const GuestAddr ptr = m.cpu_is_64bit() ? 8u : 4u;
        std::vector<GuestAddr> handed;
        while (handed.size() < count && e.position < e.parts.size()) handed.push_back(e.parts[e.position++]);
        lock.unlock();
        for (usize i = 0; i < handed.size(); ++i) {
            (void)mgr.guest_iunknown_addref(m, handed[i]);
            (void)m.write_ptr(out + static_cast<GuestAddr>(i) * ptr, handed[i]);
        }
        if (fetched_ptr != 0) (void)m.write_u32(fetched_ptr, static_cast<u32>(handed.size()));
        return handed.size() == count ? kSOk : kSFalse;
    }
    case 4: {  // Skip(celt)
        const usize skip = m.arg32(1);
        const usize left = e.parts.size() - e.position;
        e.position += std::min(skip, left);
        return skip <= left ? kSOk : kSFalse;
    }
    case 5: e.position = 0; return kSOk;
    case 6: {  // Clone(ppenum)
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return kEPointer;
        Enumerator copy{1, e.parts, e.position};
        lock.unlock();
        const GuestAddr object = new_object(mgr, m, st, 1);
        if (object == 0) return kEOutOfMemory;
        for (const GuestAddr p : copy.parts) (void)mgr.guest_iunknown_addref(m, p);
        {
            std::lock_guard guard(st.mutex);
            st.enums.emplace(object, std::move(copy));
        }
        (void)m.write_ptr(out, object);
        return kSOk;
    }
    default: return kENotImpl;
    }
}

} // namespace

void append_system_moniker_thunks(DllExports& exports, ComCoreManager& mgr) {
    exports.entries.push_back(ExportEntry{
        "MkParseDisplayName", 0, [&mgr](Marshaler& m) { m.set_return(mgr.mk_parse_display_name(m)); }, 16});
    for (u32 i = 0; i < kMonikerMethods.size(); ++i) {
        exports.entries.push_back(ExportEntry{std::string(kMonikerMethods[i]), 0,
                                              [&mgr, i](Marshaler& m) { m.set_return(moniker_method(mgr, m, i)); },
                                              kMonikerArgBytes[i]});
    }
    for (u32 i = 0; i < kEnumMethods.size(); ++i) {
        exports.entries.push_back(ExportEntry{std::string(kEnumMethods[i]), 0,
                                              [&mgr, i](Marshaler& m) { m.set_return(enum_method(mgr, m, i)); },
                                              kEnumArgBytes[i]});
    }
}

} // namespace vitreo::winapi::ole32
