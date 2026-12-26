/// @file url_download.cpp
/// @brief URLDownloadToFile{A,W}, URLDownloadToCacheFile{A,W} and the
///        IBinding object they hand the caller's IBindStatusCallback.
///
/// Contract: Learn (URLDownloadToFile, URLDownloadToCacheFile,
/// IBindStatusCallback, IBinding, BINDSTATUS) plus
/// tools/oracle_probe/urlmon_download_probe (tests/oracle_data/
/// urlmon_download_probe{32,64}.expected, "URLDownloadTo*" sections), which
/// runs every case against a local HTTP server:
///
///   - szURL NULL: E_INVALIDARG (W; the A form faults on Windows and is
///     E_INVALIDARG here). An empty URL, one without a scheme and an unknown
///     scheme: INET_E_UNKNOWN_PROTOCOL with ERROR_FILE_NOT_FOUND as the last
///     error, nothing called back. dwReserved is not checked.
///   - With lpfnCB, all on the calling thread: GetBindInfo(grfBINDF = 0,
///     BINDINFO zeroed with cbSize 84 / 128) -- a failure is returned as is;
///     the callback is asked for IInternetProtocol and IServiceProvider;
///     OnStartBinding(0xFF, IBinding) -- E_ABORT ends the binding with
///     OnStopBinding(E_ABORT), any other failure with
///     OnStopBinding(INET_E_DOWNLOAD_FAILURE), and the call returns the
///     callback's HRESULT; then for http(s) the callback is asked for
///     IInternetProtocol, af0ff408-..., IHttpNegotiate, IHttpNegotiate2 and
///     IWindowForBindingUI (IHttpNegotiate is asked again before the
///     response), and OnProgress reports PROXYDETECTING, FINDINGRESOURCE
///     (host names), CONNECTING (address), SENDINGREQUEST, per redirect
///     64 ("<status>") and REDIRECTING (new URL) before starting over,
///     CONTENTDISPOSITIONATTACH (cache path) for an attachment,
///     MIMETYPEAVAILABLE, BEGINDOWNLOADDATA, CACHEFILENAMEAVAILABLE,
///     DOWNLOADINGDATA per later chunk, ENDDOWNLOADDATA. OnDataAvailable is
///     never called. OnStopBinding gets S_FALSE when data was written, S_OK
///     for an empty body (no file is created) and for URLDownloadToCacheFile.
///   - Returning E_ABORT from OnProgress, or IBinding::Abort, before
///     BEGINDOWNLOADDATA returns E_ABORT; from then on the call returns S_OK
///     and no file is written. OnStopBinding(E_ABORT) either way.
///   - HTTP 404: INET_E_OBJECT_NOT_FOUND; any other error status:
///     INET_E_DOWNLOAD_FAILURE; an unreachable or unknown host:
///     INET_E_RESOURCE_NOT_FOUND (GetBindResult's dwResult the WinINet error).
///   - The destination is written only after the download completes,
///     replacing an existing file. A destination that cannot be written
///     (missing directory, a directory, a locked file, NULL or empty name)
///     still returns S_OK, with OnStopBinding(E_ABORT) when there is a
///     callback (Learn: "returns S_OK even if the file cannot be created").
///   - file: URLs and DOS paths are copied; a missing source is
///     INET_E_RESOURCE_NOT_FOUND with the file error as the last error.
///   - Request: GET, "Accept: */*", "UA-CPU: AMD64" (64-bit processes),
///     "Accept-Encoding: gzip, deflate", the urlmon User-Agent, Host,
///     "Connection: Keep-Alive". Encoded bodies are decoded.
///   - URLDownloadToCacheFile: cchFileName 0 is E_OUTOFMEMORY before
///     anything else; otherwise szFileName[0] is cleared first, and a path
///     that does not fit is E_OUTOFMEMORY after the download. The cache file
///     lives in %LOCALAPPDATA%\Microsoft\Windows\INetCache\IE as
///     "<name>[N]<.ext>" (name from Content-Disposition or the URL path, the
///     extension from Content-Type); a file: URL names the file itself.

#include "urlmon_internal.hpp"

#include "capsule/vfs/vfs.hpp"
#include "capsule/vfs/win32_full_path.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/core/guest_com.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/networking/winhttp/http_bridge.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/heap/heap.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/system/shlwapi/shlwapi_url_core.hpp"

#include <arpa/inet.h>
#include <netdb.h>
#include <zlib.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <vitreo/winapi/hresult.hpp>

