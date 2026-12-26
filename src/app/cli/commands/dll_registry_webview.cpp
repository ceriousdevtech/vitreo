// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
// DLL registry part: vitreo_webview.dll, the guest's door to the host web
// view (windowing/web_view_host.hpp).
//
// This is not a Windows DLL. It exists for guest-side components Vitreo
// supplies itself (the browser engine it gives Mono's Windows Forms). Like
// vitreo_sysprog.dll it is no file in any directory; LoadLibrary and
// GetProcAddress resolve it by name.
//
// All exports are stdcall on x86. Strings are UTF-16. Handles are HWNDs.
//
//   DWORD VitreoWebViewCreate(HWND host)            0 on failure
//   void  VitreoWebViewDestroy(DWORD id)
//   BOOL  VitreoWebViewNavigate(DWORD id, LPCWSTR url)
//   BOOL  VitreoWebViewLoadHtml(DWORD id, LPCWSTR html, LPCWSTR baseUrl)
//   void  VitreoWebViewGo(DWORD id, DWORD action)    0 back 1 forward 2 reload 3 stop
//   DWORD VitreoWebViewState(DWORD id)               bit0 can-go-back, bit1 can-go-forward, bit2 loading
//   DWORD VitreoWebViewGetText(DWORD id, DWORD what, LPWSTR buffer, DWORD cch)
//         what: 0 URL, 1 title. Returns the length needed without the NUL;
//         writes at most cch-1 characters and a NUL.
//   void  VitreoWebViewEvaluate(DWORD id, LPCWSTR script)
//   DWORD VitreoWebViewEvaluateString(DWORD id, LPCWSTR script, LPWSTR buffer, DWORD cch)
//         Runs the script and waits for its value as a string. Returns the
//         length needed (the text is truncated to cch-1), or 0xFFFFFFFF when
//         the view is unknown or the page did not answer in time.
//   DWORD VitreoWebViewPollEvent(DWORD id, LPWSTR buffer, DWORD cch)
//         0 when nothing is queued, else the event kind (1 load started,
//         2 committed, 3 finished, 4 failed, 5 title changed) with its text
//         in buffer, truncated to cch-1 characters.

#include "dll_registry_internal.hpp"

#include "windowing/web_view_host.hpp"

#include <string>

