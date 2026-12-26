// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/system/setupapi/setupapi.hpp"

#include "capsule/vfs/vfs.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/system/setupapi/setupapi_internal.hpp"

#include <algorithm>
#include <iterator>
#include <optional>
#include <string>

namespace vitreo::winapi::inline setupapi {

using namespace setupapi_internal;

namespace {

/// The CM_* names setupapi.dll itself exports (forwarders to cfgmgr32;
/// setupapi.dll 10.0.26100 export table, identical x86/x64). Other CM_*
/// names -- CM_Get_DevNode_PropertyW, CM_MapCrToWin32Err,
/// CM_[Un]Register_Notification, CM_Get_Device_Interface_PropertyW -- exist
/// only in cfgmgr32.dll, so GetProcAddress on setupapi must not find them.
constexpr const char* kSetupapiCmForwards[] = {
    "CM_Disable_DevNode", "CM_Enable_DevNode", "CM_Get_Child",
    "CM_Get_DevNode_Registry_PropertyA", "CM_Get_DevNode_Registry_PropertyW",
    "CM_Get_DevNode_Status", "CM_Get_Device_IDA", "CM_Get_Device_IDW",
    "CM_Get_Device_ID_ListA", "CM_Get_Device_ID_ListW",
    "CM_Get_Device_ID_List_SizeA", "CM_Get_Device_ID_List_SizeW",
    "CM_Get_Device_ID_Size", "CM_Get_Device_Interface_ListA",
    "CM_Get_Device_Interface_ListW", "CM_Get_Device_Interface_List_SizeA",
    "CM_Get_Device_Interface_List_SizeW", "CM_Get_Parent", "CM_Get_Sibling",
    "CM_Locate_DevNodeA", "CM_Locate_DevNodeW", "CM_Open_DevNode_Key",
};

/// What every setupapi export handler shares: the state the old lambdas
/// captured by value. Owned by the entries (append_rows shared_ptr overload).
struct SetupapiCtx {
    StatePtr state;
};

/// An export whose implementation takes only the state.
template <void (*Fn)(Marshaler&, const StatePtr&)>
void setupapi_with_state(Marshaler& m, SetupapiCtx& c) {
    Fn(m, c.state);
}

template <bool Wide, bool Ex>
void setupapi_SetupDiGetClassDevs(Marshaler& m, SetupapiCtx& c) {
    get_class_devs(m, c.state, Wide, Ex);
}

template <bool Wide>
void setupapi_SetupDiGetDeviceInterfaceDetail(Marshaler& m, SetupapiCtx& c) {
    get_device_interface_detail(m, c.state, Wide);
}

/// create_device_info_list(m, state, ex, wide): the arguments in that order.
template <bool Ex, bool Wide>
void setupapi_SetupDiCreateDeviceInfoList(Marshaler& m, SetupapiCtx& c) {
    create_device_info_list(m, c.state, Ex, Wide);
}

template <bool Wide>
void setupapi_SetupDiOpenDeviceInfo(Marshaler& m, SetupapiCtx& c) {
    open_device_info(m, c.state, Wide);
}

template <bool Wide>
void setupapi_SetupDiOpenDeviceInterface(Marshaler& m, SetupapiCtx& c) {
    open_device_interface(m, c.state, Wide);
}

template <bool Wide>
void setupapi_SetupDiGetDeviceRegistryProperty(Marshaler& m, SetupapiCtx& c) {
    get_registry_property(m, c.state, Wide);
}

template <bool Wide>
void setupapi_SetupDiGetDeviceInstanceId(Marshaler& m, SetupapiCtx& c) {
    get_instance_id(m, c.state, Wide);
}

template <bool Wide>
void setupapi_SetupDiEnumDriverInfo(Marshaler& m, SetupapiCtx& c) {
    enum_driver_info(m, c.state, Wide);
}

template <bool Wide, bool Ex>
void setupapi_SetupDiClassGuidsFromName(Marshaler& m) {
    class_guids_from_name(m, Wide, Ex);
}

template <bool Wide, bool Ex>
void setupapi_SetupDiClassNameFromGuid(Marshaler& m) {
    class_name_from_guid(m, Wide, Ex);
}

template <bool wide>
void setupapi_SetupDecompressOrCopyFile(Marshaler& m, SetupapiCtx& c) {
    const StatePtr& state = c.state;
    // DWORD SetupDecompressOrCopyFile(PCSTR/PCWSTR, PCSTR/PCWSTR, PUINT)
    // https://learn.microsoft.com/en-us/windows/win32/api/setupapi/nf-setupapi-setupdecompressorcopyfilea
    const auto source = wide ? m.read_wide_string(m.arg_ptr(0))
                             : m.read_ansi_string(m.arg_ptr(0));
    const auto target = wide ? m.read_wide_string(m.arg_ptr(1))
                             : m.read_ansi_string(m.arg_ptr(1));
    const GuestAddr type_ptr = m.arg_ptr(2);
    if (state->vfs == nullptr || source.is_err() || target.is_err()) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(error_codes::ERROR_INVALID_PARAMETER);
        return;
    }
    u32 compression = 0;
    const u32* type = nullptr;
    if (type_ptr != 0) {
        const auto read = m.read_u32(type_ptr);
        if (read.is_err()) {
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            m.set_return(error_codes::ERROR_INVALID_PARAMETER);
            return;
        }
        compression = read.value();
        type = &compression;
    }
    const u32 result = setup_decompress_or_copy_file(
        *state->vfs, source.value(), target.value(), type);
    set_last_error(result);
    m.set_return(result);
}

std::optional<std::string> read_optional_path(Marshaler& m, GuestAddr ptr, bool wide) {
    if (ptr == 0) return std::string{};
    auto value = wide ? m.read_wide_string(ptr) : m.read_ansi_string(ptr);
    if (value.is_err()) return std::nullopt;
    return value.value();
}

template <bool wide, bool is_ex>
void setupapi_SetupInstallFile(Marshaler& m, SetupapiCtx& c) {
    const StatePtr& state = c.state;
    // BOOL SetupInstallFile(HINF, PINFCONTEXT, PCSTR/PCWSTR,
    //     PCSTR/PCWSTR, PCSTR/PCWSTR, DWORD, PSP_FILE_CALLBACK, PVOID)
    // https://learn.microsoft.com/en-us/windows/win32/api/setupapi/nf-setupapi-setupinstallfilea
    (void)m.arg_ptr(0); // InfHandle
    const GuestAddr inf_context = m.arg_ptr(1);
    const auto source_file =
        read_optional_path(m, m.arg_ptr(2), wide);
    const auto source_root =
        read_optional_path(m, m.arg_ptr(3), wide);
    const auto destination =
        read_optional_path(m, m.arg_ptr(4), wide);
    const u32 copy_style = static_cast<u32>(m.arg(5));
    (void)m.arg_ptr(6); // CopyMsgHandler
    (void)m.arg_ptr(7); // Context
    const GuestAddr was_in_use = is_ex ? m.arg_ptr(8) : 0;
    if (was_in_use != 0) {
        (void)m.write_u32(was_in_use, 0);
    }
    if (state->vfs == nullptr || !source_file || !source_root ||
        !destination) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    if (inf_context != 0) {
        set_last_error(error_codes::ERROR_NOT_SUPPORTED);
        m.set_return(0);
        return;
    }
    const u32 result = setup_install_file(
        *state->vfs, *source_file, *source_root, *destination,
        copy_style);
    set_last_error(result);
    m.set_return(result == error_codes::ERROR_SUCCESS ? 1 : 0);
}

void setupapi_SetupOpenFileQueue(Marshaler& m, SetupapiCtx& c) {
    const StatePtr& state = c.state;
    // HSPFILEQ SetupOpenFileQueue(VOID)
    // https://learn.microsoft.com/en-us/windows/win32/api/setupapi/nf-setupapi-setupopenfilequeue
    const u32 handle = state->next_file_queue++;
    state->file_queues.emplace(handle, std::vector<QueuedCopy>{});
    set_last_error(error_codes::ERROR_SUCCESS);
    m.set_return(handle);
}

void setupapi_SetupCloseFileQueue(Marshaler& m, SetupapiCtx& c) {
    const StatePtr& state = c.state;
    // BOOL SetupCloseFileQueue(HSPFILEQ)
    const u32 handle = static_cast<u32>(m.arg(0));
    if (state->file_queues.erase(handle) == 0) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    m.set_return(1);
}

template <bool wide>
void setupapi_SetupQueueCopy(Marshaler& m, SetupapiCtx& c) {
    const StatePtr& state = c.state;
    // BOOL SetupQueueCopy(HSPFILEQ, PCSTR, PCSTR, PCSTR, PCSTR,
    //     PCSTR, PCSTR, PCSTR, DWORD)
    // https://learn.microsoft.com/en-us/windows/win32/api/setupapi/nf-setupapi-setupqueuecopya
    const u32 handle = static_cast<u32>(m.arg(0));
    const auto source_root =
        read_optional_path(m, m.arg_ptr(1), wide);
    const auto source_path =
        read_optional_path(m, m.arg_ptr(2), wide);
    const auto source_filename =
        read_optional_path(m, m.arg_ptr(3), wide);
    (void)read_optional_path(m, m.arg_ptr(4), wide); // description
    (void)read_optional_path(m, m.arg_ptr(5), wide); // tagfile
    const auto target_directory =
        read_optional_path(m, m.arg_ptr(6), wide);
    const auto target_filename =
        read_optional_path(m, m.arg_ptr(7), wide);
    const u32 copy_style = static_cast<u32>(m.arg(8));
    auto queue = state->file_queues.find(handle);
    if (queue == state->file_queues.end()) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    if (!source_root || !source_path || !source_filename ||
        !target_directory || !target_filename) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    if (source_filename->empty() || target_directory->empty()) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    const std::string source_path_root =
        join_win_path(*source_root, *source_path);
    const std::string destination = target_filename->empty()
        ? *target_directory
        : join_win_path(*target_directory, *target_filename);
    queue->second.push_back(QueuedCopy{
        *source_filename, source_path_root, destination, copy_style});
    set_last_error(error_codes::ERROR_SUCCESS);
    m.set_return(1);
}

void setupapi_SetupCommitFileQueue(Marshaler& m, SetupapiCtx& c) {
    const StatePtr& state = c.state;
    // BOOL SetupCommitFileQueue(HWND, HSPFILEQ, PSP_FILE_CALLBACK,
    //     PVOID)
    // https://learn.microsoft.com/en-us/windows/win32/api/setupapi/nf-setupapi-setupcommitfilequeue
    (void)m.arg_ptr(0); // Owner
    const u32 handle = static_cast<u32>(m.arg(1));
    (void)m.arg_ptr(2); // MsgHandler
    (void)m.arg_ptr(3); // Context
    auto queue = state->file_queues.find(handle);
    if (queue == state->file_queues.end() || state->vfs == nullptr) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    for (const auto& copy : queue->second) {
        const u32 result = setup_install_file(
            *state->vfs, copy.source_file, copy.source_path_root,
            copy.destination_name, copy.copy_style);
        if (result != error_codes::ERROR_SUCCESS) {
            set_last_error(result);
            m.set_return(0);
            return;
        }
    }
    set_last_error(error_codes::ERROR_SUCCESS);
    m.set_return(1);
}

// x86 stdcall byte counts: SDK setupapi.lib decorations (_Name@N).
constexpr ExportRow<SetupapiCtx> kSetupapiExports[] = {
    row<SetupapiCtx, setupapi_SetupDiGetClassDevs<false, false>>("SetupDiGetClassDevsA", 0, 16),
    row<SetupapiCtx, setupapi_SetupDiGetClassDevs<true, false>>("SetupDiGetClassDevsW", 0, 16),
    row<SetupapiCtx, setupapi_SetupDiGetClassDevs<false, true>>("SetupDiGetClassDevsExA", 0, 28),
    row<SetupapiCtx, setupapi_SetupDiGetClassDevs<true, true>>("SetupDiGetClassDevsExW", 0, 28),
    row<SetupapiCtx, setupapi_with_state<enum_device_info>>("SetupDiEnumDeviceInfo", 0, 12),
    row<SetupapiCtx, setupapi_with_state<enum_device_interfaces>>("SetupDiEnumDeviceInterfaces", 0, 20),
    row<SetupapiCtx, setupapi_SetupDiGetDeviceInterfaceDetail<false>>("SetupDiGetDeviceInterfaceDetailA", 0, 24),
    row<SetupapiCtx, setupapi_SetupDiGetDeviceInterfaceDetail<true>>("SetupDiGetDeviceInterfaceDetailW", 0, 24),
    row<SetupapiCtx, setupapi_with_state<destroy_device_info_list>>("SetupDiDestroyDeviceInfoList", 0, 4),
    row<SetupapiCtx, setupapi_with_state<delete_device_info>>("SetupDiDeleteDeviceInfo", 0, 8),
    row<SetupapiCtx, setupapi_SetupDiCreateDeviceInfoList<false, true>>("SetupDiCreateDeviceInfoList", 0, 8),
    row<SetupapiCtx, setupapi_SetupDiCreateDeviceInfoList<true, false>>("SetupDiCreateDeviceInfoListExA", 0, 16),
    row<SetupapiCtx, setupapi_SetupDiCreateDeviceInfoList<true, true>>("SetupDiCreateDeviceInfoListExW", 0, 16),
    row<SetupapiCtx, setupapi_SetupDiOpenDeviceInfo<true>>("SetupDiOpenDeviceInfoW", 0, 20),
    row<SetupapiCtx, setupapi_SetupDiOpenDeviceInterface<true>>("SetupDiOpenDeviceInterfaceW", 0, 16),
    row<SetupapiCtx, setupapi_SetupDiGetDeviceRegistryProperty<false>>("SetupDiGetDeviceRegistryPropertyA", 0, 28),
    row<SetupapiCtx, setupapi_SetupDiGetDeviceRegistryProperty<true>>("SetupDiGetDeviceRegistryPropertyW", 0, 28),
    row<SetupapiCtx, setupapi_with_state<get_device_property>>("SetupDiGetDevicePropertyW", 0, 32),
    row<SetupapiCtx, setupapi_SetupDiGetDeviceInstanceId<false>>("SetupDiGetDeviceInstanceIdA", 0, 20),
    row<SetupapiCtx, setupapi_SetupDiGetDeviceInstanceId<true>>("SetupDiGetDeviceInstanceIdW", 0, 20),
    row<SetupapiCtx, setupapi_with_state<open_dev_reg_key>>("SetupDiOpenDevRegKey", 0, 24),
    row<SetupapiCtx, setupapi_with_state<open_class_reg_key>>("SetupDiOpenClassRegKey", 0, 8),
    row<SetupapiCtx, setupapi_with_state<open_interface_reg_key>>("SetupDiOpenDeviceInterfaceRegKey", 0, 16),
    row<SetupapiCtx, setupapi_with_state<get_device_install_params>>("SetupDiGetDeviceInstallParamsW", 0, 12),
    row<SetupapiCtx, setupapi_with_state<set_device_install_params>>("SetupDiSetDeviceInstallParamsW", 0, 12),
    row<SetupapiCtx, setupapi_with_state<set_class_install_params>>("SetupDiSetClassInstallParamsW", 0, 16),
    row<SetupapiCtx, setupapi_with_state<get_class_install_params>>("SetupDiGetClassInstallParamsW", 0, 20),
    row<SetupapiCtx, setupapi_with_state<build_driver_info_list>>("SetupDiBuildDriverInfoList", 0, 12),
    row<SetupapiCtx, setupapi_SetupDiEnumDriverInfo<false>>("SetupDiEnumDriverInfoA", 0, 20),
    row<SetupapiCtx, setupapi_SetupDiEnumDriverInfo<true>>("SetupDiEnumDriverInfoW", 0, 20),
    row<SetupapiCtx, setupapi_with_state<destroy_driver_info_list>>("SetupDiDestroyDriverInfoList", 0, 12),
    row<SetupapiCtx, setupapi_with_state<get_driver_info_detail>>("SetupDiGetDriverInfoDetailW", 0, 24),
    row<SetupapiCtx, setupapi_with_state<create_device_info>>("SetupDiCreateDeviceInfoW", 0, 28),
    row<SetupapiCtx, setupapi_with_state<set_registry_property>>("SetupDiSetDeviceRegistryPropertyW", 0, 20),
    row<SetupapiCtx, setupapi_with_state<set_registry_property_a>>("SetupDiSetDeviceRegistryPropertyA", 0, 20),
    row<SetupapiCtx, setupapi_with_state<call_class_installer>>("SetupDiCallClassInstaller", 0, 12),
    row<SetupapiCtx, setupapi_with_state<copy_oem_inf>>("SetupCopyOEMInfW", 0, 32),
    row<SetupapiCtx, setupapi_with_state<copy_oem_inf_a>>("SetupCopyOEMInfA", 0, 32),
    row<SetupapiCtx, setupapi_with_state<inf_driver_store_location>>("SetupGetInfDriverStoreLocationW", 0, 24),
    // Device setup classes by name and back: the installed-class table
    // (setup_classes.inc) and every rule in setup_class_probe.expected.
    row<SetupapiCtx, setupapi_SetupDiClassGuidsFromName<false, false>>("SetupDiClassGuidsFromNameA", 0, 16),
    row<SetupapiCtx, setupapi_SetupDiClassGuidsFromName<true, false>>("SetupDiClassGuidsFromNameW", 0, 16),
    row<SetupapiCtx, setupapi_SetupDiClassGuidsFromName<false, true>>("SetupDiClassGuidsFromNameExA", 0, 24),
    row<SetupapiCtx, setupapi_SetupDiClassGuidsFromName<true, true>>("SetupDiClassGuidsFromNameExW", 0, 24),
    row<SetupapiCtx, setupapi_SetupDiClassNameFromGuid<false, false>>("SetupDiClassNameFromGuidA", 0, 16),
    row<SetupapiCtx, setupapi_SetupDiClassNameFromGuid<true, false>>("SetupDiClassNameFromGuidW", 0, 16),
    row<SetupapiCtx, setupapi_SetupDiClassNameFromGuid<false, true>>("SetupDiClassNameFromGuidExA", 0, 24),
    row<SetupapiCtx, setupapi_SetupDiClassNameFromGuid<true, true>>("SetupDiClassNameFromGuidExW", 0, 24),
    row<SetupapiCtx, setupapi_SetupDecompressOrCopyFile<false>>("SetupDecompressOrCopyFileA", 0, 12),
    row<SetupapiCtx, setupapi_SetupDecompressOrCopyFile<true>>("SetupDecompressOrCopyFileW", 0, 12),
    row<SetupapiCtx, setupapi_SetupInstallFile<false, false>>("SetupInstallFileA", 0, 32),
    row<SetupapiCtx, setupapi_SetupInstallFile<true, false>>("SetupInstallFileW", 0, 32),
    row<SetupapiCtx, setupapi_SetupInstallFile<false, true>>("SetupInstallFileExA", 0, 36),
    row<SetupapiCtx, setupapi_SetupInstallFile<true, true>>("SetupInstallFileExW", 0, 36),
    row<SetupapiCtx, setupapi_SetupOpenFileQueue>("SetupOpenFileQueue", 0, 0),
    row<SetupapiCtx, setupapi_SetupCloseFileQueue>("SetupCloseFileQueue", 0, 4),
    row<SetupapiCtx, setupapi_SetupQueueCopy<false>>("SetupQueueCopyA", 0, 36),
    row<SetupapiCtx, setupapi_SetupQueueCopy<true>>("SetupQueueCopyW", 0, 36),
    row<SetupapiCtx, setupapi_SetupCommitFileQueue>("SetupCommitFileQueue", 0, 16),
};

} // namespace

