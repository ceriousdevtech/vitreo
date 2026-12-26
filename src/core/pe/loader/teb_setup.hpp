#pragma once
/// @file teb_setup.hpp
/// @brief Thread Environment Block (TEB) and Process Environment Block (PEB) setup

#include <vitreo/common.hpp>
#include <string>
#include <vector>

namespace vitreo {
class GuestMemory;
}

namespace vitreo::cpu {
struct CpuState;
}

namespace vitreo::pe {

struct TebModuleInfo {
    u64 base_address{0};
    std::string path;
    /// LDR_DATA_TABLE_ENTRY::SizeOfImage. A guest resolving an address to its
    /// module walks the loader list and tests
    /// `DllBase <= addr < DllBase + SizeOfImage`; a zero here makes every such
    /// lookup miss.
    u64 size_of_image{0};
    /// LDR_DATA_TABLE_ENTRY::EntryPoint (DllMain / image entry).
    u64 entry_point{0};
    /// True for the process image. Windows lists the executable in the load-
    /// and memory-order lists but never in InInitializationOrderModuleList,
    /// which holds only DLLs that have been initialized (measured against a
    /// real Windows loader).
    bool is_executable{false};
    /// Loaded by LoadLibrary after process start rather than with the
    /// startup set: LoadReason DynamicLoad, ObsoleteLoadCount 6 and a real
    /// DdagNode->LoadCount instead of the static 0xFFFF / -1
    /// (tools/oracle_probe/ldr_entry_contract_probe).
    bool dynamic_load{false};
    /// DllMain(DLL_PROCESS_ATTACH) has run: Flags.ProcessAttachCalled.
    bool process_attach_called{false};
    /// DisableThreadLibraryCalls succeeded: Flags.DontCallForThreads.
    bool thread_calls_disabled{false};
    /// LoadLibrary reference count, published as DdagNode->LoadCount for a
    /// dynamically loaded module.
    u32 load_count{1};
    /// Pinned (GetModuleHandleEx PIN / LdrAddRefDll PIN): DdagNode->LoadCount
    /// -1 and ObsoleteLoadCount 0xFFFF, as for the startup set
    /// (tests/oracle_data/ldr_modules_probe "AddRef pin ... obsolete=65535").
    bool pinned{false};
};

/// Guest-visible offsets of the loader structures the ntdll Ldr* natives
/// walk: PEB->Ldr, the PEB_LDR_DATA list heads and the LDR_DATA_TABLE_ENTRY
/// fields (winternl.h; ldr_entry_contract_probe). One table serves setup and
/// the natives, so the two can never disagree.
struct LdrEntryOffsets {
    u64 ptr;               ///< pointer size
    u64 peb_ldr;           ///< PEB.Ldr
    u64 load_order_head;   ///< PEB_LDR_DATA.InLoadOrderModuleList
    u64 init_order_head;   ///< PEB_LDR_DATA.InInitializationOrderModuleList
    u64 init_links;        ///< entry.InInitializationOrderLinks
    u64 dll_base, size_of_image, full_name, base_name, flags, ddag_node;
    u64 ddag_load_count;   ///< LDR_DDAG_NODE.LoadCount
};
[[nodiscard]] const LdrEntryOffsets& ldr_entry_offsets(bool is_64bit);

/// The LDR_DATA_TABLE_ENTRY on the PEB load-order list whose DllBase is
/// @p base, or 0.
[[nodiscard]] u64 find_peb_loader_entry(GuestMemory& memory, u64 peb_address,
                                        bool is_64bit, u64 base);

/// Primary-process layout used by `vitreo run`. CreateProcess metadata exposed
/// to a parent must stay in lockstep with this deterministic address.
///
/// 0x7FFE0000 is KUSER_SHARED_DATA on every supported Windows bitness.
/// Putting the TEB there makes ntdll's lock-free GetTickCount /
/// GetSystemTimeAsFileTime / QPC-frequency reads see TEB.Self and PEB
/// pointers as the clock.
inline constexpr u64 PRIMARY_TEB_ADDRESS = 0x7FFD0000;
inline constexpr u64 PRIMARY_PEB_OFFSET = 0x2000;
inline constexpr u64 PRIMARY_PEB_ADDRESS = PRIMARY_TEB_ADDRESS + PRIMARY_PEB_OFFSET;

/// This process's PEB: PRIMARY_PEB_ADDRESS, unless its launch placed the
/// primary TEB elsewhere (pe::primary_teb_address of its executable).
[[nodiscard]] u64 primary_peb_address() noexcept;
void set_primary_peb_address(u64 address) noexcept;
inline constexpr u64 SHARED_USER_DATA_ADDRESS = 0x7FFE0000;
inline constexpr u64 SHARED_USER_DATA_SIZE = 0x1000;

/// The WoW64 system-service gate of a 32-bit process: what TEB32+0xC0
/// (WOW32Reserved) and ntdll's Wow64Transition point at. On Windows it is a
/// far jump into the 64-bit code segment inside wow64cpu.dll
/// (nt_debug_services_probe32.entry.expected, "entry transition target
/// opcode=ea selector=0033"); here the far jump lands on
/// WOW64_GATE_SERVICE_ADDRESS, where the service EAX names is dispatched
/// with its arguments above two return addresses.
/// It sits just below the synthetic system-module arena. The page after
/// KUSER_SHARED_DATA is not available: Windows keeps it reserved and
/// inaccessible (nt_read_write_virtual_memory_probe, "0x7FFE1000").
inline constexpr u64 WOW64_GATE_ADDRESS = 0x7BFF0000;
inline constexpr u64 WOW64_GATE_SIZE = 0x1000;
inline constexpr u64 WOW64_GATE_SERVICE_ADDRESS = WOW64_GATE_ADDRESS + 8;
/// Windows' 32-bit and 64-bit user code selectors.
inline constexpr u16 WOW64_CODE32_SELECTOR = 0x23;
inline constexpr u16 WOW64_CODE64_SELECTOR = 0x33;

/// Map the gate page of a 32-bit process and write its code. Returns false
/// when the page cannot be mapped.
[[nodiscard]] bool install_wow64_gate(GuestMemory& memory);

/// Configuration for TEB/PEB setup
struct TebConfig {
    u64 stack_base;        ///< Top of stack region
    u64 stack_bottom;      ///< Bottom of stack region
    /// Base of the whole stack allocation (TEB DeallocationStack, x64
    /// +0x1478). May sit below stack_bottom. Zero leaves it unwritten.
    u64 deallocation_stack{0};
    u64 image_base;        ///< PE image base address
    u32 process_id = 1;    ///< Synthetic PID
    u32 thread_id = 1;     ///< Synthetic TID
    bool is_64bit = true;  ///< true for PE32+, false for PE32
    /// PEB.NumberOfProcessors (x64 +0xB8, x86 +0x64): the count every other
    /// source reports (processor_count_sources_probe). Zero leaves it unset.
    u32 number_of_processors = 0;
    /// UTF-8 Windows image path for PEB ProcessParameters.ImagePathName.
    std::string image_path;
    /// UTF-8 command line copied into the PEB when command_line_va is 0.
    std::string command_line;
    /// Guest VA of the UTF-16 GetCommandLineW buffer. When non-zero,
    /// ProcessParameters.CommandLine.Buffer aliases it (Windows contract).
    u64 command_line_va = 0;
    u16 command_line_bytes = 0;
    /// Modules already mapped by the process loader, in loader order.
    std::vector<TebModuleInfo> loaded_modules;