namespace vitreo::cli {

namespace {

namespace web = windowing::web_view;

std::string wide_arg(winapi::Marshaler& m, usize index) {
    const GuestAddr at = m.arg_ptr(index);
    if (at == 0) return {};
    auto text = m.read_wide_string(at);
    return text.is_ok() ? text.value() : std::string{};
}

/// Writes @p text (UTF-8) as UTF-16 into the guest buffer, truncated to
/// cch-1 units. Returns the full length in UTF-16 units.
u32 write_text(winapi::Marshaler& m, GuestAddr buffer, u32 cch, const std::string& text) {
    std::u16string wide;
    for (usize i = 0; i < text.size();) {
        u32 c = static_cast<u8>(text[i]);
        usize n = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 1;
        if (i + n > text.size()) n = 1;
        if (n == 2) c = ((c & 0x1F) << 6) | (static_cast<u8>(text[i + 1]) & 0x3F);
        else if (n == 3) c = ((c & 0x0F) << 12) | ((static_cast<u8>(text[i + 1]) & 0x3F) << 6) | (static_cast<u8>(text[i + 2]) & 0x3F);
        else if (n == 4) c = ((c & 0x07) << 18) | ((static_cast<u8>(text[i + 1]) & 0x3F) << 12) |
                             ((static_cast<u8>(text[i + 2]) & 0x3F) << 6) | (static_cast<u8>(text[i + 3]) & 0x3F);
        i += n;
        if (c >= 0x10000) {
            c -= 0x10000;
            wide.push_back(static_cast<char16_t>(0xD800 + (c >> 10)));
            wide.push_back(static_cast<char16_t>(0xDC00 + (c & 0x3FF)));
        } else {
            wide.push_back(static_cast<char16_t>(c));
        }
    }
    if (buffer != 0 && cch != 0) {
        const usize n = std::min<usize>(wide.size(), cch - 1);
        for (usize i = 0; i < n; ++i) (void)m.memory().write_u16(buffer + i * 2, static_cast<u16>(wide[i]));
        (void)m.memory().write_u16(buffer + n * 2, 0);
    }
    return static_cast<u32>(wide.size());
}

/// A guest URL as the host web view must load it: a file: URL or a bare
/// Windows path names a file in the capsule, which lives somewhere else on
/// the host. Anything else is passed through.
std::string host_url(RuntimeContext& ctx, const std::string& url) {
    std::string path;
    auto lower_prefix = [&](const char* prefix) {
        const usize n = std::char_traits<char>::length(prefix);
        if (url.size() < n) return false;
        for (usize i = 0; i < n; ++i)
            if (std::tolower(static_cast<unsigned char>(url[i])) != prefix[i]) return false;
        return true;
    };
    if (lower_prefix("file:///")) path = url.substr(8);
    else if (lower_prefix("file://")) path = url.substr(7);
    else if (url.size() > 2 && std::isalpha(static_cast<unsigned char>(url[0])) && url[1] == ':' &&
             (url[2] == '\\' || url[2] == '/')) path = url;
    else return url;

    // Percent-decoding and the fragment/query, which are not part of the path.
    std::string suffix;
    if (const usize cut = path.find_first_of("?#"); cut != std::string::npos) {
        suffix = path.substr(cut);
        path.erase(cut);
    }
    std::string decoded;
    for (usize i = 0; i < path.size(); ++i) {
        if (path[i] == '%' && i + 2 < path.size() && std::isxdigit(static_cast<unsigned char>(path[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(path[i + 2]))) {
            decoded.push_back(static_cast<char>(std::stoi(path.substr(i + 1, 2), nullptr, 16)));
            i += 2;
        } else {
            decoded.push_back(path[i] == '/' ? '\\' : path[i]);
        }
    }
    auto host = ctx.vfs.resolve_host_path(decoded);
    if (host.is_err()) return url;
    std::string out = "file://";
    static const char* kHex = "0123456789ABCDEF";
    for (const unsigned char c : host.value()) {
        if (std::isalnum(c) || c == '/' || c == '-' || c == '_' || c == '.' || c == '~') out.push_back(static_cast<char>(c));
        else { out.push_back('%'); out.push_back(kHex[c >> 4]); out.push_back(kHex[c & 15]); }
    }
    return out + suffix;
}

/// The reverse of host_url for what the web view reports: a file: URL inside
/// one of the capsule's drives becomes the guest's file:///X:/... URL, so no
/// host path reaches the guest. Other URLs pass through; a host file outside
/// every drive is reported as an empty string.
std::string guest_url(RuntimeContext& ctx, const std::string& url) {
    if (url.compare(0, 7, "file://") != 0) return url;
    std::string rest = url.substr(7);
    std::string suffix;
    if (const usize cut = rest.find_first_of("?#"); cut != std::string::npos) {
        suffix = rest.substr(cut);
        rest.erase(cut);
    }
    std::string path;
    for (usize i = 0; i < rest.size(); ++i) {
        if (rest[i] == '%' && i + 2 < rest.size() && std::isxdigit(static_cast<unsigned char>(rest[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(rest[i + 2]))) {
            path.push_back(static_cast<char>(std::stoi(rest.substr(i + 1, 2), nullptr, 16)));
            i += 2;
        } else {
            path.push_back(rest[i]);
        }
    }
    for (char drive = 'A'; drive <= 'Z'; ++drive) {
        auto root = ctx.vfs.resolve_host_path(std::string(1, drive) + ":\\");
        if (root.is_err() || root.value().empty()) continue;
        std::string base = root.value();
        while (base.size() > 1 && base.back() == '/') base.pop_back();
        if (path.size() > base.size() && path.compare(0, base.size(), base) == 0 && path[base.size()] == '/') {
            std::string out = std::string("file:///") + drive + ":";
            static const char* kHex = "0123456789ABCDEF";
            for (usize i = base.size(); i < path.size(); ++i) {
                const unsigned char c = static_cast<unsigned char>(path[i]);
                if (std::isalnum(c) || c == '/' || c == '-' || c == '_' || c == '.' || c == '~') out.push_back(static_cast<char>(c));
                else { out.push_back('%'); out.push_back(kHex[c >> 4]); out.push_back(kHex[c & 15]); }
            }
            return out + suffix;
        }
    }
    return {};
}

}  // namespace

void register_webview_dll(RuntimeContext& ctx) {
    winapi::DllExports exports;
    const auto add = [&](const char* name, u16 args, winapi::ApiHandler handler) {
        exports.entries.push_back(winapi::ExportEntry{name, 0, std::move(handler), static_cast<u16>(args * 4)});
    };
    add("VitreoWebViewCreate", 1, [&ctx](winapi::Marshaler& m) {
        const auto hwnd = static_cast<windowing::HWND>(m.arg(0));
        m.set_return(web::create(ctx.cocoa_bridge.control_native_view(hwnd)));
    });
    add("VitreoWebViewDestroy", 1, [](winapi::Marshaler& m) { web::destroy(m.arg32(0)); });
    add("VitreoWebViewNavigate", 2, [&ctx](winapi::Marshaler& m) {
        const std::string url = wide_arg(m, 1);
        const bool ok = web::navigate(m.arg32(0), host_url(ctx, url));
        VITREO_TRACE("[webview] Navigate id=%u url=\"%s\" -> %d\n", m.arg32(0), url.c_str(), ok ? 1 : 0);
        m.set_return(ok ? 1u : 0u);
    });
    add("VitreoWebViewLoadHtml", 3, [&ctx](winapi::Marshaler& m) {
        m.set_return(web::load_html(m.arg32(0), wide_arg(m, 1), host_url(ctx, wide_arg(m, 2))) ? 1u : 0u);
    });
    add("VitreoWebViewGo", 2, [](winapi::Marshaler& m) {
        const u32 action = m.arg32(1);
        if (action <= 3) web::go(m.arg32(0), static_cast<web::Action>(action));
    });
    add("VitreoWebViewState", 1, [](winapi::Marshaler& m) { m.set_return(web::state(m.arg32(0))); });
    add("VitreoWebViewGetText", 4, [&ctx](winapi::Marshaler& m) {
        const u32 what = m.arg32(1);
        if (what > 1) {
            m.set_return(0u);
            return;
        }
        std::string text = web::text(m.arg32(0), static_cast<web::Text>(what));
        if (what == 0) text = guest_url(ctx, text);
        m.set_return(write_text(m, m.arg_ptr(2), m.arg32(3), text));
    });
    add("VitreoWebViewEvaluate", 2, [](winapi::Marshaler& m) { web::evaluate(m.arg32(0), wide_arg(m, 1)); });
    add("VitreoWebViewEvaluateString", 4, [](winapi::Marshaler& m) {
        std::string value;
        if (!web::evaluate_string(m.arg32(0), wide_arg(m, 1), value)) {
            if (m.arg_ptr(2) != 0 && m.arg32(3) != 0) (void)m.memory().write_u16(m.arg_ptr(2), 0);
            m.set_return(0xFFFFFFFFu);
            return;
        }
        m.set_return(write_text(m, m.arg_ptr(2), m.arg32(3), value));
    });
    add("VitreoWebViewPollEvent", 3, [&ctx](winapi::Marshaler& m) {
        web::Event event;
        if (!web::poll(m.arg32(0), event)) {
            m.set_return(0u);
            return;
        }
        // Every event but the title change carries a URL.
        if (event.kind != web::EventKind::TitleChanged) event.text = guest_url(ctx, event.text);
        (void)write_text(m, m.arg_ptr(1), m.arg32(2), event.text);
        m.set_return(static_cast<u32>(event.kind));
    });
    (void)ctx.thunk_registry.register_dll("vitreo_webview.dll", std::move(exports));
}

}  // namespace vitreo::cli