DllExports create_setupapi_thunks(
    std::function<std::string()> display_name_provider,
    capsule::Vfs* vfs,
    RegistryThunks* registry,
    const GuestElevationState* elevation,
    const SetupapiGuestServices* services, std::shared_ptr<GamepadHidCatalog> gamepads,
    std::shared_ptr<DeviceChangeHub> device_events) {
    display_name_provider = default_display_name_provider(std::move(display_name_provider));
    auto state = std::make_shared<SetupapiState>();
    state->display_name_provider = display_name_provider;
    state->vfs = vfs;
    state->registry = registry;
    state->elevation = elevation;
    state->services = services;
    state->gamepads=gamepads;

    DllExports exports;
    append_rows(exports, kSetupapiExports,
                std::make_shared<SetupapiCtx>(SetupapiCtx{state}));

    add_inf_exports(exports, state);

    // setupapi.dll re-exports part of the cfgmgr32 CM_* surface; callers
    // GetProcAddress those names from the SetupAPI handle they just loaded.
    auto cfgmgr = create_cfgmgr32_thunks(display_name_provider, registry, elevation,gamepads,
                                         std::move(device_events));
    for (auto& entry : cfgmgr.entries) {
        const bool forwarded = std::any_of(
            std::begin(kSetupapiCmForwards), std::end(kSetupapiCmForwards),
            [&entry](const char* name) { return entry.name == name; });
        if (forwarded) exports.entries.push_back(std::move(entry));
    }
    return exports;
}

} // namespace vitreo::winapi::setupapi