    // What the creator's STARTUPINFO put in RTL_USER_PROCESS_PARAMETERS
    // (process_startup_state_probe, x64 = x86).
    /// WindowTitle (UTF-8). Empty means lpTitle was NULL: the image path.
    std::string window_title;
    /// DesktopInfo (UTF-8), "WinSta0\\Default" for the interactive desktop.
    std::string desktop_info;
    /// StartingX/Y, CountX/Y, CountCharsX/Y, FillAttribute, WindowFlags
    /// (STARTUPINFO.dwFlags), ShowWindowFlags (wShowWindow).
    u32 startup_values[9]{};
    /// RuntimeData: the creator's STARTUPINFO.cbReserved2 bytes (the C
    /// runtime's inherited-descriptor block), empty for none.
    std::vector<u8> runtime_data;
    /// RTL_USER_PROC_APP_MANIFEST_PRESENT: the image carries an RT_MANIFEST.
    bool app_manifest_present = false;
    /// PEB.SessionId, the value ProcessIdToSessionId reports.
    u32 session_id = 0;
    /// PEB.BitField IsImageDynamicallyRelocated: the image was mapped away
    /// from the base its file names.
    bool image_relocated = false;
};

/// Where ProcessParameters lives: the page after the PEB page, so the
/// structure never overlaps PEB fields (the x64 PEB is 0x7D0 bytes, x86 0x480).
inline constexpr u64 kProcessParametersPebOffset = 0x1000;

/// Fill the TEB fields Windows initializes for every thread that the rest of
/// Vitreo does not own (measured on Windows 11 by
/// tools/oracle_probe/teb_peb_pointer_shape_probe, .expected/.values.expected,
/// layouts from the public symbol files):
///  * NtTib.Version (the FiberData union) = 0x1E00 until the thread becomes
///    a fiber;
///  * _ActivationStack: no active frame, an empty FrameListCache, Flags 2,
///    NextCookieSequenceNumber 1; ActivationContextStackPointer points at it;
///  * TxFsContext = 0xFFFE (no transaction);
///  * RealClientId = ClientId (call after ClientId is written);
///  * StaticUnicodeString = { 0, 0x20A, &StaticUnicodeBuffer };
///  * SameTebFlags: InitialThread | RanProcessInit on the initial thread,
///    plus RtlExceptionAttached on every x86 (WoW64) thread.
/// Not modelled here: CurrentLocale (GetThreadLocale's state lives in the
/// locale manager), RngState, ActivationStack.StackId, FlsData,
/// GdiBatch/ideal-processor bytes.
void write_windows_teb_fields(GuestMemory& memory, u64 teb, bool is_64bit,
                              bool initial_thread);

/// Result of TEB/PEB setup
struct TebInfo {
    u64 teb_address;  ///< Address where TEB was placed
    u64 peb_address;  ///< Address where PEB was placed
};

/// Map and fill PEB_LDR_DATA for the PEB at @p peb_address (of the given
/// bitness) and list @p loaded_modules in it; with none, the image alone.
[[nodiscard]] bool build_peb_loader_data(
    GuestMemory& memory, u64 peb_address, bool is_64bit, u64 image_base,
    std::string_view image_path,
    const std::vector<TebModuleInfo>& loaded_modules);

/// Publish a mapped module in PEB_LDR_DATA::InMemoryOrderModuleList.
///
/// Windows exposes every loaded module through this list while its loader
/// initialization runs. The operation is idempotent for an existing base.
/// @return false when the PEB/Ldr projection is unavailable or guest memory
///         cannot hold another loader entry.
[[nodiscard]] bool append_peb_loader_module(GuestMemory& memory,
                                            u64 peb_address,
                                            bool is_64bit,
                                            const TebModuleInfo& module);

/// Refresh the state-dependent fields of an existing entry (Flags, DdagNode
/// LoadCount) after DllMain, DisableThreadLibraryCalls or a reference change.
/// @return false when no entry has @p module's base.
[[nodiscard]] bool update_peb_loader_module(GuestMemory& memory,
                                            u64 peb_address,
                                            bool is_64bit,
                                            const TebModuleInfo& module);

/// Remove a module from PEB_LDR_DATA::InMemoryOrderModuleList.
/// @return false when the PEB/Ldr projection is unavailable or the base is
///         not present.
[[nodiscard]] bool remove_peb_loader_module(GuestMemory& memory,
                                            u64 peb_address,
                                            bool is_64bit,
                                            u64 base_address);

/// Set up Thread Environment Block (TEB) and Process Environment Block (PEB)
/// in guest memory and configure the CPU segment register.
///
/// For 64-bit: TEB accessed via GS segment, placed at stack_base
/// For 32-bit: TEB accessed via FS segment, placed at stack_base
///
/// @param memory Guest memory to allocate TEB/PEB in
/// @param cpu CPU state (GS/FS base will be set)
/// @param config TEB configuration
/// @return TebInfo on success, or error on failure
[[nodiscard]] VResult<TebInfo> setup_teb(GuestMemory& memory,
                                         cpu::CpuState& cpu,
                                         const TebConfig& config);

} // namespace vitreo::pe
