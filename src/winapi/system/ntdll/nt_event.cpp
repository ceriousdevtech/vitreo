/// @file nt_event.cpp
/// @brief ntdll event services.
///
/// Learn (ZwCreateEvent, ZwOpenEvent, ZwSetEvent, ZwClearEvent,
/// ZwQueryEvent's EVENT_BASIC_INFORMATION) documents the prototypes. The
/// rules below that Learn does not state are measured, x64 and x86, by
/// tools/oracle_probe/nt_event_probe:
///  * EventType 0 is NotificationEvent (manual reset), 1 SynchronizationEvent;
///    anything else is STATUS_INVALID_PARAMETER. InitialState is a BOOLEAN:
///    only its low byte counts.
///  * OBJECT_ATTRIBUTES.Length must be the structure size
///    (STATUS_INVALID_PARAMETER); an empty ObjectName is an unnamed event; a
///    name with no RootDirectory that does not start with '\' is
///    STATUS_OBJECT_PATH_SYNTAX_BAD; a directory that does not exist is
///    STATUS_OBJECT_PATH_NOT_FOUND.
///  * a name already taken by an event is STATUS_OBJECT_NAME_COLLISION, or
///    with OBJ_OPENIF a handle to it and STATUS_OBJECT_NAME_EXISTS; taken by
///    another type it is STATUS_OBJECT_TYPE_MISMATCH. NtOpenEvent of a free
///    name is STATUS_OBJECT_NAME_NOT_FOUND.
///  * set / reset / pulse report PreviousState; a handle without
///    EVENT_MODIFY_STATE (or EVENT_QUERY_STATE for a query) is
///    STATUS_ACCESS_DENIED, a non-event STATUS_OBJECT_TYPE_MISMATCH, a bad or
///    NULL handle STATUS_INVALID_HANDLE.
///  * NtQueryEvent: class 0 only (STATUS_INVALID_INFO_CLASS), Length exactly
///    8 (STATUS_INFO_LENGTH_MISMATCH), ReturnLength untouched on failure.
/// None of them touches the thread's Win32 last error.

#include "winapi/system/ntdll/nt_event.hpp"
#include "winapi/core/export_table.hpp"

#include "winapi/common/object_access_constants.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "winapi/system/ntdll/object/object_namespace.hpp"
#include "winapi/system/ntdll/object/object_attributes.hpp"
#include "winapi/system/ntdll/sync/sync.hpp"