namespace vitreo::winapi::inline urlmon {

namespace {

using hresult::E_ABORT;
using hresult::E_FAIL;
using hresult::E_INVALIDARG;
using hresult::E_NOINTERFACE;
using hresult::E_NOTIMPL;
using hresult::E_OUTOFMEMORY;
using hresult::E_POINTER;
using hresult::S_FALSE;
using hresult::S_OK;

constexpr u32 INET_E_RESOURCE_NOT_FOUND = 0x800C0005u;
constexpr u32 INET_E_OBJECT_NOT_FOUND = 0x800C0006u;
constexpr u32 INET_E_DOWNLOAD_FAILURE = 0x800C0008u;
constexpr u32 INET_E_CONNECTION_TIMEOUT = 0x800C000Bu;
constexpr u32 INET_E_UNKNOWN_PROTOCOL = 0x800C000Du;
constexpr u32 INET_E_SECURITY_PROBLEM = 0x800C000Eu;

// BINDSTATUS (urlmon.h).
constexpr u32 BINDSTATUS_FINDINGRESOURCE = 1;
constexpr u32 BINDSTATUS_CONNECTING = 2;
constexpr u32 BINDSTATUS_REDIRECTING = 3;
constexpr u32 BINDSTATUS_BEGINDOWNLOADDATA = 4;
constexpr u32 BINDSTATUS_DOWNLOADINGDATA = 5;
constexpr u32 BINDSTATUS_ENDDOWNLOADDATA = 6;
constexpr u32 BINDSTATUS_SENDINGREQUEST = 11;
constexpr u32 BINDSTATUS_MIMETYPEAVAILABLE = 13;
constexpr u32 BINDSTATUS_CACHEFILENAMEAVAILABLE = 14;
constexpr u32 BINDSTATUS_CONTENTDISPOSITIONATTACH = 26;
constexpr u32 BINDSTATUS_PROXYDETECTING = 32;
constexpr u32 BINDSTATUS_RESPONSE_STATUS = 64;   // probe: "302" before REDIRECTING

// WinINet errors GetBindResult reports (wininet.h).
constexpr u32 ERROR_INTERNET_TIMEOUT = 12002;
constexpr u32 ERROR_INTERNET_NAME_NOT_RESOLVED = 12007;
constexpr u32 ERROR_INTERNET_CANNOT_CONNECT = 12029;
constexpr u32 ERROR_INTERNET_SEC_CERT_ERRORS = 12055;

// IBindStatusCallback / IBinding / IHttpNegotiate / IServiceProvider slots.
constexpr usize kCbOnStartBinding = 3;
constexpr usize kCbOnProgress = 6;
constexpr usize kCbOnStopBinding = 7;
constexpr usize kCbGetBindInfo = 8;
constexpr usize kNegotiateBeginningTransaction = 3;
constexpr usize kNegotiateOnResponse = 4;
constexpr usize kServiceQueryService = 3;

using Guid = vitreo::Guid;
constexpr Guid IID_IUnknown_{0x00000000u, 0x0000u, 0x0000u, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr Guid IID_IBinding{0x79EAC9C0u, 0xBAF9u, 0x11CEu, {0x8C, 0x82, 0x00, 0xAA, 0x00, 0x4B, 0xA9, 0x0B}};
constexpr Guid IID_IInternetProtocol{0x79EAC9E4u, 0xBAF9u, 0x11CEu, {0x8C, 0x82, 0x00, 0xAA, 0x00, 0x4B, 0xA9, 0x0B}};
constexpr Guid IID_IServiceProvider{0x6D5140C1u, 0x7436u, 0x11CEu, {0x80, 0x34, 0x00, 0xAA, 0x00, 0x60, 0x09, 0xFA}};
constexpr Guid IID_Af0ff408{0xAF0FF408u, 0x129Du, 0x4B20u, {0x91, 0xF0, 0x02, 0xBD, 0x23, 0xD8, 0x83, 0x52}};
constexpr Guid IID_IHttpNegotiate{0x79EAC9D2u, 0xBAF9u, 0x11CEu, {0x8C, 0x82, 0x00, 0xAA, 0x00, 0x4B, 0xA9, 0x0B}};
constexpr Guid IID_IHttpNegotiate2{0x4F9F9FCBu, 0xE0F4u, 0x48EBu, {0xB7, 0xAB, 0xFA, 0x2E, 0xA9, 0x36, 0x5C, 0xB4}};
constexpr Guid IID_IWindowForBindingUI{0x79EAC9D5u, 0xBAFAu, 0x11CEu, {0x8C, 0x82, 0x00, 0xAA, 0x00, 0x4B, 0xA9, 0x0B}};
constexpr Guid IID_IOleObject{0x00000112u, 0x0000u, 0x0000u, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr Guid IID_IObjectWithSite{0xFC4801A3u, 0x2BA9u, 0x11CFu, {0xA2, 0x29, 0x00, 0xAA, 0x00, 0x3D, 0x73, 0x52}};
constexpr Guid SID_SBindHost{0xFC4801A1u, 0x2BA9u, 0x11CFu, {0xA2, 0x29, 0x00, 0xAA, 0x00, 0x3D, 0x73, 0x52}};
constexpr Guid IID_IBindHost{0xFC4801A1u, 0x2BA9u, 0x11CFu, {0xA2, 0x29, 0x00, 0xAA, 0x00, 0x3D, 0x73, 0x52}};
constexpr Guid CLSID_HttpProtocol{0x79EAC9E2u, 0xBAF9u, 0x11CEu, {0x8C, 0x82, 0x00, 0xAA, 0x00, 0x4B, 0xA9, 0x0B}};
constexpr Guid CLSID_HttpSProtocol{0x79EAC9E5u, 0xBAF9u, 0x11CEu, {0x8C, 0x82, 0x00, 0xAA, 0x00, 0x4B, 0xA9, 0x0B}};
constexpr Guid CLSID_FileProtocol{0x79EAC9E7u, 0xBAF9u, 0x11CEu, {0x8C, 0x82, 0x00, 0xAA, 0x00, 0x4B, 0xA9, 0x0B}};

bool starts_with_ci(std::u16string_view text, std::string_view prefix) {
    if (text.size() < prefix.size()) return false;
    for (usize i = 0; i < prefix.size(); ++i) {
        const char16_t c = text[i];
        if (c >= 0x80 || std::tolower(static_cast<int>(c)) != std::tolower(static_cast<unsigned char>(prefix[i]))) return false;
    }
    return true;
}

std::string to_utf8(const std::u16string& s) {
    std::string out;
    for (usize i = 0; i < s.size(); ++i) {
        u32 cp = s[i];
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < s.size() && s[i + 1] >= 0xDC00 && s[i + 1] <= 0xDFFF) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (s[i + 1] - 0xDC00u);
            ++i;
        }
        if (cp < 0x80) out.push_back(static_cast<char>(cp));
        else if (cp < 0x800) { out.push_back(static_cast<char>(0xC0 | (cp >> 6))); out.push_back(static_cast<char>(0x80 | (cp & 0x3F))); }
        else if (cp < 0x10000) { out.push_back(static_cast<char>(0xE0 | (cp >> 12))); out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F))); out.push_back(static_cast<char>(0x80 | (cp & 0x3F))); }
        else { out.push_back(static_cast<char>(0xF0 | (cp >> 18))); out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F))); out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F))); out.push_back(static_cast<char>(0x80 | (cp & 0x3F))); }
    }
    return out;
}

std::u16string from_utf8(std::string_view s) {
    std::u16string out;
    for (usize i = 0; i < s.size();) {
        const u8 c = static_cast<u8>(s[i]);
        u32 cp = 0xFFFD;
        usize len = 1;
        if (c < 0x80) cp = c;
        else if ((c >> 5) == 6 && i + 1 < s.size()) { cp = ((c & 0x1Fu) << 6) | (static_cast<u8>(s[i + 1]) & 0x3Fu); len = 2; }
        else if ((c >> 4) == 14 && i + 2 < s.size()) { cp = ((c & 0x0Fu) << 12) | ((static_cast<u8>(s[i + 1]) & 0x3Fu) << 6) | (static_cast<u8>(s[i + 2]) & 0x3Fu); len = 3; }
        else if ((c >> 3) == 30 && i + 3 < s.size()) { cp = ((c & 0x07u) << 18) | ((static_cast<u8>(s[i + 1]) & 0x3Fu) << 12) | ((static_cast<u8>(s[i + 2]) & 0x3Fu) << 6) | (static_cast<u8>(s[i + 3]) & 0x3Fu); len = 4; }
        i += len;
        if (cp >= 0x10000) { cp -= 0x10000; out.push_back(static_cast<char16_t>(0xD800 + (cp >> 10))); out.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF))); }
        else out.push_back(static_cast<char16_t>(cp));
    }
    return out;
}

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

/// The extension the MIME database (HKCR\MIME\Database\Content Type\<type>
/// Extension) gives a Content-Type, as Windows' default registry has it.
std::string extension_for_content_type(std::string type) {
    if (const usize semi = type.find(';'); semi != std::string::npos) type.resize(semi);
    while (!type.empty() && type.back() == ' ') type.pop_back();
    type = lower(type);
    static constexpr std::pair<std::string_view, std::string_view> kTable[] = {
        {"text/plain", ".txt"}, {"text/html", ".htm"}, {"text/xml", ".xml"}, {"text/css", ".css"},
        {"text/javascript", ".js"}, {"application/javascript", ".js"}, {"application/json", ".json"},
        {"application/xml", ".xml"}, {"application/pdf", ".pdf"}, {"application/zip", ".zip"},
        {"application/x-zip-compressed", ".zip"}, {"application/x-msdownload", ".exe"},
        {"application/x-msi", ".msi"}, {"application/x-ms-installer", ".msi"},
        {"application/x-gzip", ".gz"}, {"application/x-compressed", ".tgz"},
        {"image/png", ".png"}, {"image/jpeg", ".jpg"}, {"image/gif", ".gif"}, {"image/bmp", ".bmp"},
        {"image/x-icon", ".ico"}, {"image/svg+xml", ".svg"}, {"audio/mpeg", ".mp3"},
        {"audio/wav", ".wav"}, {"video/mp4", ".mp4"}, {"application/vnd.ms-cab-compressed", ".cab"},
    };
    for (const auto& [mime, ext] : kTable) {
        if (type == mime) return std::string(ext);
    }
    return {};
}

/// The MIME type urlmon reports: the server's when it is unambiguous, else
/// sniffed from the data (FindMimeFromData's binary/text split and the common
/// signatures). No Content-Type reports text/html (probe chunked/short/empty).
std::string reported_mime(const std::string& server_type, const std::vector<u8>& data) {
    std::string type = server_type;
    if (const usize semi = type.find(';'); semi != std::string::npos) type.resize(semi);
    type = lower(type);
    while (!type.empty() && type.back() == ' ') type.pop_back();
    if (type.empty()) return "text/html";
    if (type != "application/octet-stream" && type != "text/plain") return server_type.substr(0, server_type.find(';'));
    const auto has = [&](std::string_view sig) {
        return data.size() >= sig.size() && std::memcmp(data.data(), sig.data(), sig.size()) == 0;
    };
    if (has("MZ")) return "application/x-msdownload";
    if (has("PK\x03\x04")) return "application/x-zip-compressed";
    if (has("%PDF")) return "application/pdf";
    if (has("\x89PNG")) return "image/png";
    if (has("GIF8")) return "image/gif";
    if (has("\xFF\xD8\xFF")) return "image/jpeg";
    if (has("BM")) return "image/bmp";
    if (has("\x1F\x8B")) return "application/x-gzip";
    if (has("MSCF")) return "application/x-cab-compressed";
    for (u8 b : data) {
        if (b < 0x20 && b != '\t' && b != '\r' && b != '\n' && b != 0x0C) return "application/octet-stream";
    }
    return "text/plain";
}

