// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/system/setupapi/setupapi.hpp"

#include "winapi/system/setupapi/cfgmgr32_internal.hpp"

#include "winapi/core/export_table.hpp"

#include "winapi/common/device_change_hub.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <unordered_map>

namespace vitreo::winapi::inline setupapi {

using namespace setupapi_internal;

namespace {
// cfgmgr32.h (Windows SDK 10.0.26100.0).
constexpr u32 CM_NOTIFY_FILTER_FLAG_ALL_INTERFACE_CLASSES = 0x00000001;
constexpr u32 CM_NOTIFY_FILTER_FLAG_ALL_DEVICE_INSTANCES = 0x00000002;
constexpr u32 CM_NOTIFY_FILTER_TYPE_DEVICEINTERFACE = 0;
constexpr u32 CM_NOTIFY_FILTER_TYPE_DEVICEHANDLE = 1;
constexpr u32 CM_NOTIFY_FILTER_TYPE_DEVICEINSTANCE = 2;
constexpr u32 CM_NOTIFY_ACTION_DEVICEINTERFACEARRIVAL = 0;
constexpr u32 CM_NOTIFY_ACTION_DEVICEINTERFACEREMOVAL = 1;
constexpr u32 CM_NOTIFY_ACTION_DEVICEINSTANCEENUMERATED = 7;
constexpr u32 CM_NOTIFY_ACTION_DEVICEINSTANCESTARTED = 8;
constexpr u32 CM_NOTIFY_ACTION_DEVICEINSTANCEREMOVED = 9;
// CM_NOTIFY_FILTER: cbSize, Flags, FilterType, Reserved, then the union
// (ClassGuid | hTarget | WCHAR InstanceId[MAX_DEVICE_ID_LEN]).
constexpr usize FILTER_FLAGS_OFFSET = 4;
constexpr usize FILTER_TYPE_OFFSET = 8;
constexpr usize FILTER_UNION_OFFSET = 16;
constexpr usize MAX_DEVICE_ID_LEN = 200;
// CM_NOTIFY_EVENT_DATA: FilterType, Reserved, then the union at 8; the
// largest fixed member (DeviceHandle) makes sizeof 36, the least a callback
// is given (_Pre_satisfies_(EventDataSize >= sizeof(CM_NOTIFY_EVENT_DATA))).
constexpr usize EVENT_UNION_OFFSET = 8;
constexpr usize EVENT_DATA_MIN_SIZE = 36;

struct CmRegistration {
    u32 type{};
    u32 flags{};
    Guid class_guid{};
    std::string instance_id;
    GuestAddr callback{};
    u64 context{};
    u32 in_flight{0};   ///< Callbacks running or about to run.
};
struct CmNotifyState {
    std::mutex mutex;
    std::condition_variable idle;
    u32 next{1};
    std::unordered_map<u32, std::shared_ptr<CmRegistration>> handles;
    std::shared_ptr<DeviceChangeHub> hub;
    u64 subscription{0};
    ~CmNotifyState() {
        if (hub && subscription != 0) hub->unsubscribe(subscription);
    }
};

/// CM_NOTIFY_EVENT_DATA carrying @p text (UTF-16, NUL-terminated) at
/// @p text_offset, with @p guid in front of it for a device interface.
std::vector<u8> cm_event_data(u32 filter_type, const Guid* guid, std::string_view text) {
    const usize text_offset = EVENT_UNION_OFFSET + (guid ? guid->size() : 0);
    std::vector<u8> bytes(std::max(EVENT_DATA_MIN_SIZE, text_offset + (text.size() + 1) * 2), 0);
    bytes[0] = static_cast<u8>(filter_type);
    if (guid) std::copy(guid->begin(), guid->end(), bytes.begin() + EVENT_UNION_OFFSET);
    // Device instance IDs and interface paths are ASCII.
    for (usize i = 0; i < text.size(); ++i) bytes[text_offset + i * 2] = static_cast<u8>(text[i]);
    return bytes;
}

/// Calls every registration that matches @p events, one callback at a time.
void cm_deliver(const std::shared_ptr<CmNotifyState>& state, GuestMemory& memory,
                const std::vector<DeviceInterfaceEvent>& events) {
    struct Call {
        u32 handle;
        std::shared_ptr<CmRegistration> registration;
        u32 action;
        std::vector<u8> data;
    };
    std::vector<Call> calls;
    {
        std::lock_guard lock(state->mutex);
        for (const auto& event : events) {
            for (const auto& [handle, reg] : state->handles) {
                if (reg->type == CM_NOTIFY_FILTER_TYPE_DEVICEINTERFACE) {
                    if (!(reg->flags & CM_NOTIFY_FILTER_FLAG_ALL_INTERFACE_CLASSES) &&
                        reg->class_guid != event.class_guid) continue;
                    calls.push_back({handle, reg,
                        event.arrival ? CM_NOTIFY_ACTION_DEVICEINTERFACEARRIVAL
                                      : CM_NOTIFY_ACTION_DEVICEINTERFACEREMOVAL,
                        cm_event_data(reg->type, &event.class_guid,
                                      interface_path(event.instance_id, event.class_guid, false))});
                } else if (reg->type == CM_NOTIFY_FILTER_TYPE_DEVICEINSTANCE) {
                    if (!(reg->flags & CM_NOTIFY_FILTER_FLAG_ALL_DEVICE_INSTANCES) &&
                        !ascii_iequals(reg->instance_id, event.instance_id)) continue;
                    const auto data = cm_event_data(reg->type, nullptr, event.instance_id);
                    if (event.arrival) {
                        calls.push_back({handle, reg, CM_NOTIFY_ACTION_DEVICEINSTANCEENUMERATED, data});
                        calls.push_back({handle, reg, CM_NOTIFY_ACTION_DEVICEINSTANCESTARTED, data});
                    } else {
                        calls.push_back({handle, reg, CM_NOTIFY_ACTION_DEVICEINSTANCEREMOVED, data});
                    }
                }
            }
        }
    }
    for (const auto& call : calls) {
        {
            std::lock_guard lock(state->mutex);
            const auto found = state->handles.find(call.handle);
            if (found == state->handles.end() || found->second != call.registration) continue;
            ++call.registration->in_flight;
        }
        // The event data lives only for the duration of the callback.
        const GuestAddr block = state->hub->alloc(call.data.size());
        if (block != 0 && memory.write_bytes(block, call.data.data(), call.data.size()).is_ok()) {
            (void)state->hub->call_guest(call.registration->callback,
                {call.handle, call.registration->context, call.action, block,
                 call.data.size()});
        }
        state->hub->free(block);
        {
            std::lock_guard lock(state->mutex);
            --call.registration->in_flight;
        }
        state->idle.notify_all();
    }
}

/// CONFIGRET CM_Register_Notification(PCM_NOTIFY_FILTER, PVOID pContext,
///                                    PCM_NOTIFY_CALLBACK, PHCMNOTIFICATION)
void cm_register_notification(Marshaler& m, const std::shared_ptr<CmNotifyState>& state) {
    const GuestAddr filter = m.arg_ptr(0);
    const u64 context = m.arg(1);
    const GuestAddr callback = m.arg_ptr(2);
    const GuestAddr out = m.arg_ptr(3);
    if (filter == 0 || callback == 0 || out == 0) {
        m.set_return(CR_INVALID_POINTER);
        return;
    }
    const auto cb_size = m.read_u32(filter);
    if (cb_size.is_err() || cb_size.value() < FILTER_UNION_OFFSET) {
        m.set_return(CR_INVALID_DATA);
        return;
    }
    auto registration = std::make_shared<CmRegistration>();
    registration->flags = m.read_u32(filter + FILTER_FLAGS_OFFSET).value_or(0);
    registration->type = m.read_u32(filter + FILTER_TYPE_OFFSET).value_or(0);
    registration->callback = callback;
    registration->context = context;
    if (registration->type == CM_NOTIFY_FILTER_TYPE_DEVICEINTERFACE) {
        (void)m.memory().read_bytes(filter + FILTER_UNION_OFFSET,
                                    registration->class_guid.data(),
                                    registration->class_guid.size());
    } else if (registration->type == CM_NOTIFY_FILTER_TYPE_DEVICEINSTANCE) {
        for (usize i = 0; i < MAX_DEVICE_ID_LEN; ++i) {
            const u16 unit = m.memory().read_u16(filter + FILTER_UNION_OFFSET + i * 2).value_or(0);
            if (unit == 0) break;
            registration->instance_id.push_back(static_cast<char>(unit));
        }
    } else if (registration->type == CM_NOTIFY_FILTER_TYPE_DEVICEHANDLE) {
        // Registered, but never notified: the device behind hTarget is not
        // tracked, so its query-remove/remove events cannot be raised.
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true)) {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED cfgmgr32!CM_Register_Notification: "
                                 "CM_NOTIFY_FILTER_TYPE_DEVICEHANDLE gets no events\n");
        }
    }
    u32 handle = 0;
    {
        std::lock_guard lock(state->mutex);
        handle = state->next++;
        state->handles.emplace(handle, registration);
        if (state->hub && state->subscription == 0) {
            state->subscription = state->hub->subscribe(
                [weak = std::weak_ptr<CmNotifyState>(state), memory = &m.memory()](
                    const std::vector<DeviceInterfaceEvent>& events) {
                    if (const auto live = weak.lock()) cm_deliver(live, *memory, events);
                });
        }
    }
    if (m.write_ptr(out, handle).is_err()) {
        std::lock_guard lock(state->mutex);
        state->handles.erase(handle);
        m.set_return(CR_FAILURE);
        return;
    }
    m.set_return(CR_SUCCESS);
}

