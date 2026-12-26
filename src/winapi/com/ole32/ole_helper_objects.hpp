// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
/// @file ole_helper_objects.hpp
/// @brief ole32's stand-alone helper objects: CreateBindCtx (IBindCtx),
///        CreateDataAdviseHolder (IDataAdviseHolder), CreateOleAdviseHolder
///        (IOleAdviseHolder), their IEnumSTATDATA enumerators, the generic
///        error object (CreateErrorInfo, ICreateErrorInfo + IErrorInfo) and
///        the calling thread's error object (SetErrorInfo / GetErrorInfo,
///        shared with oleaut32), and the registry readers OleRegGetUserType
///        and OleRegEnumVerbs (IEnumOLEVERB).
///
/// Contract: Microsoft Learn (objbase.h, objidl.h, oleidl.h, oleauto.h,
/// ole2.h) and the SDK headers (vtable order, IIDs, HRESULTs, BIND_OPTS3 /
/// STATDATA / OLEVERB layouts). Everything Learn leaves open was measured on
/// Windows by tools/oracle_probe/ole_helpers_probe.c; the results are in
/// tests/oracle_data/ole_helpers_probe{32,64}.expected.

#include <vitreo/common.hpp>
#include <vitreo/guid.hpp>

#include <map>
#include <set>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline ole32 {

class ComCoreManager;

/// The calling guest thread's error object (SetErrorInfo / GetErrorInfo).
/// One slot per guest thread (a guest thread runs on its own host thread),
/// shared by the ole32 and oleaut32 exports, as Windows forwards both to
/// combase's one per-thread error object.
[[nodiscard]] GuestAddr& com_thread_error_info() noexcept;

class OleHelperObjects {
public:
    explicit OleHelperObjects(ComCoreManager& com) noexcept : m_com(com) {}

    /// The public exports (CreateBindCtx, ...) and every Vitreo_* method
    /// thunk of the objects above (ole32.dll).
    void append_thunks(DllExports& exports);

    // Public exports (stdcall argument layout read from the marshaler).
    u32 create_bind_ctx(Marshaler& m);
    u32 create_data_advise_holder(Marshaler& m);
    u32 create_ole_advise_holder(Marshaler& m);
    u32 create_error_info(Marshaler& m);
    u32 set_error_info(Marshaler& m);
    u32 get_error_info(Marshaler& m);
    u32 ole_reg_get_user_type(Marshaler& m);
    u32 ole_reg_enum_verbs(Marshaler& m);
    u32 co_get_marshal_size_max(Marshaler& m);
    u32 co_marshal_interface(Marshaler& m);
    u32 co_disconnect_object(Marshaler& m);
    u32 is_equal_guid(Marshaler& m);
    u32 co_register_channel_hook(Marshaler& m);
    u32 ole_query_link_from_data(Marshaler& m);
    u32 stg_create_storage_ex(Marshaler& m);

    /// CoUnmarshalInterface for an OBJREF CoMarshalInterface wrote in this
    /// process (standard) or a custom one: @p header is the first 24 bytes
    /// (signature, flags, iid), already read from @p stream. nullopt when the
    /// OBJREF is not one of these (another process's standard OBJREF).
    std::optional<u32> unmarshal_objref(Marshaler& m, GuestAddr stream,
                                        const std::vector<u8>& header,
                                        GuestAddr riid, GuestAddr out);
    /// CoReleaseMarshalData for the same packets; nullopt when not ours.
    std::optional<u32> release_objref(Marshaler& m, GuestAddr stream);

private:
    enum class Kind : u8 { BindCtx, DataAdvise, OleAdvise, EnumStatData, EnumVerb,
                           CreateErrorInfo, ErrorInfo };

    struct Connection {
        u32 id{0};
        GuestAddr sink{0};
        std::vector<u8> format;      ///< FORMATETC bytes, ptd = 0
        std::vector<u8> target;      ///< DVTARGETDEVICE bytes, empty when ptd was NULL
        u32 advf{0};
    };
    struct Verb {
        i32 verb{0};
        std::u16string name;
        u32 menu_flags{0};
        u32 attribs{0};
    };
    struct Object {
        Kind kind{Kind::BindCtx};
        u32 refs{1};
        GuestAddr block{0};          ///< CoTaskMem block holding interface(s) + vtable(s)
        GuestAddr primary{0};        ///< identity / IUnknown interface
        GuestAddr secondary{0};      ///< IErrorInfo of an error object
        // IBindCtx
        std::vector<u8> bind_opts;   ///< BIND_OPTS3 bytes as last set
        u32 bind_opts_size{0};       ///< cbStruct as last set
        std::vector<GuestAddr> bound;
        std::vector<std::pair<std::u16string, GuestAddr>> params;
        // IDataAdviseHolder / IOleAdviseHolder / IEnumSTATDATA
        std::vector<Connection> connections;   ///< IOleAdviseHolder: index + 1 = cookie, sink 0 = free
        u32 next_connection{1};
        // IEnumSTATDATA / IEnumOLEVERB
        std::vector<Verb> verbs;
        usize position{0};
        // Error object
        Guid guid{};
        std::optional<std::u16string> source, description, help_file;
        u32 help_context{0};
    };