/// The cache file's base name: Content-Disposition's filename, else the URL
/// path's last segment (without query or fragment), else "index".
std::string cache_base_name(const std::string& url, const std::string& disposition) {
    std::string name;
    const std::string lowered = lower(disposition);
    if (const usize at = lowered.find("filename="); at != std::string::npos) {
        usize start = at + 9;
        if (start < disposition.size() && disposition[start] == '"') {
            const usize end = disposition.find('"', start + 1);
            name = disposition.substr(start + 1, end == std::string::npos ? std::string::npos : end - start - 1);
        } else {
            const usize end = disposition.find(';', start);
            name = disposition.substr(start, end == std::string::npos ? std::string::npos : end - start);
        }
    }
    if (name.empty()) {
        std::string path = url;
        if (const usize scheme = path.find("://"); scheme != std::string::npos) {
            const usize slash = path.find('/', scheme + 3);
            path = slash == std::string::npos ? std::string{} : path.substr(slash);
        }
        if (const usize q = path.find_first_of("?#"); q != std::string::npos) path.resize(q);
        if (const usize slash = path.rfind('/'); slash != std::string::npos) name = path.substr(slash + 1);
    }
    for (char& c : name) {
        if (std::strchr("\\/:*?\"<>|", c) != nullptr || static_cast<u8>(c) < 0x20) c = '_';
    }
    return name.empty() ? std::string("index") : name;
}

std::string header_value(const http_wire::ResponseHead& head, std::string_view name) {
    for (const auto& field : head.fields) {
        if (field.name.size() == name.size() && lower(field.name) == lower(std::string(name))) return field.value;
    }
    return {};
}

/// Decodes gzip / deflate bodies (Accept-Encoding: gzip, deflate).
class BodyDecoder {
public:
    explicit BodyDecoder(const std::string& encoding) {
        const std::string e = lower(encoding);
        if (e == "gzip" || e == "x-gzip" || e == "deflate") {
            active_ = inflateInit2(&z_, 15 + 32) == Z_OK;   // zlib or gzip header
            raw_fallback_ = e == "deflate";
        }
    }
    ~BodyDecoder() { if (active_) inflateEnd(&z_); }
    BodyDecoder(const BodyDecoder&) = delete;
    BodyDecoder& operator=(const BodyDecoder&) = delete;

    bool feed(const u8* data, usize size, std::vector<u8>& out) {
        if (!active_) { out.insert(out.end(), data, data + size); return true; }
        z_.next_in = const_cast<Bytef*>(data);
        z_.avail_in = static_cast<uInt>(size);
        while (z_.avail_in > 0) {
            u8 buffer[16384];
            z_.next_out = buffer;
            z_.avail_out = sizeof(buffer);
            const int rc = inflate(&z_, Z_NO_FLUSH);
            out.insert(out.end(), buffer, buffer + (sizeof(buffer) - z_.avail_out));
            if (rc == Z_STREAM_END) return true;
            if (rc == Z_DATA_ERROR && raw_fallback_ && !tried_raw_) {
                // "deflate" sent as a raw stream (no zlib header).
                tried_raw_ = true;
                inflateEnd(&z_);
                if (inflateInit2(&z_, -15) != Z_OK) return false;
                z_.next_in = const_cast<Bytef*>(data);
                z_.avail_in = static_cast<uInt>(size);
                continue;
            }
            if (rc != Z_OK && rc != Z_BUF_ERROR) return false;
            if (rc == Z_BUF_ERROR && z_.avail_out != 0) break;
        }
        return true;
    }

private:
    z_stream z_{};
    bool active_ = false;
    bool raw_fallback_ = false;
    bool tried_raw_ = false;
};

}  // namespace

// -----------------------------------------------------------------------------
// The binding
// -----------------------------------------------------------------------------

struct UrlmonManager::Binding {
    GuestMemory& memory;
    const GuestFunctionCaller& call;
    bool is64;
    GuestAddr callback = 0;
    GuestAddr binding = 0;            ///< the IBinding object handed out
    GuestAddr negotiate = 0;          ///< the callback's IHttpNegotiate
    HeapManager* heap = nullptr;

    u64 invoke(GuestAddr object, usize slot, std::initializer_list<u64> rest) const {
        if (object == 0 || !call) return E_FAIL;
        const auto vtable = is64 ? memory.read_u64(object).value_or(0) : memory.read_u32(object).value_or(0);
        if (vtable == 0) return E_FAIL;
        const usize P = is64 ? 8u : 4u;
        const auto fn = is64 ? memory.read_u64(vtable + slot * P).value_or(0)
                             : memory.read_u32(vtable + slot * P).value_or(0);
        if (fn == 0) return E_FAIL;
        u64 args[8] = {object};
        usize n = 1;
        for (u64 a : rest) args[n++] = a;
        return call(fn, args, n);
    }

    /// A guest copy of @p text (process heap), freed by release_string.
    GuestAddr string(const std::u16string& text) const {
        if (!heap) return 0;
        const u64 at = heap->heap_alloc(heap->get_process_heap(), 0, (text.size() + 1) * 2);
        if (at == 0) return 0;
        (void)memory.write_bytes(at, reinterpret_cast<const Byte*>(text.data()), text.size() * 2);
        (void)memory.write_u16(at + text.size() * 2, 0);
        return at;
    }
    void release_string(GuestAddr at) const {
        if (heap && at) (void)heap->heap_free(heap->get_process_heap(), 0, at);
    }

    /// QueryInterface on the callback; the interface is released unless kept.
    GuestAddr query(GuestAddr object, const Guid& iid, bool keep) const {
        if (object == 0 || !heap) return 0;
        const u64 scratch = heap->heap_alloc(heap->get_process_heap(), 0x8, 32);
        if (scratch == 0) return 0;
        (void)memory.write_bytes(scratch, reinterpret_cast<const Byte*>(&iid), sizeof(iid));
        const u32 hr = static_cast<u32>(invoke(object, 0, {scratch, scratch + 16}));
        GuestAddr result = 0;
        if (hr == S_OK) {
            result = is64 ? memory.read_u64(scratch + 16).value_or(0) : memory.read_u32(scratch + 16).value_or(0);
        }
        (void)heap->heap_free(heap->get_process_heap(), 0, scratch);
        if (result != 0 && !keep) {
            (void)invoke(result, 2, {});
            result = 0;
        }
        return result;
    }

    u32 progress(u32 code, u64 prog, u64 max, const std::optional<std::u16string>& text) const {
        if (callback == 0) return S_OK;
        const GuestAddr s = text ? string(*text) : 0;
        const u32 hr = static_cast<u32>(invoke(callback, kCbOnProgress,
            {static_cast<u32>(prog), static_cast<u32>(max), code, s}));
        release_string(s);
        return hr;
    }
};

namespace {

/// Bind-result state of one IBinding object.
struct BindingState {
    u32 refs = 1;
    bool aborted = false;
    bool finished = false;
    i32 priority = 0;
    u32 result = 0;
    Guid protocol{};
};

}  // namespace