// Export handlers. The tables below bind them to the state the old lambdas
// captured by value, owned by the entries (append_rows shared_ptr).
using CfgmgrExportsCtx = const CfgPtr;
using CmNotifyExportsCtx = const std::shared_ptr<CmNotifyState>;

template <bool Wide>
void cfgmgr32_CM_Locate_DevNode(Marshaler& m, CfgmgrExportsCtx& state) {
    cm_locate_devnode(m, state, Wide);
}
template <bool Wide>
void cfgmgr32_CM_Get_Device_ID(Marshaler& m) {
    cm_get_device_id(m, Wide);
}
template <Relation R>
void cfgmgr32_CM_Get_Relative(Marshaler& m, CfgmgrExportsCtx& state) {
    cm_get_relative(m, state, R);
}
void cfgmgr32_CM_Get_DevNode_Status(Marshaler& m, CfgmgrExportsCtx& state) {
    cm_get_devnode_status(m, state);
}
template <bool Wide>
void cfgmgr32_CM_Get_DevNode_Registry_Property(Marshaler& m, CfgmgrExportsCtx& state) {
    cm_get_registry_property(m, state, Wide);
}
void cfgmgr32_CM_Get_DevNode_PropertyW(Marshaler& m, CfgmgrExportsCtx& state) {
    cm_get_devnode_property(m, state);
}
void cfgmgr32_CM_Open_DevNode_Key(Marshaler& m, CfgmgrExportsCtx& state) {
    cm_open_devnode_key(m, state);
}
template <bool Wide>
void cfgmgr32_CM_Get_Device_ID_List_Size(Marshaler& m, CfgmgrExportsCtx& state) {
    cm_get_device_id_list_size(m, state, Wide);
}
template <bool Wide>
void cfgmgr32_CM_Get_Device_ID_List(Marshaler& m, CfgmgrExportsCtx& state) {
    cm_get_device_id_list(m, state, Wide);
}
template <bool Wide>
void cfgmgr32_CM_Get_Device_Interface_List_Size(Marshaler& m, CfgmgrExportsCtx& state) {
    cm_get_interface_list_size(m, state, Wide);
}
template <bool Wide>
void cfgmgr32_CM_Get_Device_Interface_List(Marshaler& m, CfgmgrExportsCtx& state) {
    cm_get_interface_list(m, state, Wide);
}
template <bool Disable>
void cfgmgr32_CM_Change_DevNode(Marshaler& m, CfgmgrExportsCtx& state) {
    cm_change_devnode(m, state, Disable);
}

