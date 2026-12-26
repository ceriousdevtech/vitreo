// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mfplat/mf_handler_registry.hpp"
#include "winapi/core/guest_text.hpp"

#include "winapi/media/mfplat/mf_registry_access.hpp"
#include "winapi/media/mfplat/mf_transform_types.hpp"

namespace vitreo::winapi::inline mfplat {

namespace {

constexpr u32 S_OK_ = 0;
constexpr u32 E_INVALIDARG_ = 0x80070057u;
/// IMFActivate::ShutdownObject (mfobjects.h: IMFAttributes 0..32, ActivateObject 33).
constexpr u32 kActivateShutdownObject = 34;

constexpr guest_text::U16zLimits kHandlerKeyText{4096, guest_text::OnFault::Truncate, guest_text::OnCap::Truncate};

std::wstring to_w(std::u16string_view s) { return std::wstring(s.begin(), s.end()); }

}  // namespace

std::u16string MfHandlerRegistry::lower(std::u16string_view s) {
    std::u16string out(s);
    for (auto& c : out)
        if (c >= u'A' && c <= u'Z') c = static_cast<char16_t>(c - u'A' + u'a');
    return out;
}

u32 MfHandlerRegistry::register_local_scheme(Marshaler& m, GuestAddr scheme, GuestAddr activate) {
    // Recorded "MFRegisterLocalSchemeHandler(NULL, act) -> 80070057" and
    // "(vitreoprobe:, NULL) -> 80070057".
    if (scheme == 0 || activate == 0) return E_INVALIDARG_;
    Local e;
    e.scheme = lower(guest_text::read_u16z(m.memory(), scheme, kHandlerKeyText).value_or(u""));
    e.activate = activate;
    m_rt.add_ref(m, activate);
    GuestAddr replaced = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto& l : m_schemes)
            if (l.scheme == e.scheme) {
                replaced = l.activate;
                l.activate = activate;
                activate = 0;
                break;
            }
        if (activate) m_schemes.push_back(std::move(e));
    }
    if (replaced) {
        const u64 a[1] = {replaced};
        (void)m_rt.call(m, replaced, kActivateShutdownObject, a, 1);
        (void)m_rt.release(m, replaced);
    }
    return S_OK_;
}

u32 MfHandlerRegistry::register_local_byte_stream(Marshaler& m, GuestAddr ext, GuestAddr mime, GuestAddr activate) {
    // Recorded "(NULL, NULL, act) -> 80070057", "(.vprb, NULL, NULL) -> 80070057".
    if (activate == 0 || (ext == 0 && mime == 0)) return E_INVALIDARG_;
    Local e;
    e.ext = lower(guest_text::read_u16z(m.memory(), ext, kHandlerKeyText).value_or(u""));
    e.mime = lower(guest_text::read_u16z(m.memory(), mime, kHandlerKeyText).value_or(u""));
    e.activate = activate;
    m_rt.add_ref(m, activate);
    GuestAddr replaced = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto& l : m_byte_streams)
            if (l.ext == e.ext && l.mime == e.mime) {
                replaced = l.activate;
                l.activate = activate;
                activate = 0;
                break;
            }
        if (activate) m_byte_streams.push_back(std::move(e));
    }
    if (replaced) {
        // Recorded: registering ".vprb" twice calls ShutdownObject once.
        const u64 a[1] = {replaced};
        (void)m_rt.call(m, replaced, kActivateShutdownObject, a, 1);
        (void)m_rt.release(m, replaced);
    }
    return S_OK_;
}

void MfHandlerRegistry::drop_locals(Marshaler& m) {
    std::vector<Local> all;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        all = std::move(m_schemes);
        for (auto& l : m_byte_streams) all.push_back(std::move(l));
        m_schemes.clear();
        m_byte_streams.clear();
    }
    for (const auto& l : all) (void)m_rt.release(m, l.activate);
}

void MfHandlerRegistry::registry_values(Marshaler& m, std::u16string_view sub, std::vector<Candidate>& out) {
    auto reg = m_rt.services.registry;
    if (!reg) return;
    const bool wow32 = !m.cpu_is_64bit();
    const std::wstring path = L"SOFTWARE\\Microsoft\\Windows Media Foundation\\" + to_w(sub);
    for (MfHive hive : {MfHive::CurrentUser, MfHive::LocalMachine}) {
        for (const auto& name : reg->hive_value_names(hive, path, wow32)) {
            if (auto g = mft_parse_guid_text(std::wstring_view(name))) {
                Candidate c;
                c.kind = Candidate::Kind::Registry;
                c.clsid = *g;
                out.push_back(c);
            }
        }
    }
}

std::vector<MfHandlerRegistry::Candidate> MfHandlerRegistry::scheme_candidates(Marshaler& m, std::u16string_view scheme,
                                                                              bool skip_locals) {
    std::vector<Candidate> out;
    const std::u16string key = lower(scheme);
    if (!skip_locals) {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto& l : m_schemes)
            if (l.scheme == key) out.push_back({Candidate::Kind::Local, l.activate, {}});
    }
    for (const auto& c : out) m_rt.add_ref(m, c.activate);
    registry_values(m, u"SchemeHandlers\\" + std::u16string(scheme), out);
    return out;
}

std::vector<MfHandlerRegistry::Candidate> MfHandlerRegistry::byte_stream_candidates(Marshaler& m, std::u16string_view ext,
                                                                                   std::u16string_view mime,
                                                                                   bool skip_locals) {
    std::vector<Candidate> out;
    const std::u16string e = lower(ext), t = lower(mime);
    if (!skip_locals) {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto& l : m_byte_streams)
            if ((!e.empty() && l.ext == e) || (!t.empty() && l.mime == t)) out.push_back({Candidate::Kind::Local, l.activate, {}});
    }
    for (const auto& c : out) m_rt.add_ref(m, c.activate);
    if (!e.empty()) registry_values(m, u"ByteStreamHandlers\\" + std::u16string(ext), out);
    if (!t.empty()) registry_values(m, u"ByteStreamHandlers\\" + std::u16string(mime), out);
    return out;
}

std::vector<std::u16string> MfHandlerRegistry::local_schemes() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<std::u16string> out;
    for (const auto& l : m_schemes) out.push_back(l.scheme);
    return out;
}

std::vector<std::u16string> MfHandlerRegistry::local_mime_types() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<std::u16string> out;
    for (const auto& l : m_byte_streams)
        if (!l.mime.empty()) out.push_back(l.mime);
    return out;
}

usize MfHandlerRegistry::local_count() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_schemes.size() + m_byte_streams.size();
}

}  // namespace vitreo::winapi::mfplat