    /// Lay out an object with one interface per entry of @p vtables
    /// ({iface*}... then each vtable) in task memory; 0 on failure.
    GuestAddr new_object(Marshaler& m, Kind kind,
                         std::initializer_list<std::initializer_list<const char*>> vtables,
                         std::shared_ptr<Object>& out);
    std::shared_ptr<Object> find(GuestAddr iface, Kind kind);
    std::shared_ptr<Object> find_any(GuestAddr iface);
    void destroy(Marshaler& m, const std::shared_ptr<Object>& obj);

    u32 query_interface(Marshaler& m);
    u32 add_ref(Marshaler& m);
    u32 release(Marshaler& m);

    // IBindCtx
    u32 bind_register_bound(Marshaler& m);
    u32 bind_revoke_bound(Marshaler& m);
    u32 bind_release_bound(Marshaler& m);
    u32 bind_set_options(Marshaler& m);
    u32 bind_get_options(Marshaler& m);
    u32 bind_get_rot(Marshaler& m);
    u32 bind_register_param(Marshaler& m);
    u32 bind_get_param(Marshaler& m);
    u32 bind_enum_param(Marshaler& m);
    u32 bind_revoke_param(Marshaler& m);
    // IDataAdviseHolder
    u32 data_advise(Marshaler& m);
    u32 data_unadvise(Marshaler& m);
    u32 data_enum_advise(Marshaler& m);
    u32 data_send(Marshaler& m);
    // IOleAdviseHolder
    u32 ole_advise(Marshaler& m);
    u32 ole_unadvise(Marshaler& m);
    u32 ole_enum_advise(Marshaler& m);
    u32 ole_send(Marshaler& m, u32 sink_slot, bool with_moniker);
    // IEnumSTATDATA / IEnumOLEVERB
    u32 enum_next(Marshaler& m);
    u32 enum_skip(Marshaler& m);
    u32 enum_reset(Marshaler& m);
    u32 enum_clone(Marshaler& m);
    // ICreateErrorInfo / IErrorInfo
    u32 error_set_guid(Marshaler& m);
    u32 error_set_string(Marshaler& m, std::optional<std::u16string> Object::* field);
    u32 error_set_help_context(Marshaler& m);
    u32 error_get_guid(Marshaler& m);
    u32 error_get_string(Marshaler& m, std::optional<std::u16string> Object::* field);
    u32 error_get_help_context(Marshaler& m);

    /// One OnDataChange to @p c, fetching the data from @p data_object
    /// unless the connection asked for ADVF_NODATA (and @p force_data is off).
    void notify_data(Marshaler& m, const Connection& c, GuestAddr data_object, bool with_data);
    GuestAddr new_statdata_enum(Marshaler& m, std::vector<Connection> items, usize position);
    GuestAddr new_verb_enum(Marshaler& m, std::vector<Verb> verbs, usize position);
    GuestAddr task_string(Marshaler& m, const std::u16string& text);
    GuestAddr alloc_bstr(Marshaler& m, const std::u16string& text);
    std::optional<std::u16string> read_wstr(Marshaler& m, GuestAddr at);

    struct Exported {
        GuestAddr iface{0};   ///< the riid interface, holding a reference unless TABLEWEAK
        u32 flags{0};         ///< MSHLFLAGS
    };
    /// IStream::Read / Write through the guest stream.
    bool stream_read(Marshaler& m, GuestAddr stream, std::vector<u8>& out, usize size);
    u32 stream_write(Marshaler& m, GuestAddr stream, const std::vector<u8>& bytes);
    GuestAddr query(Marshaler& m, GuestAddr punk, const Guid& iid);
    bool apartment_entered(Marshaler& m);

    ComCoreManager& m_com;
    std::mutex m_mutex;
    std::map<u64, Exported> m_exported;          ///< standard OBJREFs by OID
    /// OIDs CoDisconnectObject cut: their packets no longer unmarshal
    /// (CO_E_OBJNOTCONNECTED) and CoReleaseMarshalData accepts them once.
    std::set<u64> m_disconnected;
    u64 m_next_oid{1};
    std::vector<std::pair<Guid, GuestAddr>> m_channel_hooks;
    std::map<GuestAddr, std::shared_ptr<Object>> m_objects;   ///< by interface pointer
};

}  // namespace vitreo::winapi::ole32