// DWORD CM_MapCrToWin32Err(CONFIGRET CmReturnCode, DWORD DefaultErr).
// The whole table, measured (tools/oracle_probe/cm_map_cr_probe.expected,
// x86 == x64): every CONFIGRET not listed returns DefaultErr, and the last
// error is never touched.
void cfgmgr32_CM_MapCrToWin32Err(Marshaler& m) {
        struct Row { u32 cr; u32 win32; };
        static constexpr Row kMap[] = {
            {0x00, 0x000}, {0x02, 0x008}, {0x03, 0x6F8}, {0x04, 0x3EC},
            {0x05, 0x00D}, {0x0D, 0x490}, {0x10, 0x0B7}, {0x1A, 0x07A},
            {0x1C, 0x006}, {0x1D, 0x3F7}, {0x1E, 0x00D}, {0x25, 0x490},
            {0x2E, 0x002}, {0x2F, 0x00D}, {0x30, 0x426}, {0x31, 0x426},
            {0x32, 0x426}, {0x33, 0x005}, {0x34, 0x078}, {0x35, 0x00D},
            {0x37, 0x490}, {0x38, 0x00D},
        };
        const u32 cr = m.arg32(0);
        u32 result = m.arg32(1);
        for (const Row& row : kMap) {
            if (row.cr == cr) { result = row.win32; break; }
        }
        m.set_return(result);
}