struct UrlmonManager::BindingTable {
    std::mutex mutex;
    std::unordered_map<GuestAddr, BindingState> objects;
    std::vector<GuestAddr> free_slots;
};

UrlmonManager::UrlmonManager(GuestMemory& memory) : m_memory(memory) {}
UrlmonManager::~UrlmonManager() = default;

UrlmonManager::BindingTable& UrlmonManager::bindings() {
    if (!m_bindings) m_bindings = std::make_unique<BindingTable>();
    return *m_bindings;
}

GuestAddr UrlmonManager::create_binding(bool is64, const Guid& protocol) {
    if (!ensure_storage()) return 0;
    auto& table = bindings();
    std::lock_guard lock(table.mutex);
    GuestAddr address = 0;
    if (!table.free_slots.empty()) {
        address = table.free_slots.back();
        table.free_slots.pop_back();
    } else {
        if (m_next_object + 0x20 > m_region_base + STORAGE_SIZE_BYTES) return 0;
        address = m_next_object;
        m_next_object += 0x20;
    }
    const GuestAddr vtable = is64 ? m_binding_vtable64 : m_binding_vtable32;
    if (!write_pointer(address, vtable, is64)) return 0;
    BindingState state;
    state.protocol = protocol;
    table.objects[address] = state;
    return address;
}

void UrlmonManager::set_binding_result(GuestAddr binding, u32 result, bool finished) {
    auto& table = bindings();
    std::lock_guard lock(table.mutex);
    if (auto it = table.objects.find(binding); it != table.objects.end()) {
        it->second.result = result;
        if (finished) it->second.finished = true;
    }
}

bool UrlmonManager::binding_aborted(GuestAddr binding) {
    auto& table = bindings();
    std::lock_guard lock(table.mutex);
    const auto it = table.objects.find(binding);
    return it != table.objects.end() && it->second.aborted;
}

void UrlmonManager::release_binding(GuestAddr binding) {
    auto& table = bindings();
    std::lock_guard lock(table.mutex);
    auto it = table.objects.find(binding);
    if (it == table.objects.end()) return;
    if (--it->second.refs == 0) {
        table.objects.erase(it);
        table.free_slots.push_back(binding);
    }
}

void UrlmonManager::impl_Binding_QueryInterface(Marshaler& m) {
    const GuestAddr self = m.arg_ptr(0);
    const GuestAddr iid_ptr = m.arg_ptr(1);
    const GuestAddr out = m.arg_ptr(2);
    if (out == 0) { m.set_return(E_POINTER); return; }
    (void)m.write_ptr(out, 0);
    Guid iid{};
    if (iid_ptr == 0 || m.memory().read_bytes(iid_ptr, reinterpret_cast<Byte*>(&iid), sizeof(iid)).is_err()) {
        m.set_return(E_INVALIDARG);
        return;
    }
    auto& table = bindings();
    std::lock_guard lock(table.mutex);
    auto it = table.objects.find(self);
    // IWinInetInfo / IWinInetHttpInfo are not offered (probe IBinding.QI).
    if (it == table.objects.end() ||
        (std::memcmp(&iid, &IID_IUnknown_, sizeof(iid)) != 0 && std::memcmp(&iid, &IID_IBinding, sizeof(iid)) != 0)) {
        m.set_return(E_NOINTERFACE);
        return;
    }
    ++it->second.refs;
    (void)m.write_ptr(out, self);
    m.set_return(S_OK);
}

void UrlmonManager::impl_Binding_AddRef(Marshaler& m) {
    auto& table = bindings();
    std::lock_guard lock(table.mutex);
    auto it = table.objects.find(m.arg_ptr(0));
    m.set_return(it == table.objects.end() ? 0u : ++it->second.refs);
}