namespace vitreo::winapi::inline ntdll {

namespace {

constexpr u32 kStatusSuccess = 0x00000000u;
constexpr u32 kStatusObjectNameExists = 0x40000000u;
constexpr u32 kStatusInvalidInfoClass = 0xC0000003u;
constexpr u32 kStatusInfoLengthMismatch = 0xC0000004u;
constexpr u32 kStatusInvalidHandle = 0xC0000008u;
constexpr u32 kStatusInvalidParameter = 0xC000000Du;
constexpr u32 kStatusNoMemory = 0xC0000017u;
constexpr u32 kStatusAccessDenied = 0xC0000022u;
constexpr u32 kStatusObjectTypeMismatch = 0xC0000024u;
constexpr u32 kStatusObjectNameInvalid = 0xC0000033u;
constexpr u32 kStatusObjectNameNotFound = 0xC0000034u;
constexpr u32 kStatusObjectNameCollision = 0xC0000035u;
constexpr u32 kStatusObjectPathNotFound = 0xC000003Au;
constexpr u32 kStatusObjectPathSyntaxBad = 0xC000003Bu;

constexpr u32 kObjInherit = 0x00000002u;
constexpr u32 kObjOpenIf = 0x00000080u;
constexpr u32 kEventQueryState = 0x00000001u;

constexpr std::string_view kGlobalDirectory = "\\BaseNamedObjects\\";

std::string session_directory() {
    return "\\Sessions\\" + std::to_string(kVitreoSessionId) + "\\BaseNamedObjects\\";
}

/// What OBJECT_ATTRIBUTES says about the object to create or open.
struct ObjectRequest {
    bool inherit{false};
    bool open_if{false};
    std::string name;  ///< Win32 SyncManager key; empty = unnamed
};

/// Read OBJECT_ATTRIBUTES (winternl): Length, RootDirectory, ObjectName,
/// Attributes at pointer-sized strides; UNICODE_STRING Length then Buffer.
u32 read_event_attributes(Marshaler& m, HandleTable& handles, GuestAddr oa,
                          ObjectRequest& request) {
    if (oa == 0) return kStatusSuccess;
    const ObjectAttributesPolicy policy{.fault_status = kStatusInvalidParameter};
    ObjectAttributes attributes;
    if (const u32 st = read_object_attributes(m, oa, policy, attributes); st != kStatusSuccess) {
        return st;
    }
    request.inherit = (attributes.attributes & kObjInherit) != 0;
    request.open_if = (attributes.attributes & kObjOpenIf) != 0;

    std::string nt_name;
    std::u16string text;
    if (attributes.object_name != 0) {
        if (const u32 st = read_object_name(m, attributes.object_name, policy.fault_status,
                                            /*buffer_first=*/false, text);
            st != kStatusSuccess) {
            return st;
        }
        if (!text.empty()) {
            nt_name = utf16_to_utf8(reinterpret_cast<const u16*>(text.data()),
                                    static_cast<int>(text.size()));
        }
    }
    if (attributes.root != 0) {
        // Relative to an object directory handle (nt_namespace_probe "event
        // in dir"; no name is STATUS_OBJECT_NAME_INVALID, an absolute one
        // STATUS_OBJECT_PATH_SYNTAX_BAD, another handle type a mismatch).
        if (const u32 st = namespace_absolute_path(&handles, attributes.root, text, nt_name);
            st != kStatusSuccess) {
            return st;
        }
    }
    if (nt_name.empty()) return kStatusSuccess;
    return nt_object_path_to_win32(nt_name, request.name);
}

/// The status for using @p h as an event that needs @p access.
u32 event_handle_status(SyncManager& sync, HandleTable& handles, Handle h, u32 access) {
    const HandleType type = handles.get_type(h);
    if (type == HandleType::Invalid) return kStatusInvalidHandle;
    if (type != HandleType::Event || sync.is_waitable_timer(h)) return kStatusObjectTypeMismatch;
    const u32 granted = handles.get_access(h);
    if (granted != HandleAccess::All && (granted & access) == 0) return kStatusAccessDenied;
    return kStatusSuccess;
}

/// Run a SyncManager call without leaving its Win32 last error behind.
struct PreserveLastError {
    u32 saved = get_last_error();
    ~PreserveLastError() { set_last_error(saved); }
};

void write_handle(Marshaler& m, GuestAddr out, Handle h) {
    (void)m.write_ptr(out, static_cast<u64>(h));
}

/// NtSetEvent / NtResetEvent / NtPulseEvent (HANDLE, PLONG PreviousState).
template <typename Op>
void change_event(Marshaler& m, SyncManager& sync, HandleTable& handles, Op op) {
    const auto h = static_cast<Handle>(m.arg(0));
    const GuestAddr previous_out = m.arg_ptr(1);
    const u32 status = event_handle_status(sync, handles, h, sync_access::EVENT_MODIFY_STATE);
    if (status != kStatusSuccess) {
        m.set_return(status);
        return;
    }
    bool previous = false;
    bool ok = false;
    {
        PreserveLastError keep;
        ok = op(h, &previous);
    }
    if (!ok) {
        m.set_return(kStatusInvalidHandle);
        return;
    }
    if (previous_out != 0) (void)m.write_u32(previous_out, previous ? 1u : 0u);
    m.set_return(kStatusSuccess);
}

}  // namespace

u32 nt_object_path_to_win32(std::string_view nt_path, std::string& win32_name) {
    win32_name.clear();
    if (nt_path.empty()) return kStatusSuccess;
    if (nt_path.front() != '\\') return kStatusObjectPathSyntaxBad;
    // Walk the object namespace: links (Global, Local, Session, BNOLINKS\N)
    // are followed, a missing directory is STATUS_OBJECT_PATH_NOT_FOUND, an
    // object in the way a type mismatch (object/object_namespace.hpp).
    const std::vector<u16> wide = utf8_to_utf16(std::string(nt_path));
    std::u16string path(wide.begin(), wide.end());
    while (!path.empty() && path.back() == 0) path.pop_back();
    NamespaceLookup found;
    if (const u32 st = namespace_lookup(nullptr, 0, path, /*follow_last=*/false, found);
        st != kStatusSuccess) {
        return st;
    }
    // A directory or link is not an event, mutant, semaphore or section.
    if (found.parent == nullptr || found.node != nullptr) return kStatusObjectTypeMismatch;
    win32_name = namespace_object_key(*found.parent, found.leaf);
    return kStatusSuccess;
}

std::string win32_object_name_to_nt(std::string_view win32_name) {
    if (win32_name.starts_with("Global\\")) {
        return std::string(kGlobalDirectory) + std::string(win32_name.substr(7));
    }
    if (win32_name.starts_with("Local\\")) win32_name.remove_prefix(6);
    return session_directory() + std::string(win32_name);
}

/// What the event exports captured by reference: both outlive the
/// registry, as the lambdas that held them already required.
namespace {
struct NtEventCtx {
    SyncManager& sync;
    HandleTable& handles;
};
}  // namespace

static void ntdll_NtCreateEvent(Marshaler& m, NtEventCtx& c) {
    SyncManager& sync = c.sync;
    HandleTable& handles = c.handles;
    const GuestAddr handle_out = m.arg_ptr(0);
    const u32 access = static_cast<u32>(m.arg(1));
    const GuestAddr oa = m.arg_ptr(2);
    const u32 type = static_cast<u32>(m.arg(3));
    const bool initial = (m.arg(4) & 0xFFu) != 0;
    if (type > 1) {
        m.set_return(kStatusInvalidParameter);
        return;
    }
    ObjectRequest request;
    if (const u32 st = read_event_attributes(m, handles, oa, request); st != kStatusSuccess) {
        m.set_return(st);
        return;
    }
    Handle h = NULL_HANDLE;
    u32 error = 0;
    {
        PreserveLastError keep;
        set_last_error(0);
        h = sync.create_event(/*manual_reset=*/type == 0, initial, request.name, request.inherit,
                              {}, access);
        error = get_last_error();
    }
    if (h == NULL_HANDLE) {
        m.set_return(error == error_codes::ERROR_INVALID_HANDLE  ? kStatusObjectTypeMismatch
                     : error == error_codes::ERROR_ACCESS_DENIED ? kStatusAccessDenied
                                                                 : kStatusNoMemory);
        return;
    }
    u32 status = kStatusSuccess;
    if (error == error_codes::ERROR_ALREADY_EXISTS) {
        if (!request.open_if) {
            PreserveLastError keep;
            (void)sync.close_handle(h);
            m.set_return(kStatusObjectNameCollision);
            return;
        }
        status = kStatusObjectNameExists;
    }
    write_handle(m, handle_out, h);
    m.set_return(status);
}

static void ntdll_NtOpenEvent(Marshaler& m, NtEventCtx& c) {
    SyncManager& sync = c.sync;
    HandleTable& handles = c.handles;
    const GuestAddr handle_out = m.arg_ptr(0);
    const u32 access = static_cast<u32>(m.arg(1));
    ObjectRequest request;
    if (const u32 st = read_event_attributes(m, handles, m.arg_ptr(2), request);
        st != kStatusSuccess) {
        m.set_return(st);
        return;
    }
    if (request.name.empty()) {
        m.set_return(kStatusObjectPathSyntaxBad);
        return;
    }
    Handle h = NULL_HANDLE;
    u32 error = 0;
    {
        PreserveLastError keep;
        h = sync.open_event(access, request.name, request.inherit);
        error = get_last_error();
    }
    if (h == NULL_HANDLE) {
        m.set_return(error == error_codes::ERROR_INVALID_HANDLE  ? kStatusObjectTypeMismatch
                     : error == error_codes::ERROR_ACCESS_DENIED ? kStatusAccessDenied
                                                                 : kStatusObjectNameNotFound);
        return;
    }
    write_handle(m, handle_out, h);
    m.set_return(kStatusSuccess);
}

static void ntdll_NtSetEvent(Marshaler& m, NtEventCtx& c) {
    SyncManager& sync = c.sync;
    HandleTable& handles = c.handles;
    change_event(m, sync, handles,
                 [&sync](Handle h, bool* previous) { return sync.set_event(h, {}, previous); });
}

static void ntdll_NtResetEvent(Marshaler& m, NtEventCtx& c) {
    SyncManager& sync = c.sync;
    HandleTable& handles = c.handles;
    change_event(m, sync, handles,
                 [&sync](Handle h, bool* previous) { return sync.reset_event(h, {}, previous); });
}

static void ntdll_NtPulseEvent(Marshaler& m, NtEventCtx& c) {
    SyncManager& sync = c.sync;
    HandleTable& handles = c.handles;
    change_event(m, sync, handles,
                 [&sync](Handle h, bool* previous) { return sync.pulse_event(h, {}, previous); });
}

static void ntdll_NtClearEvent(Marshaler& m, NtEventCtx& c) {
    SyncManager& sync = c.sync;
    HandleTable& handles = c.handles;
    const auto h = static_cast<Handle>(m.arg(0));
    const u32 status = event_handle_status(sync, handles, h, sync_access::EVENT_MODIFY_STATE);
    if (status != kStatusSuccess) {
        m.set_return(status);
        return;
    }
    PreserveLastError keep;
    m.set_return(sync.reset_event(h) ? kStatusSuccess : kStatusInvalidHandle);
}

static void ntdll_NtQueryEvent(Marshaler& m, NtEventCtx& c) {
    SyncManager& sync = c.sync;
    HandleTable& handles = c.handles;
    const auto h = static_cast<Handle>(m.arg(0));
    const u32 info_class = static_cast<u32>(m.arg(1));
    const GuestAddr info = m.arg_ptr(2);
    const u32 length = static_cast<u32>(m.arg(3));
    const GuestAddr return_length = m.arg_ptr(4);
    if (info_class != 0) {
        m.set_return(kStatusInvalidInfoClass);
        return;
    }
    if (length != 8) {
        m.set_return(kStatusInfoLengthMismatch);
        return;
    }
    const u32 status = event_handle_status(sync, handles, h, kEventQueryState);
    if (status != kStatusSuccess) {
        m.set_return(status);
        return;
    }
    bool manual_reset = false;
    bool signaled = false;
    if (!sync.query_event(h, manual_reset, signaled)) {
        m.set_return(kStatusObjectTypeMismatch);
        return;
    }
    (void)m.write_u32(info, manual_reset ? 0u : 1u);
    (void)m.write_u32(info + 4, signaled ? 1u : 0u);
    if (return_length != 0) (void)m.write_u32(return_length, 8);
    m.set_return(kStatusSuccess);
}

// ---------------------------------------------------------------------------
// Mutants and semaphores: the same OBJECT_ATTRIBUTES / namespace rules as
// events (nt_namespace_probe "mutant in dir", "semaphore in dir", "mutant
// over event"); Learn ZwCreateMutant-style prototypes (NtCreateMutant,
// NtOpenMutant, NtReleaseMutant, NtCreateSemaphore, NtOpenSemaphore,
// NtReleaseSemaphore).
// ---------------------------------------------------------------------------

namespace {

constexpr u32 kStatusMutantNotOwned = 0xC0000046u;
constexpr u32 kStatusSemaphoreLimitExceeded = 0xC0000047u;
constexpr u32 kSemaphoreModifyState = 0x00000002u;

/// The NTSTATUS for a failed SyncManager create / open (Win32 error).
u32 sync_failure(u32 error, bool open) {
    if (error == error_codes::ERROR_INVALID_HANDLE) return kStatusObjectTypeMismatch;
    if (error == error_codes::ERROR_ACCESS_DENIED) return kStatusAccessDenied;
    if (error == error_codes::ERROR_PATH_NOT_FOUND) return kStatusObjectPathNotFound;
    return open ? kStatusObjectNameNotFound : kStatusNoMemory;
}

/// Finish a create: collision rules for a name that already exists.
void finish_create(Marshaler& m, SyncManager& sync, const ObjectRequest& request,
                   GuestAddr out, Handle h, u32 error) {
    if (h == NULL_HANDLE) {
        m.set_return(sync_failure(error, false));
        return;
    }
    u32 status = kStatusSuccess;
    if (!request.name.empty() && error == error_codes::ERROR_ALREADY_EXISTS) {
        if (!request.open_if) {
            PreserveLastError keep;
            (void)sync.close_handle(h);
            m.set_return(kStatusObjectNameCollision);
            return;
        }
        status = kStatusObjectNameExists;
    }
    write_handle(m, out, h);
    m.set_return(status);
}

u32 typed_handle_status(HandleTable& handles, Handle h, HandleType want, u32 access) {
    const HandleType type = handles.get_type(h);
    if (type == HandleType::Invalid) return kStatusInvalidHandle;
    if (type != want) return kStatusObjectTypeMismatch;
    const u32 granted = handles.get_access(h);
    if (access != 0 && granted != HandleAccess::All && (granted & access) != access) {
        return kStatusAccessDenied;
    }
    return kStatusSuccess;
}

}  // namespace

// NTSTATUS NtCreateMutant(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES,
//                         BOOLEAN InitialOwner)
static void ntdll_NtCreateMutant(Marshaler& m, NtEventCtx& c) {
    const GuestAddr out = m.arg_ptr(0);
    const u32 access = static_cast<u32>(m.arg(1));
    const bool owner = (m.arg(3) & 0xFFu) != 0;
    ObjectRequest request;
    if (const u32 st = read_event_attributes(m, c.handles, m.arg_ptr(2), request);
        st != kStatusSuccess) {
        m.set_return(st);
        return;
    }
    Handle h = NULL_HANDLE;
    u32 error = 0;
    {
        PreserveLastError keep;
        set_last_error(0);
        h = c.sync.create_mutex(owner, request.name, request.inherit, access, {});
        error = get_last_error();
    }
    finish_create(m, c.sync, request, out, h, error);
}

// NTSTATUS NtOpenMutant(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES)
static void ntdll_NtOpenMutant(Marshaler& m, NtEventCtx& c) {
    const GuestAddr out = m.arg_ptr(0);
    const u32 access = static_cast<u32>(m.arg(1));
    ObjectRequest request;
    if (const u32 st = read_event_attributes(m, c.handles, m.arg_ptr(2), request);
        st != kStatusSuccess) {
        m.set_return(st);
        return;
    }
    if (request.name.empty()) {
        m.set_return(kStatusObjectPathSyntaxBad);
        return;
    }
    Handle h = NULL_HANDLE;
    u32 error = 0;
    {
        PreserveLastError keep;
        h = c.sync.open_mutex(request.name, access, request.inherit);
        error = get_last_error();
    }
    if (h == NULL_HANDLE) {
        m.set_return(sync_failure(error, true));
        return;
    }
    write_handle(m, out, h);
    m.set_return(kStatusSuccess);
}

// NTSTATUS NtReleaseMutant(HANDLE, PLONG PreviousCount)
static void ntdll_NtReleaseMutant(Marshaler& m, NtEventCtx& c) {
    const auto h = static_cast<Handle>(m.arg(0));
    const GuestAddr previous_out = m.arg_ptr(1);
    if (const u32 st = typed_handle_status(c.handles, h, HandleType::Mutex, 0); st != kStatusSuccess) {
        m.set_return(st);
        return;
    }
    i32 previous = 0;
    bool ok = false;
    {
        PreserveLastError keep;
        ok = c.sync.release_mutex(h, &previous);
    }
    if (!ok) {
        m.set_return(kStatusMutantNotOwned);
        return;
    }
    if (previous_out != 0) (void)m.write_u32(previous_out, static_cast<u32>(previous));
    m.set_return(kStatusSuccess);
}

// NTSTATUS NtCreateSemaphore(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES,
//                            LONG InitialCount, LONG MaximumCount)
static void ntdll_NtCreateSemaphore(Marshaler& m, NtEventCtx& c) {
    const GuestAddr out = m.arg_ptr(0);
    const u32 access = static_cast<u32>(m.arg(1));
    const auto initial = static_cast<i32>(static_cast<u32>(m.arg(3)));
    const auto maximum = static_cast<i32>(static_cast<u32>(m.arg(4)));
    if (maximum <= 0 || initial < 0 || initial > maximum) {
        m.set_return(kStatusInvalidParameter);
        return;
    }
    ObjectRequest request;
    if (const u32 st = read_event_attributes(m, c.handles, m.arg_ptr(2), request);
        st != kStatusSuccess) {
        m.set_return(st);
        return;
    }
    Handle h = NULL_HANDLE;
    u32 error = 0;
    {
        PreserveLastError keep;
        set_last_error(0);
        h = c.sync.create_semaphore(initial, maximum, request.name, request.inherit, access);
        error = get_last_error();
    }
    finish_create(m, c.sync, request, out, h, error);
}

// NTSTATUS NtOpenSemaphore(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES)
static void ntdll_NtOpenSemaphore(Marshaler& m, NtEventCtx& c) {
    const GuestAddr out = m.arg_ptr(0);
    const u32 access = static_cast<u32>(m.arg(1));
    ObjectRequest request;
    if (const u32 st = read_event_attributes(m, c.handles, m.arg_ptr(2), request);
        st != kStatusSuccess) {
        m.set_return(st);
        return;
    }
    if (request.name.empty()) {
        m.set_return(kStatusObjectPathSyntaxBad);
        return;
    }
    Handle h = NULL_HANDLE;
    u32 error = 0;
    {
        PreserveLastError keep;
        h = c.sync.open_semaphore(request.name, access, request.inherit);
        error = get_last_error();
    }
    if (h == NULL_HANDLE) {
        m.set_return(sync_failure(error, true));
        return;
    }
    write_handle(m, out, h);
    m.set_return(kStatusSuccess);
}

// NTSTATUS NtReleaseSemaphore(HANDLE, LONG ReleaseCount, PLONG PreviousCount)
static void ntdll_NtReleaseSemaphore(Marshaler& m, NtEventCtx& c) {
    const auto h = static_cast<Handle>(m.arg(0));
    const auto count = static_cast<i32>(static_cast<u32>(m.arg(1)));
    const GuestAddr previous_out = m.arg_ptr(2);
    if (const u32 st = typed_handle_status(c.handles, h, HandleType::Semaphore, kSemaphoreModifyState);
        st != kStatusSuccess) {
        m.set_return(st);
        return;
    }
    if (count <= 0) {
        m.set_return(kStatusInvalidParameter);
        return;
    }
    i32 previous = 0;
    bool ok = false;
    {
        PreserveLastError keep;
        ok = c.sync.release_semaphore(h, count, &previous);
    }
    if (!ok) {
        m.set_return(kStatusSemaphoreLimitExceeded);
        return;
    }
    if (previous_out != 0) (void)m.write_u32(previous_out, static_cast<u32>(previous));
    m.set_return(kStatusSuccess);
}

namespace {
constexpr ExportRow<NtEventCtx> kNtMutantSemaphoreExports[] = {
    row<NtEventCtx, ntdll_NtCreateMutant>("NtCreateMutant", 0, 16),
    row<NtEventCtx, ntdll_NtOpenMutant>("NtOpenMutant", 0, 12),
    row<NtEventCtx, ntdll_NtReleaseMutant>("NtReleaseMutant", 0, 8),
    row<NtEventCtx, ntdll_NtCreateSemaphore>("NtCreateSemaphore", 0, 20),
    row<NtEventCtx, ntdll_NtOpenSemaphore>("NtOpenSemaphore", 0, 12),
    row<NtEventCtx, ntdll_NtReleaseSemaphore>("NtReleaseSemaphore", 0, 12),
};
}  // namespace

namespace {
constexpr ExportRow<NtEventCtx> kNtEventExports[] = {
    // NTSTATUS NtCreateEvent(PHANDLE EventHandle, ACCESS_MASK DesiredAccess,
    //     POBJECT_ATTRIBUTES, EVENT_TYPE EventType, BOOLEAN InitialState)
    row<NtEventCtx, ntdll_NtCreateEvent>("NtCreateEvent", 0, 20),
    // NTSTATUS NtOpenEvent(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES)
    row<NtEventCtx, ntdll_NtOpenEvent>("NtOpenEvent", 0, 12),
    row<NtEventCtx, ntdll_NtSetEvent>("NtSetEvent", 0, 8),
    row<NtEventCtx, ntdll_NtResetEvent>("NtResetEvent", 0, 8),
    row<NtEventCtx, ntdll_NtPulseEvent>("NtPulseEvent", 0, 8),
    // NTSTATUS NtClearEvent(HANDLE): NtResetEvent without PreviousState.
    row<NtEventCtx, ntdll_NtClearEvent>("NtClearEvent", 0, 4),
    // NTSTATUS NtQueryEvent(HANDLE, EVENT_INFORMATION_CLASS, PVOID, ULONG,
    //     PULONG ReturnLength): EventBasicInformation {EVENT_TYPE; LONG}.
    row<NtEventCtx, ntdll_NtQueryEvent>("NtQueryEvent", 0, 20),
};
}  // namespace

DllExports make_nt_event_exports(SyncManager& sync, HandleTable& handles) {
    DllExports exports;

    auto ctx = std::make_shared<NtEventCtx>(NtEventCtx{sync, handles});
    append_rows(exports, kNtEventExports, ctx);
    append_rows(exports, kNtMutantSemaphoreExports, ctx);

    return exports;
}

}  // namespace vitreo::winapi::ntdll