// https://learn.microsoft.com/en-us/windows/win32/api/cfgmgr32/nf-cfgmgr32-cm_register_notification
void cfgmgr32_CM_Register_Notification(Marshaler& m, CmNotifyExportsCtx& notify) {
    cm_register_notification(m, notify);
}
void cfgmgr32_CM_Unregister_Notification(Marshaler& m, CmNotifyExportsCtx& notify) {
            const u32 handle = static_cast<u32>(m.arg(0));
            std::unique_lock lock(notify->mutex);
            const auto found = notify->handles.find(handle);
            if (found == notify->handles.end()) {
                m.set_return(CR_INVALID_DATA);
                return;
            }
            const auto registration = found->second;
            notify->handles.erase(found);
            // Learn: the handle is closed once its callbacks have returned.
            // A callback that unregisters its own handle would wait for
            // itself (Learn forbids the call there); it is not made to wait.
            const bool in_callback = notify->hub && notify->hub->is_callback_thread(
                ThreadManager::get_current_thread_id_static());
            if (!in_callback) {
                notify->idle.wait(lock, [&] { return registration->in_flight == 0; });
            }
            m.set_return(CR_SUCCESS);
}

// Interface properties are not modelled; no interface has any.
void cfgmgr32_CM_Get_Device_Interface_PropertyW(Marshaler& m) {
            for (usize i = 0; i < 6; ++i) (void)m.arg(i);
            m.set_return(CR_NO_SUCH_VALUE);
}