void UrlmonManager::impl_Binding_Release(Marshaler& m) {
    const GuestAddr self = m.arg_ptr(0);
    auto& table = bindings();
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

void UrlmonManager::impl_Binding_Abort(Marshaler& m) {
    // The first Abort of a running binding succeeds; a second (or one after
    // the binding finished) is E_FAIL (probe IBinding.Abort(again)).
    auto& table = bindings();
    std::lock_guard lock(table.mutex);
    auto it = table.objects.find(m.arg_ptr(0));
    if (it == table.objects.end() || it->second.aborted || it->second.finished) {
        m.set_return(E_FAIL);
        return;
    }
    it->second.aborted = true;
    m.set_return(S_OK);
}

void UrlmonManager::impl_Binding_Suspend(Marshaler& m) {
    // E_NOTIMPL on Windows (probe IBinding.Suspend).
    (void)m.arg_ptr(0);
    m.set_return(E_NOTIMPL);
}

void UrlmonManager::impl_Binding_Resume(Marshaler& m) {
    // Windows faults inside urlmon here after the refused Suspend (probe);
    // nothing was suspended, so there is nothing to resume.
    (void)m.arg_ptr(0);
    m.set_return(E_NOTIMPL);
}

void UrlmonManager::impl_Binding_SetPriority(Marshaler& m) {
    auto& table = bindings();
    std::lock_guard lock(table.mutex);
    auto it = table.objects.find(m.arg_ptr(0));
    if (it == table.objects.end()) { m.set_return(E_INVALIDARG); return; }
    it->second.priority = static_cast<i32>(m.arg(1));
    m.set_return(S_OK);
}

void UrlmonManager::impl_Binding_GetPriority(Marshaler& m) {
    const GuestAddr out = m.arg_ptr(1);
    if (out == 0) { m.set_return(E_INVALIDARG); return; }
    i32 priority = 0;
    {
        auto& table = bindings();
        std::lock_guard lock(table.mutex);
        auto it = table.objects.find(m.arg_ptr(0));
        if (it == table.objects.end()) { m.set_return(E_INVALIDARG); return; }
        priority = it->second.priority;
    }
    (void)m.write_u32(out, static_cast<u32>(priority));
    m.set_return(S_OK);
}

void UrlmonManager::impl_Binding_GetBindResult(Marshaler& m) {
    // HRESULT GetBindResult(CLSID* pclsidProtocol, DWORD* pdwResult,
    //     LPOLESTR* pszResult, DWORD* dwReserved)
    const GuestAddr clsid_out = m.arg_ptr(1);
    const GuestAddr result_out = m.arg_ptr(2);
    const GuestAddr text_out = m.arg_ptr(3);
    if (clsid_out == 0 || result_out == 0 || text_out == 0) { m.set_return(E_INVALIDARG); return; }
    BindingState state;
    {
        auto& table = bindings();
        std::lock_guard lock(table.mutex);
        auto it = table.objects.find(m.arg_ptr(0));
        if (it == table.objects.end()) { m.set_return(E_INVALIDARG); return; }
        state = it->second;
    }
    (void)m.memory().write_bytes(clsid_out, reinterpret_cast<const Byte*>(&state.protocol), sizeof(Guid));
    (void)m.write_u32(result_out, state.result);
    (void)m.write_ptr(text_out, 0);
    m.set_return(S_OK);
}

// -----------------------------------------------------------------------------
// The download
// -----------------------------------------------------------------------------

std::string UrlmonManager::user_agent(bool is64) const {
    std::string ua = "Mozilla/4.0 (compatible; MSIE 7.0; Windows NT 6.2; ";
    ua += is64 ? "Win64; x64" : "WOW64";
    ua += "; Trident/7.0";
    if (m_services.user_agent_tokens) {
        for (const auto& token : m_services.user_agent_tokens()) ua += "; " + token;
    }
    ua += ")";
    return ua;
}

std::optional<std::string> UrlmonManager::cache_directory() const {
    if (!m_services.env) return std::nullopt;
    auto base = m_services.env("LOCALAPPDATA");
    if (!base || base->empty()) {
        auto profile = m_services.env("USERPROFILE");
        if (!profile || profile->empty()) return std::nullopt;
        base = *profile + "\\AppData\\Local";
    }
    return *base + "\\Microsoft\\Windows\\INetCache\\IE";
}

std::optional<std::string> UrlmonManager::full_path(const std::string& path) const {
    const std::string cwd = m_services.current_directory ? m_services.current_directory() : std::string("C:\\");
    const auto full = capsule::win32_full_path(path, cwd);
    if (!full) return std::nullopt;
    return full->path;
}

bool UrlmonManager::write_file(const std::string& path, const std::vector<u8>& data, u32& error) {
    FileManager* files = m_services.files;
    if (!files) { error = error_codes::ERROR_NOT_SUPPORTED; return false; }
    const auto full = full_path(path);
    if (!full) { error = error_codes::ERROR_INVALID_NAME; return false; }
    const Handle h = files->create_file(*full, GENERIC_WRITE, 0, CREATE_ALWAYS, 0x80 /*FILE_ATTRIBUTE_NORMAL*/);
    if (h == 0 || h == INVALID_HANDLE) { error = get_last_error(); return false; }
    const auto vfs_handle = files->vfs_handle_for(h);
    bool ok = vfs_handle != capsule::INVALID_FILE_HANDLE;
    usize written = 0;
    while (ok && written < data.size()) {
        const auto n = files->vfs().write(vfs_handle, std::span<const u8>(data.data() + written, data.size() - written));
        if (n.is_err() || n.value() == 0) { ok = false; break; }
        written += n.value();
    }
    (void)files->close_file(h);
    if (!ok) error = error_codes::ERROR_WRITE_FAULT;
    return ok;
}

bool UrlmonManager::read_file(const std::string& path, std::vector<u8>& data, u32& error) {
    FileManager* files = m_services.files;
    if (!files) { error = error_codes::ERROR_NOT_SUPPORTED; return false; }
    const auto full = full_path(path);
    if (!full) { error = error_codes::ERROR_INVALID_NAME; return false; }
    const Handle h = files->create_file(*full, GENERIC_READ, 1 | 2, OPEN_EXISTING, 0);
    if (h == 0 || h == INVALID_HANDLE) { error = get_last_error(); return false; }
    const auto vfs_handle = files->vfs_handle_for(h);
    bool ok = vfs_handle != capsule::INVALID_FILE_HANDLE;
    std::vector<u8> chunk(65536);
    while (ok) {
        const auto n = files->vfs().read(vfs_handle, std::span<u8>(chunk.data(), chunk.size()));
        if (n.is_err()) { ok = false; break; }
        if (n.value() == 0) break;
        data.insert(data.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(n.value()));
    }
    (void)files->close_file(h);
    if (!ok) error = error_codes::ERROR_READ_FAULT;
    return ok;
}

std::string UrlmonManager::unique_cache_path(const std::string& base_name, const std::string& extension) {
    const auto dir = cache_directory();
    if (!dir || !m_services.files) return {};
    auto& vfs = m_services.files->vfs();
    // Create the directory chain under the profile on first use.
    std::string partial;
    usize pos = 0;
    while (pos <= dir->size()) {
        usize next = dir->find('\\', pos);
        if (next == std::string::npos) next = dir->size();
        partial = dir->substr(0, next);
        if (partial.size() > 3) (void)vfs.create_dir(partial);
        pos = next + 1;
    }
    std::string stem = base_name;
    std::string ext = extension;
    if (const usize dot = stem.rfind('.'); dot != std::string::npos && dot != 0) {
        ext = stem.substr(dot);
        stem.resize(dot);
    }
    for (u32 n = 1; n < 100000; ++n) {
        const std::string candidate = *dir + "\\" + stem + "[" + std::to_string(n) + "]" + ext;
        if (vfs.stat(candidate).is_err()) return candidate;
    }
    return {};
}

UrlmonManager::DownloadResult UrlmonManager::download(Marshaler& m, const std::u16string& url,
                                                      const std::optional<std::u16string>& destination,
                                                      GuestAddr caller, GuestAddr callback,
                                                      bool cache_only) {
    DownloadResult out;
    const bool is64 = m.cpu_is_64bit();
    auto& memory = m.memory();
    Binding b{memory, m_services.call, is64};
    b.callback = callback;
    b.heap = m_services.heap;

    // Scheme: http(s), file, or a DOS / UNC path.
    const bool dos_path = (url.size() >= 3 && url[1] == u':' && (url[2] == u'\\' || url[2] == u'/') &&
                           ((url[0] | 0x20) >= u'a' && (url[0] | 0x20) <= u'z')) ||
                          (url.size() >= 2 && url[0] == u'\\' && url[1] == u'\\');
    const bool file_url = starts_with_ci(url, "file:") || dos_path;
    const bool https = starts_with_ci(url, "https://");
    const bool http = starts_with_ci(url, "http://") || https;
    if (!file_url && !http) {
        if (starts_with_ci(url, "ftp://")) {
            static std::once_flag once;
            std::call_once(once, [] {
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED urlmon!URLDownloadToFile: ftp: protocol\n");
            });
        }
        set_last_error(error_codes::ERROR_FILE_NOT_FOUND);
        out.hr = INET_E_UNKNOWN_PROTOCOL;
        return out;
    }
    if (!m_services.call && callback != 0) {
        static std::once_flag once;
        std::call_once(once, [] {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED urlmon!URLDownloadToFile: no guest COM caller for IBindStatusCallback\n");
        });
        out.hr = INET_E_DOWNLOAD_FAILURE;
        return out;
    }

    // pCaller: Learn's IBindHost discovery. A container that offers a bind
    // host would have the download run through IBindHost::MonikerBindToStorage,
    // which Vitreo's urlmon does not have.
    if (caller != 0 && m_services.call) {
        const GuestAddr provider = b.query(caller, IID_IServiceProvider, true);
        (void)b.query(caller, IID_IOleObject, false);
        (void)b.query(caller, IID_IObjectWithSite, false);
        if (provider != 0) {
            GuestAddr host = 0;
            if (m_services.heap) {
                const u64 scratch = m_services.heap->heap_alloc(m_services.heap->get_process_heap(), 0x8, 48);
                if (scratch != 0) {
                    (void)memory.write_bytes(scratch, reinterpret_cast<const Byte*>(&SID_SBindHost), 16);
                    (void)memory.write_bytes(scratch + 16, reinterpret_cast<const Byte*>(&IID_IBindHost), 16);
                    if (static_cast<u32>(b.invoke(provider, kServiceQueryService, {scratch, scratch + 16, scratch + 32})) == S_OK) {
                        host = is64 ? memory.read_u64(scratch + 32).value_or(0) : memory.read_u32(scratch + 32).value_or(0);
                    }
                    (void)m_services.heap->heap_free(m_services.heap->get_process_heap(), 0, scratch);
                }
            }
            (void)b.invoke(provider, 2, {});
            if (host != 0) {
                (void)b.invoke(host, 2, {});
                static std::once_flag once;
                std::call_once(once, [] {
                    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED urlmon!URLDownloadToFile: binding through the caller's IBindHost\n");
                });
                out.hr = INET_E_DOWNLOAD_FAILURE;
                return out;
            }
        }
    }

    const Guid protocol = file_url ? CLSID_FileProtocol : (https ? CLSID_HttpSProtocol : CLSID_HttpProtocol);
    u32 grf_bindf = 0;
    if (callback != 0) {
        (void)b.invoke(callback, 1, {});   // AddRef for the binding
        // GetBindInfo(&grfBINDF, &bindinfo): cbSize = sizeof(BINDINFO).
        const u32 bindinfo_size = is64 ? 128u : 84u;
        const u64 scratch = m_services.heap
            ? m_services.heap->heap_alloc(m_services.heap->get_process_heap(), 0x8, bindinfo_size + 16) : 0;
        if (scratch == 0) {
            (void)b.invoke(callback, 2, {});
            out.hr = E_OUTOFMEMORY;
            return out;
        }
        (void)memory.write_u32(scratch + 16, bindinfo_size);
        const u32 hr = static_cast<u32>(b.invoke(callback, kCbGetBindInfo, {scratch, scratch + 16}));
        grf_bindf = memory.read_u32(scratch).value_or(0);
        const u32 verb = memory.read_u32(scratch + 16 + (is64 ? 52u : 32u)).value_or(0);
        (void)m_services.heap->heap_free(m_services.heap->get_process_heap(), 0, scratch);
        if (static_cast<i32>(hr) < 0) {
            (void)b.invoke(callback, 2, {});
            out.hr = hr;
            return out;
        }
        if (verb != 0) {
            // BINDVERB_POST / PUT / CUSTOM carry request data in the BINDINFO.
            static std::once_flag once;
            std::call_once(once, [] {
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED urlmon!URLDownloadToFile: BINDINFO.dwBindVerb other than BINDVERB_GET\n");
            });
            (void)b.invoke(callback, 2, {});
            out.hr = INET_E_DOWNLOAD_FAILURE;
            return out;
        }
        (void)b.query(callback, IID_IInternetProtocol, false);
        (void)b.query(callback, IID_IServiceProvider, false);
        b.binding = create_binding(is64, protocol);
        const u32 start = static_cast<u32>(b.invoke(callback, kCbOnStartBinding, {0xFF, b.binding}));
        if (static_cast<i32>(start) < 0) {
            const u32 stop = start == E_ABORT ? E_ABORT : INET_E_DOWNLOAD_FAILURE;
            set_binding_result(b.binding, start, true);
            (void)b.invoke(callback, kCbOnStopBinding, {stop, 0});
            release_binding(b.binding);
            (void)b.invoke(callback, 2, {});
            out.hr = start;
            return out;
        }
    }
    (void)grf_bindf;   // no read cache: every download is a fresh one

    // Ends the binding: OnStopBinding(stop), releases, returns @p hr.
    const auto finish = [&](u32 stop, u32 hr, u32 bind_result) {
        if (callback != 0) {
            set_binding_result(b.binding, bind_result, true);
            if (b.negotiate) (void)b.invoke(b.negotiate, 2, {});
            (void)b.invoke(callback, kCbOnStopBinding, {stop, 0});
            release_binding(b.binding);
            (void)b.invoke(callback, 2, {});
        }
        out.hr = hr;
        return out;
    };
    // An abort before BEGINDOWNLOADDATA fails the call; afterwards it does not.
    bool data_started = false;
    const auto aborted = [&](u32 progress_hr) {
        return progress_hr == E_ABORT || (b.binding != 0 && binding_aborted(b.binding));
    };
    const auto abort_result = [&]() { return finish(E_ABORT, data_started ? S_OK : E_ABORT, E_ABORT); };

    std::vector<u8> body;
    std::u16string current = url;
    std::string server_type;
    std::string disposition;
    u64 content_length = 0;
    std::string cache_path;

    if (file_url) {
        if (callback != 0) (void)b.query(callback, IID_IInternetProtocol, false);
        if (aborted(b.progress(BINDSTATUS_SENDINGREQUEST, 0, 0, std::u16string{}))) return abort_result();
        std::string path;
        if (dos_path) {
            path = to_utf8(url);
        } else {
            const auto converted = shlwapi_url::path_from_url(url, 0);
            if (converted.hr != S_OK) {
                set_last_error(error_codes::ERROR_PATH_NOT_FOUND);
                return finish(INET_E_RESOURCE_NOT_FOUND, INET_E_RESOURCE_NOT_FOUND, error_codes::ERROR_PATH_NOT_FOUND);
            }
            path = to_utf8(converted.text);
        }
        u32 error = 0;
        if (!read_file(path, body, error)) {
            set_last_error(error);
            return finish(INET_E_RESOURCE_NOT_FOUND, INET_E_RESOURCE_NOT_FOUND, error);
        }
        cache_path = full_path(path).value_or(path);
        const std::string ext = lower(path.substr(path.rfind('.') == std::string::npos ? path.size() : path.rfind('.')));
        server_type = ext == ".txt" ? "text/plain" : ext == ".htm" || ext == ".html" ? "text/html" : std::string{};
        const std::string mime = server_type.empty() ? reported_mime("application/octet-stream", body) : server_type;
        if (aborted(b.progress(BINDSTATUS_MIMETYPEAVAILABLE, 0, 0, from_utf8(mime)))) return abort_result();
        data_started = true;
        const u64 total = body.size();
        if (aborted(b.progress(BINDSTATUS_BEGINDOWNLOADDATA, total, total, url))) return abort_result();
        if (aborted(b.progress(BINDSTATUS_CACHEFILENAMEAVAILABLE, total, total, from_utf8(cache_path)))) return abort_result();
        if (aborted(b.progress(BINDSTATUS_ENDDOWNLOADDATA, total, total, url))) return abort_result();
    } else {
        if (callback != 0) {
            (void)b.query(callback, IID_IInternetProtocol, false);
            (void)b.query(callback, IID_Af0ff408, false);
            b.negotiate = b.query(callback, IID_IHttpNegotiate, true);
            (void)b.query(callback, IID_IHttpNegotiate2, false);
            (void)b.query(callback, IID_IWindowForBindingUI, false);
        }
        std::shared_ptr<HttpStream> stream;
        for (u32 redirects = 0;; ++redirects) {
            const std::string url8 = to_utf8(current);
            if (aborted(b.progress(BINDSTATUS_PROXYDETECTING, 0, 0, std::nullopt))) return abort_result();
            // Host and its address for FINDINGRESOURCE / CONNECTING.
            std::string host;
            {
                usize start = url8.find("://") + 3;
                usize end = url8.find_first_of("/?#", start);
                host = url8.substr(start, end == std::string::npos ? std::string::npos : end - start);
                if (const usize at = host.rfind('@'); at != std::string::npos) host = host.substr(at + 1);
                if (!host.empty() && host[0] == '[') {
                    host = host.substr(1, host.find(']') - 1);
                } else if (const usize colon = host.rfind(':'); colon != std::string::npos) {
                    host.resize(colon);
                }
            }
            u8 literal[16];
            const bool is_literal = ::inet_pton(AF_INET, host.c_str(), literal) == 1 ||
                                    ::inet_pton(AF_INET6, host.c_str(), literal) == 1;
            std::string address = host;
            if (!is_literal) {
                if (aborted(b.progress(BINDSTATUS_FINDINGRESOURCE, 0, 0, from_utf8(host)))) return abort_result();
                addrinfo hints{};
                hints.ai_socktype = SOCK_STREAM;
                addrinfo* list = nullptr;
                if (::getaddrinfo(host.c_str(), nullptr, &hints, &list) != 0 || list == nullptr) {
                    return finish(INET_E_RESOURCE_NOT_FOUND, INET_E_RESOURCE_NOT_FOUND, ERROR_INTERNET_NAME_NOT_RESOLVED);
                }
                char text[64] = {};
                if (list->ai_family == AF_INET) {
                    ::inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(list->ai_addr)->sin_addr, text, sizeof(text));
                } else {
                    ::inet_ntop(AF_INET6, &reinterpret_cast<sockaddr_in6*>(list->ai_addr)->sin6_addr, text, sizeof(text));
                }
                ::freeaddrinfo(list);
                address = text;
            }
            if (aborted(b.progress(BINDSTATUS_CONNECTING, 0, 0, from_utf8(address)))) return abort_result();
            if (aborted(b.progress(BINDSTATUS_SENDINGREQUEST, 0, 0, std::nullopt))) return abort_result();

            std::vector<std::pair<std::string, std::string>> headers = {
                {"Accept", "*/*"},
            };
            if (is64) headers.emplace_back("UA-CPU", "AMD64");
            headers.emplace_back("Accept-Encoding", "gzip, deflate");
            headers.emplace_back("User-Agent", user_agent(is64));
            {
                usize start = url8.find("://") + 3;
                usize end = url8.find_first_of("/?#", start);
                std::string authority = url8.substr(start, end == std::string::npos ? std::string::npos : end - start);
                if (const usize at = authority.rfind('@'); at != std::string::npos) authority = authority.substr(at + 1);
                headers.emplace_back("Host", authority);
            }
            headers.emplace_back("Connection", "Keep-Alive");
            // IHttpNegotiate::BeginningTransaction(szURL, szHeaders, dwReserved,
            // &pszAdditionalHeaders): the callback may add request headers.
            if (b.negotiate != 0 && m_services.heap) {
                const GuestAddr s_url = b.string(current);
                const u64 out_slot = m_services.heap->heap_alloc(m_services.heap->get_process_heap(), 0x8, 8);
                const u32 hr = static_cast<u32>(b.invoke(b.negotiate, kNegotiateBeginningTransaction, {s_url, 0, 0, out_slot}));
                const GuestAddr extra = out_slot ? (is64 ? memory.read_u64(out_slot).value_or(0) : memory.read_u32(out_slot).value_or(0)) : 0;
                b.release_string(s_url);
                if (out_slot) (void)m_services.heap->heap_free(m_services.heap->get_process_heap(), 0, out_slot);
                if (hr == E_ABORT) return abort_result();
                if (extra != 0) {
                    std::u16string text;
                    for (u32 i = 0; i < 65536; ++i) {
                        const u16 ch = memory.read_u16(extra + i * 2).value_or(0);
                        if (ch == 0) break;
                        text.push_back(static_cast<char16_t>(ch));
                    }
                    free_task_memory(m, extra);
                    const std::string lines = to_utf8(text);
                    usize pos = 0;
                    while (pos < lines.size()) {
                        usize end = lines.find('\n', pos);
                        if (end == std::string::npos) end = lines.size();
                        std::string line = lines.substr(pos, end - pos);
                        if (!line.empty() && line.back() == '\r') line.pop_back();
                        if (const usize colon = line.find(':'); colon != std::string::npos && colon > 0) {
                            std::string value = line.substr(colon + 1);
                            while (!value.empty() && value.front() == ' ') value.erase(value.begin());
                            headers.emplace_back(line.substr(0, colon), value);
                        }
                        pos = end + 1;
                    }
                }
            }
            stream = std::make_shared<HttpStream>();
            // A body cut short by the server ends the download with what
            // arrived (probe short-body: 10 of 100 bytes, S_OK).
            if (!stream->start("GET", url8, headers, {}, HttpTransportTimeouts{}, 0,
                               HttpStream::ShortBody::Eof)) {
                return finish(INET_E_UNKNOWN_PROTOCOL, INET_E_UNKNOWN_PROTOCOL, 0);
            }
            if (!stream->wait_headers(60000)) {
                const int code = stream->error_code();
                const u32 hr = code == -1001 ? INET_E_CONNECTION_TIMEOUT
                             : code == -1200 ? INET_E_SECURITY_PROBLEM : INET_E_RESOURCE_NOT_FOUND;
                const u32 result = code == -1001 ? ERROR_INTERNET_TIMEOUT
                                 : code == -1200 ? ERROR_INTERNET_SEC_CERT_ERRORS
                                 : code == -1003 ? ERROR_INTERNET_NAME_NOT_RESOLVED : ERROR_INTERNET_CANNOT_CONNECT;
                return finish(hr, hr, result);
            }
            if (b.binding != 0 && binding_aborted(b.binding)) return abort_result();
            const int status = stream->status_code();
            const auto& head = stream->response_head();
            if (callback != 0) (void)b.query(callback, IID_IHttpNegotiate, false);
            if ((status == 301 || status == 302 || status == 303 || status == 307 || status == 308) && redirects < 20) {
                const std::string location = header_value(head, "Location");
                if (!location.empty()) {
                    const auto combined = shlwapi_url::combine(current, from_utf8(location), 0);
                    const std::u16string next = combined.hr == S_OK ? combined.text : from_utf8(location);
                    if (aborted(b.progress(BINDSTATUS_RESPONSE_STATUS, 0, 0, from_utf8(std::to_string(status))))) return abort_result();
                    if (aborted(b.progress(BINDSTATUS_REDIRECTING, 0, 0, next))) return abort_result();
                    stream->cancel();
                    current = next;
                    continue;
                }
            }
            if (b.negotiate != 0 && m_services.heap) {
                // IHttpNegotiate::OnResponse(dwResponseCode, szResponseHeaders,
                //     szRequestHeaders, &pszAdditionalRequestHeaders)
                std::string raw = head.version + " " + std::to_string(head.status) +
                                  (head.reason.empty() ? std::string{} : " " + head.reason) + "\r\n";
                for (const auto& field : head.fields) raw += field.name + ": " + field.value + "\r\n";
                raw += "\r\n";
                const GuestAddr s_head = b.string(from_utf8(raw));
                const u64 out_slot = m_services.heap->heap_alloc(m_services.heap->get_process_heap(), 0x8, 8);
                const u32 hr = static_cast<u32>(b.invoke(b.negotiate, kNegotiateOnResponse, {static_cast<u32>(status), s_head, 0, out_slot}));
                const GuestAddr extra = out_slot ? (is64 ? memory.read_u64(out_slot).value_or(0) : memory.read_u32(out_slot).value_or(0)) : 0;
                if (extra) free_task_memory(m, extra);
                b.release_string(s_head);
                if (out_slot) (void)m_services.heap->heap_free(m_services.heap->get_process_heap(), 0, out_slot);
                if (hr == E_ABORT) return abort_result();
            }
            if (status == 404) return finish(INET_E_OBJECT_NOT_FOUND, INET_E_OBJECT_NOT_FOUND, INET_E_OBJECT_NOT_FOUND);
            if (status < 200 || status >= 300) {
                if ((status == 401 || status == 407) && callback != 0) {
                    static std::once_flag once;
                    std::call_once(once, [] {
                        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED urlmon!URLDownloadToFile: HTTP authentication (IAuthenticate)\n");
                    });
                }
                return finish(INET_E_DOWNLOAD_FAILURE, INET_E_DOWNLOAD_FAILURE, INET_E_DOWNLOAD_FAILURE);
            }
            break;
        }
        server_type = header_value(stream->response_head(), "Content-Type");
        disposition = header_value(stream->response_head(), "Content-Disposition");
        const long long declared = stream->content_length();
        BodyDecoder decoder(header_value(stream->response_head(), "Content-Encoding"));
        const std::string url8 = to_utf8(current);
        cache_path = unique_cache_path(cache_base_name(url8, disposition), extension_for_content_type(server_type));
        if (lower(disposition).find("attachment") != std::string::npos) {
            if (aborted(b.progress(BINDSTATUS_CONTENTDISPOSITIONATTACH, 0, 0, from_utf8(cache_path)))) return abort_result();
        }
        // The first chunk decides the reported MIME type.
        std::vector<u8> wire(65536);
        u64 received = 0;
        int n = stream->read(wire.data(), wire.size(), 60000);
        if (n < 0) {
            return finish(INET_E_DOWNLOAD_FAILURE, INET_E_DOWNLOAD_FAILURE, ERROR_INTERNET_CANNOT_CONNECT);
        }
        received += static_cast<u64>(n);
        if (!decoder.feed(wire.data(), static_cast<usize>(n), body)) {
            return finish(INET_E_DOWNLOAD_FAILURE, INET_E_DOWNLOAD_FAILURE, INET_E_DOWNLOAD_FAILURE);
        }
        // Everything that arrived with the first read counts as one chunk.
        while (stream->available() > 0) {
            const int more = stream->read(wire.data(), wire.size(), 0);
            if (more <= 0) break;
            received += static_cast<u64>(more);
            if (!decoder.feed(wire.data(), static_cast<usize>(more), body)) {
                return finish(INET_E_DOWNLOAD_FAILURE, INET_E_DOWNLOAD_FAILURE, INET_E_DOWNLOAD_FAILURE);
            }
        }
        const bool more_coming = n > 0 && !stream->finished();
        content_length = declared >= 0 ? static_cast<u64>(declared) : (more_coming ? 0 : received);
        if (aborted(b.progress(BINDSTATUS_MIMETYPEAVAILABLE, 0, 0, from_utf8(reported_mime(server_type, body))))) return abort_result();
        data_started = true;
        const std::u16string where = current;
        if (aborted(b.progress(BINDSTATUS_BEGINDOWNLOADDATA, received, content_length, where))) return abort_result();
        if (aborted(b.progress(BINDSTATUS_CACHEFILENAMEAVAILABLE, received, content_length, from_utf8(cache_path)))) return abort_result();
        if (n > 0) {
            for (;;) {
                const int r = stream->read(wire.data(), wire.size(), 60000);
                if (r == 0) break;
                if (r < 0) {
                    return finish(INET_E_DOWNLOAD_FAILURE, S_OK, INET_E_DOWNLOAD_FAILURE);
                }
                received += static_cast<u64>(r);
                if (!decoder.feed(wire.data(), static_cast<usize>(r), body)) {
                    return finish(INET_E_DOWNLOAD_FAILURE, S_OK, INET_E_DOWNLOAD_FAILURE);
                }
                if (aborted(b.progress(BINDSTATUS_DOWNLOADINGDATA, received, std::max(content_length, received), where))) {
                    stream->cancel();
                    return abort_result();
                }
            }
        }
        if (aborted(b.progress(BINDSTATUS_ENDDOWNLOADDATA, received, received, where))) return abort_result();
        // The cache copy.
        if (!body.empty() && !cache_path.empty()) {
            u32 error = 0;
            if (!write_file(cache_path, body, error)) cache_path.clear();
        }
    }

    if (cache_only) {
        out.cache_path = from_utf8(cache_path);
        if (cache_path.empty()) return finish(E_ABORT, INET_E_DOWNLOAD_FAILURE, INET_E_DOWNLOAD_FAILURE);
        return finish(S_OK, S_OK, S_OK);
    }
    // An empty body creates no file and completes with S_OK (probe empty-body).
    if (body.empty()) return finish(S_OK, S_OK, S_OK);
    if (!destination || destination->empty()) return finish(E_ABORT, S_OK, E_ABORT);
    u32 error = 0;
    if (!write_file(to_utf8(*destination), body, error)) return finish(E_ABORT, S_OK, E_ABORT);
    return finish(S_FALSE, S_OK, S_FALSE);
}

