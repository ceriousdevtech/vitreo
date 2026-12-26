#pragma once

/// @file urlmon.hpp
/// @brief urlmon.dll CoInternetCreateSecurityManager + IInternetSecurityManager.
///
/// Guest exports (x86 stdcall bytes = 4 * arg count, including this for COM):
///   CoInternetCreateSecurityManager          12  (pSP, ppSM, dwReserved)
///
/// Internal COM method thunks (not IAT exports; dll_registry looks these up):
///   _Urlmon_QueryInterface                   12  (this, riid, ppv)
///   _Urlmon_AddRef                            4  (this)
///   _Urlmon_Release                           4  (this)
///   _Urlmon_SetSecuritySite                   8  (this, pSite)
///   _Urlmon_GetSecuritySite                   8  (this, ppSite)
///   _Urlmon_MapUrlToZone                     16  (this, pwszUrl, pdwZone, dwFlags)
///   _Urlmon_GetSecurityId                    20  (this, pwszUrl, pbSecurityId,
///                                                 pcbSecurityId, dwReserved)
///   _Urlmon_ProcessUrlAction                 36  (this, pwszUrl, dwAction, pPolicy,
///                                                 cbPolicy, pContext, cbContext,
///                                                 dwFlags, dwReserved)
///   _Urlmon_QueryCustomPolicy                32  (this, pwszUrl, guidKey, ppPolicy,
///                                                 pcbPolicy, pContext, cbContext,
///                                                 dwReserved)
///   _Urlmon_SetZoneMapping                   16  (this, dwZone, lpszPattern, dwFlags)
///   _Urlmon_GetZoneMappings                  16  (this, dwZone, ppenumString, dwFlags)
///
/// dll_registry wiring (do not forget UrlmonManager in the WinAPI context):
///   (void)reg.register_dll(
///       "urlmon.dll", winapi::create_urlmon_thunks(ctx.urlmon_mgr));
///   winapi::UrlmonManager::MethodThunks methods{};
///   methods.query_interface =
///       reg.get_thunk_address("urlmon.dll", "_Urlmon_QueryInterface");
///   methods.add_ref =
///       reg.get_thunk_address("urlmon.dll", "_Urlmon_AddRef");
///   methods.release =
///       reg.get_thunk_address("urlmon.dll", "_Urlmon_Release");
///   methods.set_security_site =
///       reg.get_thunk_address("urlmon.dll", "_Urlmon_SetSecuritySite");
///   methods.get_security_site =
///       reg.get_thunk_address("urlmon.dll", "_Urlmon_GetSecuritySite");
///   methods.map_url_to_zone =
///       reg.get_thunk_address("urlmon.dll", "_Urlmon_MapUrlToZone");
///   methods.get_security_id =
///       reg.get_thunk_address("urlmon.dll", "_Urlmon_GetSecurityId");
///   methods.process_url_action =
///       reg.get_thunk_address("urlmon.dll", "_Urlmon_ProcessUrlAction");
///   methods.query_custom_policy =
///       reg.get_thunk_address("urlmon.dll", "_Urlmon_QueryCustomPolicy");
///   methods.set_zone_mapping =
///       reg.get_thunk_address("urlmon.dll", "_Urlmon_SetZoneMapping");
///   methods.get_zone_mappings =
///       reg.get_thunk_address("urlmon.dll", "_Urlmon_GetZoneMappings");
///   ctx.urlmon_mgr.set_method_thunks(methods);

#include "winapi/core/guest_com.hpp"
#include "winapi/core/thunk_registry.hpp"

#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>
#include <vitreo/guid.hpp>
#include "winapi/fwd.hpp"

namespace vitreo {
class GuestMemory;
}

namespace vitreo::capsule { class Registry; }
namespace vitreo::winapi::uri { struct Uri; }