// x86 stdcall byte counts: cfgmgr32.lib decorations (_Name@N).
constexpr ExportRow<CfgmgrExportsCtx> kCfgmgrExports[] = {
    row<CfgmgrExportsCtx, cfgmgr32_CM_Locate_DevNode<false>>("CM_Locate_DevNodeA", 0, 12),
    row<CfgmgrExportsCtx, cfgmgr32_CM_Locate_DevNode<true>>("CM_Locate_DevNodeW", 0, 12),
    row<CfgmgrExportsCtx, cfgmgr32_CM_Get_Device_ID<false>>("CM_Get_Device_IDA", 0, 16),
    row<CfgmgrExportsCtx, cfgmgr32_CM_Get_Device_ID<true>>("CM_Get_Device_IDW", 0, 16),
    row<CfgmgrExportsCtx, cm_get_device_id_size>("CM_Get_Device_ID_Size", 0, 12),
    row<CfgmgrExportsCtx, cfgmgr32_CM_Get_Relative<Relation::Parent>>("CM_Get_Parent", 0, 12),
    row<CfgmgrExportsCtx, cfgmgr32_CM_Get_Relative<Relation::Child>>("CM_Get_Child", 0, 12),
    row<CfgmgrExportsCtx, cfgmgr32_CM_Get_Relative<Relation::Sibling>>("CM_Get_Sibling", 0, 12),
    row<CfgmgrExportsCtx, cfgmgr32_CM_Get_DevNode_Status>("CM_Get_DevNode_Status", 0, 16),
    row<CfgmgrExportsCtx, cfgmgr32_CM_Get_DevNode_Registry_Property<false>>("CM_Get_DevNode_Registry_PropertyA", 0, 24),
    row<CfgmgrExportsCtx, cfgmgr32_CM_Get_DevNode_Registry_Property<true>>("CM_Get_DevNode_Registry_PropertyW", 0, 24),
    row<CfgmgrExportsCtx, cfgmgr32_CM_Get_DevNode_PropertyW>("CM_Get_DevNode_PropertyW", 0, 24),
    row<CfgmgrExportsCtx, cfgmgr32_CM_Open_DevNode_Key>("CM_Open_DevNode_Key", 0, 24),
    row<CfgmgrExportsCtx, cfgmgr32_CM_Get_Device_ID_List_Size<false>>("CM_Get_Device_ID_List_SizeA", 0, 12),
    row<CfgmgrExportsCtx, cfgmgr32_CM_Get_Device_ID_List_Size<true>>("CM_Get_Device_ID_List_SizeW", 0, 12),
    row<CfgmgrExportsCtx, cfgmgr32_CM_Get_Device_ID_List<false>>("CM_Get_Device_ID_ListA", 0, 16),
    row<CfgmgrExportsCtx, cfgmgr32_CM_Get_Device_ID_List<true>>("CM_Get_Device_ID_ListW", 0, 16),
    row<CfgmgrExportsCtx, cfgmgr32_CM_Get_Device_Interface_List_Size<false>>("CM_Get_Device_Interface_List_SizeA", 0, 16),
    row<CfgmgrExportsCtx, cfgmgr32_CM_Get_Device_Interface_List_Size<true>>("CM_Get_Device_Interface_List_SizeW", 0, 16),
    row<CfgmgrExportsCtx, cfgmgr32_CM_Get_Device_Interface_List<false>>("CM_Get_Device_Interface_ListA", 0, 20),
    row<CfgmgrExportsCtx, cfgmgr32_CM_Get_Device_Interface_List<true>>("CM_Get_Device_Interface_ListW", 0, 20),
    row<CfgmgrExportsCtx, cfgmgr32_CM_Change_DevNode<true>>("CM_Disable_DevNode", 0, 8),
    row<CfgmgrExportsCtx, cfgmgr32_CM_Change_DevNode<false>>("CM_Enable_DevNode", 0, 8),
    row<CfgmgrExportsCtx, cfgmgr32_CM_MapCrToWin32Err>("CM_MapCrToWin32Err", 0, 8),
};

constexpr ExportRow<CmNotifyExportsCtx> kCmNotifyExports[] = {
    row<CmNotifyExportsCtx, cfgmgr32_CM_Register_Notification>("CM_Register_Notification", 0, 16),
    row<CmNotifyExportsCtx, cfgmgr32_CM_Unregister_Notification>("CM_Unregister_Notification", 0, 4),
    row<CmNotifyExportsCtx, cfgmgr32_CM_Get_Device_Interface_PropertyW>("CM_Get_Device_Interface_PropertyW", 0, 24),
};
} // namespace

DllExports create_cfgmgr32_thunks(
    std::function<std::string()> display_name_provider,
    RegistryThunks* registry,
    const GuestElevationState* elevation,std::shared_ptr<GamepadHidCatalog> gamepads,
    std::shared_ptr<DeviceChangeHub> device_events) {
    auto state = std::make_shared<CfgmgrState>();
    state->display_name_provider = default_display_name_provider(std::move(display_name_provider));
    state->registry = registry;
    state->elevation = elevation;
    state->gamepads=std::move(gamepads);

    DllExports exports;
    append_rows(exports, kCfgmgrExports, std::make_shared<CfgPtr>(state));

    auto notify = std::make_shared<CmNotifyState>();
    notify->hub = std::move(device_events);

    append_rows(exports, kCmNotifyExports,
                std::make_shared<std::shared_ptr<CmNotifyState>>(notify));

    return exports;
}

} // namespace vitreo::winapi::setupapi
