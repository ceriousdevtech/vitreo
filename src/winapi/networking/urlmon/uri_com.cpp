/// @file uri_com.cpp
/// @brief CreateUri and the IUri object; CoInternetParseUrl.
///
/// CreateUri / IUri (Learn; tools/oracle_probe/urlmon_download_probe "uri",
/// "uri-*" and "m " lines, x86 = x64):
///   - NULL pwzURI or ppURI: E_INVALIDARG (*ppURI NULL when it can be
///     written); contradictory or undefined flags: E_INVALIDARG (bit 31:
///     E_OUTOFMEMORY); dwReserved is not checked. An unparsable URI:
///     E_INVALIDARG with *ppURI = NULL.
///   - GetPropertyBSTR: NULL out E_POINTER; a DWORD property, an undefined
///     one or non-zero dwFlags E_INVALIDARG with the out untouched; an absent
///     property S_FALSE with an empty BSTR. GetPropertyLength likewise
///     (S_FALSE, 0), NULL out E_INVALIDARG. GetPropertyDWORD: a string
///     property E_INVALIDARG with 0 stored, an absent port S_FALSE 0,
///     Uri_PROPERTY_ZONE E_NOTIMPL with 0xFFFFFFFF. HasProperty of an
///     undefined property S_OK TRUE (ZONE FALSE). GetProperties: the
///     Uri_HAS_* mask. IsEqual: NULL out E_POINTER, NULL other FALSE, equal
///     canonical forms TRUE.
///   - QueryInterface: IUnknown and IUri. Windows' CUri also answers
///     IPersistStream and IMarshal; those are not implemented.
///
/// CoInternetParseUrl (probe "parse" / "parseflags" lines): the actions map
/// onto shlwapi's URL model (PARSE_CANONICALIZE = UrlCanonicalize,
/// PARSE_ESCAPE / PARSE_DECODE_IS_ESCAPE = UrlEscape, PARSE_UNESCAPE /
/// PARSE_ENCODE_IS_UNESCAPE = UrlUnescape, PARSE_PATH_FROM_URL =
/// PathCreateFromUrl, PARSE_URL_FROM_PATH = UrlCreateFromPath), with the
/// protocol handlers' own answers for PARSE_SECURITY_URL, ROOTDOCUMENT,
/// SCHEMA, DOMAIN and LOCATION and E_FAIL for the actions no built-in
/// handler implements. A result that does not fit is E_POINTER with the
/// size needed (terminator included) and nothing written (about: writes an
/// empty string); NULL pszResult or pcchResult, or a zero cchResult, is
/// E_INVALIDARG (cchResult 0 stores 0).

#include "urlmon_internal.hpp"

#include "core/memory/guest_memory.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/heap/heap.hpp"
#include "winapi/system/shlwapi/shlwapi_url_core.hpp"

#include <cstdio>
#include <cstring>
#include <mutex>
#include <vitreo/winapi/hresult.hpp>