namespace vitreo::winapi::inline urlmon {

/// The IUri method thunk names in vtable order (uri_com.cpp).
extern const char* const kUriMethodNames[28];

class UrlmonManager {
public:
    struct MethodThunks {
        GuestAddr query_interface{0};
        GuestAddr add_ref{0};
        GuestAddr release{0};
        GuestAddr set_security_site{0};
        GuestAddr get_security_site{0};
        GuestAddr map_url_to_zone{0};
        GuestAddr get_security_id{0};
        GuestAddr process_url_action{0};
        GuestAddr query_custom_policy{0};
        GuestAddr set_zone_mapping{0};
        GuestAddr get_zone_mappings{0};
        // IBinding (URLDownloadToFile / URLDownloadToCacheFile).
        GuestAddr binding_query_interface{0};
        GuestAddr binding_add_ref{0};
        GuestAddr binding_release{0};
        GuestAddr binding_abort{0};
        GuestAddr binding_suspend{0};
        GuestAddr binding_resume{0};
        GuestAddr binding_set_priority{0};
        GuestAddr binding_get_priority{0};
        GuestAddr binding_get_bind_result{0};
        /// IUri, in kUriMethodNames order.
        std::array<GuestAddr, 28> uri{};
    };

    /// What the download engine needs from the rest of the process.
    struct Services {
        GuestFunctionCaller call;            ///< guest COM methods (IBindStatusCallback)
        FileManager* files = nullptr;        ///< destination / source / cache files
        HeapManager* heap = nullptr;         ///< guest strings and out parameters
        std::function<std::optional<std::string>(std::string_view)> env;   ///< environment variables
        std::function<std::string()> current_directory;
        /// "Post Platform" User-Agent tokens (HKLM\...\Internet
        /// Settings\5.0\User Agent\Post Platform value names).
        std::function<std::vector<std::string>()> user_agent_tokens;
        /// A guest export's address (ole32!CoTaskMemFree).
        std::function<GuestAddr(std::string_view dll, std::string_view name)> guest_export;
        capsule::Registry* registry = nullptr;
        ComTaskMemoryManager* task_memory = nullptr;
        std::function<std::optional<std::string>()> process_image_path;
    };
    /// Keeps an already installed guest caller when @p services has none.
    void set_services(Services services) {
        if (!services.call) services.call = std::move(m_services.call);
        m_services = std::move(services);
    }
    void set_guest_function_caller(GuestFunctionCaller call) { m_services.call = std::move(call); }

    explicit UrlmonManager(GuestMemory& memory);
    ~UrlmonManager();

    void set_method_thunks(MethodThunks thunks);

    void impl_CoInternetCreateSecurityManager(Marshaler& m);
    void impl_QueryInterface(Marshaler& m);
    void impl_AddRef(Marshaler& m);
    void impl_Release(Marshaler& m);
    void impl_SetSecuritySite(Marshaler& m);
    void impl_GetSecuritySite(Marshaler& m);
    void impl_MapUrlToZone(Marshaler& m);
    void impl_GetSecurityId(Marshaler& m);
    void impl_ProcessUrlAction(Marshaler& m);
    void impl_QueryCustomPolicy(Marshaler& m);
    void impl_SetZoneMapping(Marshaler& m);
    void impl_GetZoneMappings(Marshaler& m);

    void impl_URLDownloadToFileW(Marshaler& m);
    void impl_URLDownloadToFileA(Marshaler& m);
    void impl_URLDownloadToCacheFileW(Marshaler& m);
    void impl_URLDownloadToCacheFileA(Marshaler& m);
    void impl_FindMimeFromData(Marshaler& m);
    void impl_Binding_QueryInterface(Marshaler& m);
    void impl_Binding_AddRef(Marshaler& m);
    void impl_Binding_Release(Marshaler& m);
    void impl_Binding_Abort(Marshaler& m);
    void impl_Binding_Suspend(Marshaler& m);
    void impl_Binding_Resume(Marshaler& m);
    void impl_Binding_SetPriority(Marshaler& m);
    void impl_Binding_GetPriority(Marshaler& m);
    void impl_Binding_GetBindResult(Marshaler& m);

    void impl_CreateUri(Marshaler& m);
    void impl_CoInternetParseUrl(Marshaler& m);
    void impl_Uri_QueryInterface(Marshaler& m);
    void impl_Uri_AddRef(Marshaler& m);
    void impl_Uri_Release(Marshaler& m);
    void impl_Uri_GetPropertyBSTR(Marshaler& m);
    void impl_Uri_GetPropertyLength(Marshaler& m);
    void impl_Uri_GetPropertyDWORD(Marshaler& m);
    void impl_Uri_HasProperty(Marshaler& m);
    void impl_Uri_GetProperties(Marshaler& m);
    void impl_Uri_IsEqual(Marshaler& m);
    /// IUri::GetPropertyBSTR / the Get<Property>(BSTR*) methods.
    void uri_property_bstr(Marshaler& m, GuestAddr self, u32 property, GuestAddr out, u32 flags);
    /// IUri::GetPropertyDWORD / GetHostType, GetPort, GetScheme, GetZone.
    void uri_property_dword(Marshaler& m, GuestAddr self, u32 property, GuestAddr out);