void UrlmonManager::free_task_memory(Marshaler& m, GuestAddr block) {
    if (block == 0 || !m_services.call || !m_services.guest_export) return;
    const GuestAddr free_fn = m_services.guest_export("ole32.dll", "CoTaskMemFree");
    if (free_fn == 0) return;
    const u64 args[1] = {block};
    (void)m_services.call(free_fn, args, 1);
    (void)m;
}

// -----------------------------------------------------------------------------
// Exports
// -----------------------------------------------------------------------------

namespace {

std::optional<std::u16string> read_wide(Marshaler& m, GuestAddr at) {
    if (at == 0) return std::nullopt;
    std::u16string out;
    for (u32 i = 0; i < 32768; ++i) {
        const auto ch = m.read_u16(at + i * 2);
        if (ch.is_err() || ch.value() == 0) break;
        out.push_back(static_cast<char16_t>(ch.value()));
    }
    return out;
}

std::optional<std::u16string> read_ansi(Marshaler& m, GuestAddr at) {
    if (at == 0) return std::nullopt;
    std::string bytes;
    for (u32 i = 0; i < 32768; ++i) {
        const auto ch = m.read_u8(at + i);
        if (ch.is_err() || ch.value() == 0) break;
        bytes.push_back(static_cast<char>(ch.value()));
    }
    return shlwapi_url::from_ansi(bytes);
}

}  // namespace