namespace vitreo::winapi::inline urlmon {

namespace {

using hresult::E_FAIL;
using hresult::E_INVALIDARG;
using hresult::E_NOINTERFACE;
using hresult::E_NOTIMPL;
using hresult::E_OUTOFMEMORY;
using hresult::E_POINTER;
using hresult::S_FALSE;
using hresult::S_OK;

constexpr vitreo::Guid IID_IUnknown_{0x00000000u, 0x0000u, 0x0000u, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr vitreo::Guid IID_IUri{0xA39EE748u, 0x6A27u, 0x4817u, {0xA6, 0xF2, 0x13, 0x91, 0x4B, 0xEF, 0x58, 0x90}};
constexpr vitreo::Guid IID_IPersistStream{0x00000109u, 0x0000u, 0x0000u, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr vitreo::Guid IID_IMarshal{0x00000003u, 0x0000u, 0x0000u, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};

}  // namespace

UrlmonManager::UriTable& UrlmonManager::uris() {
    if (!m_uris) m_uris = std::make_unique<UriTable>();
    return *m_uris;
}

std::optional<uri::Uri> UrlmonManager::uri_value(GuestAddr object) {
    auto& table = uris();
    std::lock_guard lock(table.mutex);
    const auto it = table.objects.find(object);
    if (it == table.objects.end()) return std::nullopt;
    return it->second.value;
}

GuestAddr UrlmonManager::allocate_bstr(Marshaler& m, const std::u16string& text) {
    // BSTRs belong to oleaut32's allocator: SysAllocStringLen(NULL, n) and
    // the characters copied in.
    if (!m_services.call || !m_services.guest_export) return 0;
    const GuestAddr alloc = m_services.guest_export("oleaut32.dll", "SysAllocStringLen");
    if (alloc == 0) return 0;
    const u64 args[2] = {0, text.size()};
    const GuestAddr bstr = static_cast<GuestAddr>(m_services.call(alloc, args, 2));
    if (bstr == 0) return 0;
    if (!text.empty()) {
        (void)m.memory().write_bytes(bstr, reinterpret_cast<const Byte*>(text.data()), text.size() * 2);
    }
    return bstr;
}

void UrlmonManager::impl_CreateUri(Marshaler& m) {
    // HRESULT CreateUri(LPCWSTR pwzURI, DWORD dwFlags, DWORD_PTR dwReserved, IUri** ppURI)
    const GuestAddr input = m.arg_ptr(0);
    const u32 flags = static_cast<u32>(m.arg(1));
    (void)m.arg(2);   // dwReserved: not checked (probe uri-reserved)
    const GuestAddr out = m.arg_ptr(3);
    if (out == 0) { m.set_return(E_INVALIDARG); return; }
    (void)m.write_ptr(out, 0);
    if (input == 0) { m.set_return(E_INVALIDARG); return; }
    if (const u32 hr = uri::validate_flags(flags); hr != 0) { m.set_return(hr); return; }
    std::u16string text;
    for (u32 i = 0; i < 0x10000; ++i) {
        const auto ch = m.read_u16(input + i * 2);
        if (ch.is_err() || ch.value() == 0) break;
        text.push_back(static_cast<char16_t>(ch.value()));
    }
    auto parsed = uri::parse(text, flags);
    if (!parsed) { m.set_return(E_INVALIDARG); return; }
    if (!ensure_storage()) { m.set_return(E_OUTOFMEMORY); return; }
    auto& table = uris();
    GuestAddr object = 0;
    {
        std::lock_guard lock(table.mutex);
        if (!table.free_slots.empty()) {
            object = table.free_slots.back();
            table.free_slots.pop_back();
        } else if (m_next_object + 0x20 <= m_region_base + STORAGE_SIZE_BYTES) {
            object = m_next_object;
            m_next_object += 0x20;
        }
        if (object != 0) table.objects[object] = UriTable::Entry{1, std::move(*parsed)};
    }
    if (object == 0 || !write_pointer(object, m.cpu_is_64bit() ? m_uri_vtable64 : m_uri_vtable32, m.cpu_is_64bit())) {
        m.set_return(E_OUTOFMEMORY);
        return;
    }
    (void)m.write_ptr(out, object);
    m.set_return(S_OK);
}

void UrlmonManager::impl_Uri_QueryInterface(Marshaler& m) {
    const GuestAddr self = m.arg_ptr(0);
    const GuestAddr iid_ptr = m.arg_ptr(1);
    const GuestAddr out = m.arg_ptr(2);
    if (out == 0) { m.set_return(E_POINTER); return; }
    (void)m.write_ptr(out, 0);
    vitreo::Guid iid{};
    if (iid_ptr == 0 || m.memory().read_bytes(iid_ptr, reinterpret_cast<Byte*>(&iid), sizeof(iid)).is_err()) {
        m.set_return(E_INVALIDARG);
        return;
    }
    if (iid == IID_IPersistStream || iid == IID_IMarshal) {
        static std::once_flag once;
        std::call_once(once, [] {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED urlmon!IUri::QueryInterface: IPersistStream / IMarshal on CUri\n");
        });
    }
    auto& table = uris();
    std::lock_guard lock(table.mutex);
    auto it = table.objects.find(self);
    if (it == table.objects.end() || (iid != IID_IUnknown_ && iid != IID_IUri)) {
        m.set_return(E_NOINTERFACE);
        return;
    }
    ++it->second.refs;
    (void)m.write_ptr(out, self);
    m.set_return(S_OK);
}

void UrlmonManager::impl_Uri_AddRef(Marshaler& m) {
    auto& table = uris();
    std::lock_guard lock(table.mutex);
    auto it = table.objects.find(m.arg_ptr(0));
    m.set_return(it == table.objects.end() ? 0u : ++it->second.refs);
}

void UrlmonManager::impl_Uri_Release(Marshaler& m) {
    const GuestAddr self = m.arg_ptr(0);
    auto& table = uris();
    std::lock_guard lock(table.mutex);
    auto it = table.objects.find(self);
    if (it == table.objects.end()) { m.set_return(0u); return; }
    const u32 refs = --it->second.refs;
    if (refs == 0) {
        table.objects.erase(it);
        table.free_slots.push_back(self);
    }
    m.set_return(refs);
}

void UrlmonManager::uri_property_bstr(Marshaler& m, GuestAddr self, u32 property, GuestAddr out, u32 flags) {
    if (out == 0) { m.set_return(E_POINTER); return; }
    const auto value = uri_value(self);
    if (!value || property > uri::kStringLast) { m.set_return(E_INVALIDARG); return; }
    if (flags != 0) {
        // Uri_PUNYCODE_IDN_HOST / Uri_DISPLAY_IDN_HOST / Uri_DISPLAY_NO_FRAGMENT
        // variants of a property are refused (probe GetPropertyBSTR-flags1).
        m.set_return(E_INVALIDARG);
        return;
    }
    const auto& text = value->strings[property];
    const GuestAddr bstr = allocate_bstr(m, text.value_or(std::u16string{}));
    if (bstr == 0) { m.set_return(E_OUTOFMEMORY); return; }
    (void)m.write_ptr(out, bstr);
    m.set_return(text ? S_OK : S_FALSE);
}

void UrlmonManager::uri_property_dword(Marshaler& m, GuestAddr self, u32 property, GuestAddr out) {
    if (out == 0) { m.set_return(E_INVALIDARG); return; }
    const auto value = uri_value(self);
    if (!value) { m.set_return(E_INVALIDARG); return; }
    if (property < uri::kHostType || property > uri::kDwordLast) {
        (void)m.write_u32(out, 0);
        m.set_return(E_INVALIDARG);
        return;
    }
    switch (property) {
    case uri::kHostType: (void)m.write_u32(out, value->host_type); m.set_return(S_OK); return;
    case uri::kPort: (void)m.write_u32(out, value->port.value_or(0)); m.set_return(value->port ? S_OK : S_FALSE); return;
    case uri::kScheme: (void)m.write_u32(out, value->scheme); m.set_return(S_OK); return;
    default:
        // Uri_PROPERTY_ZONE: E_NOTIMPL with URLZONE_INVALID (probe ZONE lines).
        (void)m.write_u32(out, 0xFFFFFFFFu);
        m.set_return(E_NOTIMPL);
        return;
    }
}

void UrlmonManager::impl_Uri_GetPropertyBSTR(Marshaler& m) {
    uri_property_bstr(m, m.arg_ptr(0), static_cast<u32>(m.arg(1)), m.arg_ptr(2), static_cast<u32>(m.arg(3)));
}

void UrlmonManager::impl_Uri_GetPropertyLength(Marshaler& m) {
    const GuestAddr self = m.arg_ptr(0);
    const u32 property = static_cast<u32>(m.arg(1));
    const GuestAddr out = m.arg_ptr(2);
    const u32 flags = static_cast<u32>(m.arg(3));
    const auto value = uri_value(self);
    if (out == 0 || !value || property > uri::kStringLast || flags != 0) { m.set_return(E_INVALIDARG); return; }
    const auto& text = value->strings[property];
    (void)m.write_u32(out, static_cast<u32>(text ? text->size() : 0));
    m.set_return(text ? S_OK : S_FALSE);
}

void UrlmonManager::impl_Uri_GetPropertyDWORD(Marshaler& m) {
    uri_property_dword(m, m.arg_ptr(0), static_cast<u32>(m.arg(1)), m.arg_ptr(2));
}

void UrlmonManager::impl_Uri_HasProperty(Marshaler& m) {
    const GuestAddr self = m.arg_ptr(0);
    const u32 property = static_cast<u32>(m.arg(1));
    const GuestAddr out = m.arg_ptr(2);
    const auto value = uri_value(self);
    if (out == 0 || !value) { m.set_return(E_INVALIDARG); return; }
    bool has = true;   // an undefined property reads TRUE (probe HasProperty-99)
    if (property <= uri::kStringLast) has = value->strings[property].has_value();
    else if (property == uri::kPort) has = value->port.has_value();
    else if (property == uri::kZone) has = false;
    (void)m.write_u32(out, has ? 1u : 0u);
    m.set_return(S_OK);
}

namespace {
template <u32 Property>
void uri_string_getter(Marshaler& m, UrlmonManager& mgr) {
    mgr.uri_property_bstr(m, m.arg_ptr(0), Property, m.arg_ptr(1), 0);
}
template <u32 Property>
void uri_dword_getter(Marshaler& m, UrlmonManager& mgr) {
    mgr.uri_property_dword(m, m.arg_ptr(0), Property, m.arg_ptr(1));
}
}  // namespace

void UrlmonManager::impl_Uri_GetProperties(Marshaler& m) {
    const auto value = uri_value(m.arg_ptr(0));
    const GuestAddr out = m.arg_ptr(1);
    if (out == 0 || !value) { m.set_return(E_INVALIDARG); return; }
    (void)m.write_u32(out, uri::property_mask(*value));
    m.set_return(S_OK);
}

void UrlmonManager::impl_Uri_IsEqual(Marshaler& m) {
    const GuestAddr self = m.arg_ptr(0);
    const GuestAddr other = m.arg_ptr(1);
    const GuestAddr out = m.arg_ptr(2);
    if (out == 0) { m.set_return(E_POINTER); return; }
    const auto mine = uri_value(self);
    if (!mine) { m.set_return(E_INVALIDARG); return; }
    if (other == 0) { (void)m.write_u32(out, 0); m.set_return(S_OK); return; }
    if (const auto theirs = uri_value(other)) {
        (void)m.write_u32(out, uri::equal(*mine, *theirs) ? 1u : 0u);
        m.set_return(S_OK);
        return;
    }
    // Another implementation's IUri: compare its IUri::GetAbsoluteUri.
    if (!m_services.call || !m_services.heap) { m.set_return(E_FAIL); return; }
    const bool is64 = m.cpu_is_64bit();
    auto& memory = m.memory();
    const GuestAddr vtable = is64 ? memory.read_u64(other).value_or(0) : memory.read_u32(other).value_or(0);
    const GuestAddr fn = vtable ? (is64 ? memory.read_u64(vtable + 7 * 8).value_or(0) : memory.read_u32(vtable + 7 * 4).value_or(0)) : 0;
    const u64 slot = m_services.heap->heap_alloc(m_services.heap->get_process_heap(), 0x8, 8);
    if (fn == 0 || slot == 0) { m.set_return(E_FAIL); return; }
    const u64 args[2] = {other, slot};
    const u32 hr = static_cast<u32>(m_services.call(fn, args, 2));
    const GuestAddr bstr = is64 ? memory.read_u64(slot).value_or(0) : memory.read_u32(slot).value_or(0);
    (void)m_services.heap->heap_free(m_services.heap->get_process_heap(), 0, slot);
    std::u16string text;
    if (bstr != 0) {
        const u32 bytes = memory.read_u32(bstr - 4).value_or(0);
        for (u32 i = 0; i < bytes / 2; ++i) text.push_back(static_cast<char16_t>(memory.read_u16(bstr + i * 2).value_or(0)));
        if (m_services.guest_export) {
            if (const GuestAddr free_fn = m_services.guest_export("oleaut32.dll", "SysFreeString")) {
                const u64 fargs[1] = {bstr};
                (void)m_services.call(free_fn, fargs, 1);
            }
        }
    }
    (void)m.write_u32(out, hr == S_OK && mine->strings[uri::kAbsoluteUri] == text ? 1u : 0u);
    m.set_return(S_OK);
}

// -----------------------------------------------------------------------------
// CoInternetParseUrl
// -----------------------------------------------------------------------------

namespace {

// PARSEACTION (urlmon.h).
enum : u32 {
    PARSE_CANONICALIZE = 1, PARSE_FRIENDLY, PARSE_SECURITY_URL, PARSE_ROOTDOCUMENT, PARSE_DOCUMENT,
    PARSE_ANCHOR, PARSE_ENCODE_IS_UNESCAPE, PARSE_DECODE_IS_ESCAPE, PARSE_PATH_FROM_URL,
    PARSE_URL_FROM_PATH, PARSE_MIME, PARSE_SERVER, PARSE_SCHEMA, PARSE_SITE, PARSE_DOMAIN,
    PARSE_LOCATION, PARSE_SECURITY_DOMAIN, PARSE_ESCAPE, PARSE_UNESCAPE,
};

bool scheme_is(const std::u16string& url, std::u16string_view scheme) {
    if (url.size() <= scheme.size() || url[scheme.size()] != u':') return false;
    for (usize i = 0; i < scheme.size(); ++i) {
        const char16_t c = url[i] >= u'A' && url[i] <= u'Z' ? static_cast<char16_t>(url[i] + 32) : url[i];
        if (c != scheme[i]) return false;
    }
    return true;
}

}  // namespace

UrlmonManager::ParseOutcome UrlmonManager::parse_url(const std::u16string& url, u32 action, u32 flags) {
    using namespace shlwapi_url;
    ParseOutcome out;
    const bool about = scheme_is(url, u"about");
    out.about = about;
    const auto ok = [&](const Result& r) {
        out.hr = r.hr;
        out.text = r.text;
        out.ok = r.hr == S_OK || r.hr == S_FALSE;
        return out;
    };
    const auto fail = [&](u32 hr, CchRule rule) {
        out.hr = hr;
        out.ok = false;
        out.failure = rule;
        return out;
    };
    // The about: protocol handler answers every action it does not
    // implement with E_FAIL and *pcchResult = 0.
    const CchRule unhandled = about ? CchRule::Zero : CchRule::Untouched;
    switch (action) {
    case PARSE_CANONICALIZE: return ok(canonicalize(url, flags));
    case PARSE_ENCODE_IS_UNESCAPE:
    case PARSE_UNESCAPE: {
        const auto r = unescape(url, flags);
        if (!r) return fail(E_INVALIDARG, CchRule::Untouched);
        return ok(Result{S_OK, *r});
    }
    case PARSE_DECODE_IS_ESCAPE:
    case PARSE_ESCAPE: return ok(escape(url, flags));
    case PARSE_PATH_FROM_URL: {
        auto r = path_from_url(url, flags);
        if (r.hr != S_OK && r.hr != S_FALSE) return fail(E_INVALIDARG, CchRule::Capacity);
        // The file protocol handler under URL_FILE_USE_PATHURL keeps the
        // URL's '/' after the drive (probe parseflags a=9 0x10000:
        // "C:/a b\c.txt").
        if ((flags & URL_FILE_USE_PATHURL) && r.text.size() >= 3 && r.text[1] == u':' && r.text[2] == u'\\') {
            r.text[2] = u'/';
        }
        return ok(r);
    }
    case PARSE_URL_FROM_PATH: return ok(create_from_path(url, flags));
    case PARSE_SCHEMA: {
        const auto parsed = shlwapi_url::parse_url(url);
        Result r;
        if (parsed && parsed->protocol_len > 1) r.text = url.substr(0, parsed->protocol_len);
        return ok(r);
    }
    case PARSE_SECURITY_URL:
        // about: and javascript: are their own security URL, reported with
        // the terminator counted; res: refuses with 7 (probe a=3).
        if (about || scheme_is(url, u"javascript")) {
            out.counts_terminator = true;
            return ok(Result{S_OK, url});
        }
        if (scheme_is(url, u"res")) {
            out.failure_value = 7;
            return fail(E_FAIL, CchRule::Value);
        }
        return fail(E_FAIL, unhandled);
    case PARSE_ROOTDOCUMENT: {
        // scheme://host of a hierarchical URL; *pcchResult reports the
        // scheme's length plus two (probe a=4).
        const auto parsed = uri::parse(url, 0);
        if (!parsed || !parsed->strings[uri::kHost] || parsed->strings[uri::kHost]->empty() ||
            scheme_is(url, u"file") || scheme_is(url, u"res")) {
            return fail(E_FAIL, unhandled);
        }
        const auto p = shlwapi_url::parse_url(url);
        const std::u16string scheme = url.substr(0, p ? p->protocol_len : 0);
        // The host as written (case kept): between "//" (after user info) and
        // the port / path.
        const usize start = url.find(u"//") + 2;
        usize end = url.find_first_of(u"/\\?#", start);
        std::u16string authority = url.substr(start, end == std::u16string::npos ? std::u16string::npos : end - start);
        if (const usize at = authority.rfind(u'@'); at != std::u16string::npos) authority = authority.substr(at + 1);
        if (!authority.empty() && authority[0] == u'[') authority = authority.substr(0, authority.find(u']') + 1);
        else if (const usize colon = authority.rfind(u':'); colon != std::u16string::npos) authority.resize(colon);
        out.reported_length = static_cast<u32>(scheme.size() + 2);
        out.small_hr = E_OUTOFMEMORY;
        return ok(Result{S_OK, scheme + u"://" + authority});
    }
    case PARSE_DOMAIN: {
        if (scheme_is(url, u"http") || scheme_is(url, u"https") || scheme_is(url, u"ftp") ||
            scheme_is(url, u"file") || scheme_is(url, u"gopher")) {
            return ok(get_part(url, 2 /*URL_PART_HOSTNAME*/, 0));
        }
        return fail(E_FAIL, CchRule::Capacity);
    }
    case PARSE_LOCATION: {
        const auto at = get_location(url);
        const usize hash = url.find(u'#');
        if (!at || hash == std::u16string::npos) return fail(E_FAIL, CchRule::Zero);
        out.small_hr = E_FAIL;
        return ok(Result{S_OK, url.substr(hash)});
    }
    default:
        return fail(E_FAIL, action >= PARSE_FRIENDLY && action <= 21 ? unhandled : CchRule::Untouched);
    }
}

void UrlmonManager::impl_CoInternetParseUrl(Marshaler& m) {
    // HRESULT CoInternetParseUrl(LPCWSTR pwzUrl, PARSEACTION ParseAction,
    //     DWORD dwFlags, LPWSTR pszResult, DWORD cchResult,
    //     DWORD* pcchResult, DWORD dwReserved)
    const GuestAddr url_ptr = m.arg_ptr(0);
    const u32 action = static_cast<u32>(m.arg(1));
    const u32 flags = static_cast<u32>(m.arg(2));
    const GuestAddr result = m.arg_ptr(3);
    const u32 capacity = static_cast<u32>(m.arg(4));
    const GuestAddr pcch = m.arg_ptr(5);
    (void)m.arg(6);   // dwReserved: not checked (probe parse reserved)
    if (result == 0 || pcch == 0) { m.set_return(E_INVALIDARG); return; }
    if (capacity == 0) { (void)m.write_u32(pcch, 0); m.set_return(E_INVALIDARG); return; }
    if (url_ptr == 0) { m.set_return(E_INVALIDARG); return; }   // Windows faults here
    std::u16string url;
    for (u32 i = 0; i < 0x10000; ++i) {
        const auto ch = m.read_u16(url_ptr + i * 2);
        if (ch.is_err() || ch.value() == 0) break;
        url.push_back(static_cast<char16_t>(ch.value()));
    }
    const ParseOutcome r = parse_url(url, action, flags);
    if (!r.ok) {
        switch (r.failure) {
        case CchRule::Untouched: break;
        case CchRule::Zero: (void)m.write_u32(pcch, 0); break;
        case CchRule::Capacity: (void)m.write_u32(pcch, capacity); break;
        case CchRule::Value: (void)m.write_u32(pcch, r.failure_value); break;
        }
        m.set_return(r.hr);
        return;
    }
    const u32 length = static_cast<u32>(r.text.size());
    const u32 reported = r.reported_length ? r.reported_length : (r.counts_terminator ? length + 1 : length);
    const u32 needed = r.reported_length ? r.reported_length + 1 : length + 1;
    if (capacity < needed || (r.reported_length && capacity <= r.reported_length)) {
        if (r.small_hr == E_FAIL) {
            (void)m.write_u32(pcch, 0);
            m.set_return(E_FAIL);
            return;
        }
        if (r.about) (void)m.write_u16(result, 0);
        (void)m.write_u32(pcch, needed);
        m.set_return(r.small_hr ? r.small_hr : E_POINTER);
        return;
    }
    for (u32 i = 0; i < length; ++i) (void)m.write_u16(result + i * 2, r.text[i]);
    (void)m.write_u16(result + length * 2, 0);
    (void)m.write_u32(pcch, reported);
    m.set_return(r.hr);
}

namespace {
constexpr ExportRow<UrlmonManager> kUriRows[] = {
    row<UrlmonManager, &UrlmonManager::impl_CreateUri>("CreateUri", 0, 16),
    row<UrlmonManager, &UrlmonManager::impl_CoInternetParseUrl>("CoInternetParseUrl", 0, 28),
    row<UrlmonManager, &UrlmonManager::impl_Uri_QueryInterface>("_UrlmonUri_QueryInterface", 0, 12),
    row<UrlmonManager, &UrlmonManager::impl_Uri_AddRef>("_UrlmonUri_AddRef", 0, 4),
    row<UrlmonManager, &UrlmonManager::impl_Uri_Release>("_UrlmonUri_Release", 0, 4),
    row<UrlmonManager, &UrlmonManager::impl_Uri_GetPropertyBSTR>("_UrlmonUri_GetPropertyBSTR", 0, 16),
    row<UrlmonManager, &UrlmonManager::impl_Uri_GetPropertyLength>("_UrlmonUri_GetPropertyLength", 0, 16),
    row<UrlmonManager, &UrlmonManager::impl_Uri_GetPropertyDWORD>("_UrlmonUri_GetPropertyDWORD", 0, 16),
    row<UrlmonManager, &UrlmonManager::impl_Uri_HasProperty>("_UrlmonUri_HasProperty", 0, 12),
    row<UrlmonManager, uri_string_getter<uri::kAbsoluteUri>>("_UrlmonUri_GetAbsoluteUri", 0, 8),
    row<UrlmonManager, uri_string_getter<uri::kAuthority>>("_UrlmonUri_GetAuthority", 0, 8),
    row<UrlmonManager, uri_string_getter<uri::kDisplayUri>>("_UrlmonUri_GetDisplayUri", 0, 8),
    row<UrlmonManager, uri_string_getter<uri::kDomain>>("_UrlmonUri_GetDomain", 0, 8),
    row<UrlmonManager, uri_string_getter<uri::kExtension>>("_UrlmonUri_GetExtension", 0, 8),
    row<UrlmonManager, uri_string_getter<uri::kFragment>>("_UrlmonUri_GetFragment", 0, 8),
    row<UrlmonManager, uri_string_getter<uri::kHost>>("_UrlmonUri_GetHost", 0, 8),
    row<UrlmonManager, uri_string_getter<uri::kPassword>>("_UrlmonUri_GetPassword", 0, 8),
    row<UrlmonManager, uri_string_getter<uri::kPath>>("_UrlmonUri_GetPath", 0, 8),
    row<UrlmonManager, uri_string_getter<uri::kPathAndQuery>>("_UrlmonUri_GetPathAndQuery", 0, 8),
    row<UrlmonManager, uri_string_getter<uri::kQuery>>("_UrlmonUri_GetQuery", 0, 8),
    row<UrlmonManager, uri_string_getter<uri::kRawUri>>("_UrlmonUri_GetRawUri", 0, 8),
    row<UrlmonManager, uri_string_getter<uri::kSchemeName>>("_UrlmonUri_GetSchemeName", 0, 8),
    row<UrlmonManager, uri_string_getter<uri::kUserInfo>>("_UrlmonUri_GetUserInfo", 0, 8),
    row<UrlmonManager, uri_string_getter<uri::kUserName>>("_UrlmonUri_GetUserName", 0, 8),
    row<UrlmonManager, uri_dword_getter<uri::kHostType>>("_UrlmonUri_GetHostType", 0, 8),
    row<UrlmonManager, uri_dword_getter<uri::kPort>>("_UrlmonUri_GetPort", 0, 8),
    row<UrlmonManager, uri_dword_getter<uri::kScheme>>("_UrlmonUri_GetScheme", 0, 8),
    row<UrlmonManager, uri_dword_getter<uri::kZone>>("_UrlmonUri_GetZone", 0, 8),
    row<UrlmonManager, &UrlmonManager::impl_Uri_GetProperties>("_UrlmonUri_GetProperties", 0, 8),
    row<UrlmonManager, &UrlmonManager::impl_Uri_IsEqual>("_UrlmonUri_IsEqual", 0, 12),
};
}  // namespace

void register_uri_rows(DllExports& exports, UrlmonManager& manager) {
    append_rows(exports, kUriRows, manager);
}

/// The IUri vtable order (urlmon.idl): the thunk names above, slot by slot.
const char* const kUriMethodNames[28] = {
    "_UrlmonUri_QueryInterface", "_UrlmonUri_AddRef", "_UrlmonUri_Release",
    "_UrlmonUri_GetPropertyBSTR", "_UrlmonUri_GetPropertyLength", "_UrlmonUri_GetPropertyDWORD",
    "_UrlmonUri_HasProperty", "_UrlmonUri_GetAbsoluteUri", "_UrlmonUri_GetAuthority",
    "_UrlmonUri_GetDisplayUri", "_UrlmonUri_GetDomain", "_UrlmonUri_GetExtension",
    "_UrlmonUri_GetFragment", "_UrlmonUri_GetHost", "_UrlmonUri_GetPassword", "_UrlmonUri_GetPath",
    "_UrlmonUri_GetPathAndQuery", "_UrlmonUri_GetQuery", "_UrlmonUri_GetRawUri",
    "_UrlmonUri_GetSchemeName", "_UrlmonUri_GetUserInfo", "_UrlmonUri_GetUserName",
    "_UrlmonUri_GetHostType", "_UrlmonUri_GetPort", "_UrlmonUri_GetScheme", "_UrlmonUri_GetZone",
    "_UrlmonUri_GetProperties", "_UrlmonUri_IsEqual",
};

}  // namespace vitreo::winapi::urlmon