    /// How CoInternetParseUrl reports *pcchResult when the action fails.
    enum class CchRule : u8 { Untouched, Zero, Capacity, Value };
    /// One CoInternetParseUrl answer before the buffer rules.
    struct ParseOutcome {
        u32 hr = 0;
        bool ok = false;
        std::u16string text;
        CchRule failure = CchRule::Untouched;
        u32 failure_value = 0;
        bool counts_terminator = false;   ///< *pcchResult includes the terminator
        u32 reported_length = 0;          ///< a fixed *pcchResult (PARSE_ROOTDOCUMENT)
        u32 small_hr = 0;                 ///< the HRESULT for a short buffer (default E_POINTER)
        bool about = false;               ///< about: clears the buffer on a short one
    };
    [[nodiscard]] static ParseOutcome parse_url(const std::u16string& url, u32 action, u32 flags);

    /// The User-Agent urlmon sends (probe request lines).
    [[nodiscard]] std::string user_agent(bool is64) const;

private:
    struct Binding;
    struct BindingTable;
    struct UriTable;
    [[nodiscard]] UriTable& uris();
    [[nodiscard]] std::optional<uri::Uri> uri_value(GuestAddr object);
    [[nodiscard]] GuestAddr allocate_bstr(Marshaler& m, const std::u16string& text);
    struct DownloadResult {
        u32 hr = 0;
        std::u16string cache_path;
    };
    [[nodiscard]] DownloadResult download(Marshaler& m, const std::u16string& url,
                                          const std::optional<std::u16string>& destination,
                                          GuestAddr caller, GuestAddr callback, bool cache_only);
    void url_download_to_file(Marshaler& m, bool wide);
    void url_download_to_cache_file(Marshaler& m, bool wide);
    [[nodiscard]] BindingTable& bindings();
    [[nodiscard]] GuestAddr create_binding(bool is64, const vitreo::Guid& protocol);
    void set_binding_result(GuestAddr binding, u32 result, bool finished);
    [[nodiscard]] bool binding_aborted(GuestAddr binding);
    void release_binding(GuestAddr binding);
    void free_task_memory(Marshaler& m, GuestAddr block);
    [[nodiscard]] std::optional<std::string> cache_directory() const;
    [[nodiscard]] std::optional<std::string> full_path(const std::string& path) const;
    [[nodiscard]] std::string unique_cache_path(const std::string& base_name, const std::string& extension);
    bool write_file(const std::string& path, const std::vector<u8>& data, u32& error);
    bool read_file(const std::string& path, std::vector<u8>& data, u32& error);

    static constexpr usize STORAGE_SIZE_BYTES = 0x10000;
    struct Object {
        u32 ref_count{1};
        GuestAddr security_site{0};
    };

    [[nodiscard]] bool ensure_storage();
    void write_vtables();
    [[nodiscard]] bool write_pointer(
        GuestAddr address, GuestAddr value, bool is_64bit);
    [[nodiscard]] GuestAddr create_security_manager(bool is_64bit);

    GuestMemory& m_memory;
    MethodThunks m_method_thunks{};
    GuestAddr m_region_base{0};
    GuestAddr m_vtable32{0};
    GuestAddr m_vtable64{0};
    GuestAddr m_binding_vtable32{0};
    GuestAddr m_binding_vtable64{0};
    GuestAddr m_uri_vtable32{0};
    GuestAddr m_uri_vtable64{0};
    GuestAddr m_next_object{0};
    Services m_services;
    std::unique_ptr<BindingTable> m_bindings;
    std::unique_ptr<UriTable> m_uris;
    std::unordered_map<GuestAddr, Object> m_objects;
};

[[nodiscard]] DllExports create_urlmon_thunks(UrlmonManager& manager);
/// CreateUri, CoInternetParseUrl and the IUri method rows (uri_com.cpp).
void register_uri_rows(DllExports& exports, UrlmonManager& manager);

}  // namespace vitreo::winapi::urlmon