void UrlmonManager::url_download_to_file(Marshaler& m, bool wide) {
    // HRESULT URLDownloadToFile(LPUNKNOWN pCaller, LPCTSTR szURL,
    //     LPCTSTR szFileName, DWORD dwReserved, LPBINDSTATUSCALLBACK lpfnCB)
    const GuestAddr caller = m.arg_ptr(0);
    const GuestAddr url_ptr = m.arg_ptr(1);
    const GuestAddr file_ptr = m.arg_ptr(2);
    (void)m.arg(3);   // dwReserved: not checked (probe reserved-1)
    const GuestAddr callback = m.arg_ptr(4);
    const auto url = wide ? read_wide(m, url_ptr) : read_ansi(m, url_ptr);
    if (!url) {
        m.set_return(E_INVALIDARG);
        return;
    }
    const auto file = wide ? read_wide(m, file_ptr) : read_ansi(m, file_ptr);
    const auto result = download(m, *url, file, caller, callback, false);
    m.set_return(result.hr);
}

void UrlmonManager::url_download_to_cache_file(Marshaler& m, bool wide) {
    // HRESULT URLDownloadToCacheFile(LPUNKNOWN lpUnkcaller, LPCSTR szURL,
    //     LPTSTR szFileName, DWORD cchFileName, DWORD dwReserved,
    //     IBindStatusCallback* pBSC)
    const GuestAddr caller = m.arg_ptr(0);
    const GuestAddr url_ptr = m.arg_ptr(1);
    const GuestAddr name_ptr = m.arg_ptr(2);
    const u32 capacity = static_cast<u32>(m.arg(3));
    (void)m.arg(4);
    const GuestAddr callback = m.arg_ptr(5);
    if (capacity == 0 || name_ptr == 0) {
        m.set_return(E_OUTOFMEMORY);
        return;
    }
    if (wide) (void)m.write_u16(name_ptr, 0);
    else (void)m.write_u8(name_ptr, 0);
    const auto url = wide ? read_wide(m, url_ptr) : read_ansi(m, url_ptr);
    if (!url) {
        m.set_return(E_INVALIDARG);
        return;
    }
    const auto result = download(m, *url, std::nullopt, caller, callback, true);
    if (result.hr != S_OK) {
        m.set_return(result.hr);
        return;
    }
    if (wide) {
        if (result.cache_path.size() + 1 > capacity) { m.set_return(E_OUTOFMEMORY); return; }
        for (usize i = 0; i < result.cache_path.size(); ++i) (void)m.write_u16(name_ptr + i * 2, result.cache_path[i]);
        (void)m.write_u16(name_ptr + result.cache_path.size() * 2, 0);
    } else {
        const std::string ansi = shlwapi_url::to_ansi(result.cache_path);
        if (ansi.size() + 1 > capacity) { m.set_return(E_OUTOFMEMORY); return; }
        (void)m.memory().write_bytes(name_ptr, reinterpret_cast<const Byte*>(ansi.data()), ansi.size());
        (void)m.write_u8(name_ptr + ansi.size(), 0);
    }
    m.set_return(S_OK);
}

void UrlmonManager::impl_URLDownloadToFileW(Marshaler& m) { url_download_to_file(m, true); }
void UrlmonManager::impl_URLDownloadToFileA(Marshaler& m) { url_download_to_file(m, false); }
void UrlmonManager::impl_URLDownloadToCacheFileW(Marshaler& m) { url_download_to_cache_file(m, true); }
void UrlmonManager::impl_URLDownloadToCacheFileA(Marshaler& m) { url_download_to_cache_file(m, false); }

}  // namespace vitreo::winapi::urlmon
