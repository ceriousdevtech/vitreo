// SPDX-License-Identifier: LGPL-2.1-only

/// @file rtl_debug_buffer.cpp
/// @brief RtlCreateQueryDebugBuffer, RtlQueryProcessDebugInformation and
///        RtlDestroyQueryDebugBuffer: the RTL_DEBUG_INFORMATION buffer Process
///        Explorer reads a process's module list from.
///
/// Measured (ntdll_staples_probe "dbgbuf"):
///  * The buffer is a pagefile section view; the header (0xd0 / 0x68 bytes)
///    is SectionHandleClient, ViewBaseClient (the buffer itself),
///    ViewBaseTarget, ViewBaseDelta, EventPairClient, EventPairTarget,
///    TargetProcessId, TargetThreadHandle, Flags, OffsetFree, CommitSize,
///    ViewSize, then the Modules, BackTraces, Heaps, Locks, SpecificHeap,
///    TargetProcessHandle, VerifierOptions, ProcessHeap,
///    CriticalSectionHandle, CriticalSectionOwnerThread and four reserved
///    pointers, all zero. OffsetFree starts at the header size, CommitSize
///    at 0x1000, ViewSize is MaximumCommit (4 MB for 0).
///  * PDI_MODULES (1) for the calling process: Flags = the request, Modules
///    = ViewBaseClient + the old OffsetFree, OffsetFree past an
///    RTL_PROCESS_MODULES { ULONG NumberOfModules; then, pointer-aligned,
///    RTL_PROCESS_MODULE_INFORMATION[] (0x128 / 0x11C bytes each):
///    Section 0, MappedBase 0, ImageBase, ImageSize, Flags (the loader
///    entry's), LoadOrderIndex 0, InitOrderIndex, LoadCount (0xffff for a
///    static module), OffsetToFileName, FullPathName[256] (ANSI) } in load
///    order.
///  * System process (4): STATUS_ACCESS_DENIED; no such process:
///    STATUS_INVALID_CID. RtlDestroyQueryDebugBuffer: STATUS_SUCCESS.

#include "winapi/system/ntdll/rtl_staples_internal.hpp"

#include "core/memory/guest_memory.hpp"
#include "core/pe/loader/teb_setup.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "winapi/system/ntdll/ntdll_ext.hpp"
#include "winapi/system/ntdll/vm/file_mapping.hpp"

#include <string>
#include <vector>

namespace vitreo::winapi::inline ntdll {

namespace {

using namespace rtl_staples;

constexpr u32 kPdiModules = 0x01;
constexpr u32 kDefaultViewSize = 0x400000;
constexpr u32 kInitialCommit = 0x1000;
constexpr u32 kPageReadWrite = 0x04;
constexpr u32 kFileMapAllAccess = 0x000F001Fu;
constexpr u32 kStatusAccessDenied = 0xC0000022u;
constexpr u32 kSystemProcessId = 4;

/// RTL_DEBUG_INFORMATION field indices (pointer-sized slots on both
/// bitnesses: Flags is a ULONG padded to the next pointer on x64).
enum Slot : u32 {
    kSectionHandleClient = 0,
    kViewBaseClient = 1,
    kFlags = 8,
    kOffsetFree = 9,
    kCommitSize = 10,
    kViewSize = 11,
    kModules = 12,
    kSlots = 26,
};

[[nodiscard]] GuestAddr slot(GuestAddr buffer, u32 index, u32 ps) {
    return buffer + static_cast<GuestAddr>(index) * ps;
}

// PRTL_DEBUG_INFORMATION RtlCreateQueryDebugBuffer(ULONG MaximumCommit,
// BOOLEAN UseEventPair) (ntdll.lib x86 @8)
void rtl_create_query_debug_buffer(Marshaler& m, RtlStaplesCtx& c) {
    const u32 maximum_commit = static_cast<u32>(m.arg(0));
    const bool use_event_pair = (m.arg(1) & 0xFF) != 0;
    if (use_event_pair) {
        // Event pairs carry a query to a target-process thread: the remote
        // form of the query, which Vitreo does not provide.
        unimplemented_once("RtlCreateQueryDebugBuffer", "UseEventPair (remote query thread)");
        m.set_return(0);
        return;
    }
    FileMappingManager* sections = c.mgr != nullptr ? c.mgr->file_mapping_manager() : nullptr;
    if (sections == nullptr) {
        unimplemented_once("RtlCreateQueryDebugBuffer", "no section manager wired");
        m.set_return(0);
        return;
    }
    const u32 view_size = maximum_commit == 0 ? kDefaultViewSize : maximum_commit;
    const Handle section = sections->create_file_mapping(0xFFFFFFFFu, kPageReadWrite, view_size, "");
    if (section == 0) {
        m.set_return(0);
        return;
    }
    const GuestAddr view = sections->map_view_of_file(section, kFileMapAllAccess, 0, view_size);
    if (view == 0) {
        (void)c.mgr->nt_close(section);
        m.set_return(0);
        return;
    }
    const u32 ps = ptr_size(m);
    for (u32 i = 0; i < kSlots; ++i) (void)m.write_ptr(slot(view, i, ps), 0);
    (void)m.write_ptr(slot(view, kSectionHandleClient, ps), section);
    (void)m.write_ptr(slot(view, kViewBaseClient, ps), view);
    (void)m.write_ptr(slot(view, kOffsetFree, ps), kSlots * ps);
    (void)m.write_ptr(slot(view, kCommitSize, ps), kInitialCommit);
    (void)m.write_ptr(slot(view, kViewSize, ps), view_size);
    m.set_return(view);
}

// NTSTATUS RtlDestroyQueryDebugBuffer(PRTL_DEBUG_INFORMATION) (@4)
void rtl_destroy_query_debug_buffer(Marshaler& m, RtlStaplesCtx& c) {
    const GuestAddr buffer = m.arg_ptr(0);
    const u32 ps = ptr_size(m);
    const auto section = m.read_ptr(slot(buffer, kSectionHandleClient, ps));
    const auto view = m.read_ptr(slot(buffer, kViewBaseClient, ps));
    if (section.is_err() || view.is_err()) { fault(m, false, buffer); return; }
    FileMappingManager* sections = c.mgr != nullptr ? c.mgr->file_mapping_manager() : nullptr;
    if (sections == nullptr || !sections->unmap_view_of_file(static_cast<GuestAddr>(view.value()))) {
        m.set_return(kStatusNotMappedView);
        return;
    }
    (void)c.mgr->nt_close(section.value());
    m.set_return(kStatusSuccess);
}

struct ModuleRecord {
    GuestAddr base{0};
    u32 size{0};
    u32 flags{0};
    u16 load_count{0};
    u16 name_offset{0};
    std::string path;  ///< ANSI
};

[[nodiscard]] std::u16string read_counted16(GuestMemory& memory, GuestAddr us, bool x64) {
    const u16 length = memory.read_u16(us).value_or(0);
    const GuestAddr buffer = x64 ? memory.read_u64(us + 8).value_or(0)
                                 : memory.read_u32(us + 4).value_or(0);
    std::u16string out;
    for (u32 i = 0; i + 1 < length && buffer != 0; i += 2) {
        out.push_back(static_cast<char16_t>(memory.read_u16(buffer + i).value_or(0)));
    }
    return out;
}

/// The PEB load-order list as RTL_PROCESS_MODULE_INFORMATION wants it.
[[nodiscard]] std::vector<ModuleRecord> load_order_modules(GuestMemory& memory, GuestAddr peb, bool x64) {
    const auto& o = pe::ldr_entry_offsets(x64);
    const auto read_ptr = [&](GuestAddr at) -> GuestAddr {
        return x64 ? memory.read_u64(at).value_or(0) : memory.read_u32(at).value_or(0);
    };
    std::vector<ModuleRecord> out;
    const GuestAddr ldr = read_ptr(peb + o.peb_ldr);
    if (ldr == 0) return out;
    const GuestAddr head = ldr + o.load_order_head;
    for (GuestAddr link = read_ptr(head); link != head && link != 0 && out.size() < 65536;
         link = read_ptr(link)) {
        ModuleRecord r;
        r.base = read_ptr(link + o.dll_base);
        r.size = memory.read_u32(link + o.size_of_image).value_or(0);
        r.flags = memory.read_u32(link + o.flags).value_or(0);
        const GuestAddr ddag = read_ptr(link + o.ddag_node);
        r.load_count = ddag != 0 ? static_cast<u16>(memory.read_u32(ddag + o.ddag_load_count).value_or(0))
                                 : u16{0xFFFF};
        const std::u16string full = read_counted16(memory, link + o.full_name, x64);
        const std::u16string base = read_counted16(memory, link + o.base_name, x64);
        r.path = utf16_to_acp(full);
        if (r.path.size() > 255) r.path.resize(255);
        const usize prefix = full.size() >= base.size() ? full.size() - base.size() : 0;
        r.name_offset = static_cast<u16>(utf16_to_acp(full.substr(0, prefix)).size());
        out.push_back(std::move(r));
    }
    return out;
}

// NTSTATUS RtlQueryProcessDebugInformation(HANDLE UniqueProcessId, ULONG Flags,
// PRTL_DEBUG_INFORMATION Buffer) (@12)
void rtl_query_process_debug_information(Marshaler& m, RtlStaplesCtx& c) {
    const u32 pid = static_cast<u32>(m.arg(0));
    const u32 flags = static_cast<u32>(m.arg(1));
    const GuestAddr buffer = m.arg_ptr(2);
    const bool x64 = m.cpu_is_64bit();
    const u32 ps = ptr_size(m);
    ProcessManager* processes = c.mgr != nullptr ? c.mgr->process_manager() : nullptr;
    const u32 self = processes != nullptr ? processes->get_current_process_id() : 0;
    if (pid != self) {
        if (pid == kSystemProcessId) {
            m.set_return(kStatusAccessDenied);
            return;
        }
        if (processes == nullptr || !processes->find_process(pid)) {
            m.set_return(kStatusInvalidCid);
            return;
        }
        unimplemented_once("RtlQueryProcessDebugInformation", "another process (remote query)");
        m.set_return(kStatusNotImplemented);
        return;
    }
    if ((flags & ~kPdiModules) != 0) {
        unimplemented_once("RtlQueryProcessDebugInformation",
                           "PDI_ flags other than PDI_MODULES (backtraces, heaps, locks)");
        m.set_return(kStatusNotImplemented);
        return;
    }
    const auto view = m.read_ptr(slot(buffer, kViewBaseClient, ps));
    const auto offset_free = m.read_ptr(slot(buffer, kOffsetFree, ps));
    const auto view_size = m.read_ptr(slot(buffer, kViewSize, ps));
    if (view.is_err() || offset_free.is_err() || view_size.is_err()) { fault(m, false, buffer); return; }
    if ((flags & kPdiModules) != 0) {
        ModuleManager* mm = c.mgr->module_manager();
        if (mm == nullptr || mm->main_peb() == 0) {
            unimplemented_once("RtlQueryProcessDebugInformation", "no PEB loader lists in this process");
            m.set_return(kStatusNotImplemented);
            return;
        }
        const std::vector<ModuleRecord> modules = load_order_modules(m.memory(), mm->main_peb(), x64);
        const u32 entry_size = x64 ? 0x128u : 0x11Cu;
        const u64 block_size = ps + u64{entry_size} * modules.size();
        if (offset_free.value() + block_size > view_size.value()) {
            m.set_return(kStatusNoMemory);
            return;
        }
        const GuestAddr block = buffer + static_cast<GuestAddr>(offset_free.value());
        std::vector<u8> bytes(block_size, 0);
        const auto put32 = [&](usize at, u32 v) {
            for (usize i = 0; i < 4; ++i) bytes[at + i] = static_cast<u8>(v >> (8 * i));
        };
        const auto put16 = [&](usize at, u16 v) {
            bytes[at] = static_cast<u8>(v);
            bytes[at + 1] = static_cast<u8>(v >> 8);
        };
        const auto put_ptr = [&](usize at, u64 v) {
            for (u32 i = 0; i < ps; ++i) bytes[at + i] = static_cast<u8>(v >> (8 * i));
        };
        put32(0, static_cast<u32>(modules.size()));
        if (!modules.empty()) {
            unimplemented_once("RtlQueryProcessDebugInformation",
                               "RTL_PROCESS_MODULE_INFORMATION.InitOrderIndex (left 0)");
        }
        for (usize i = 0; i < modules.size(); ++i) {
            const ModuleRecord& r = modules[i];
            const usize e = ps + i * entry_size;
            // Section and MappedBase stay 0.
            put_ptr(e + 2 * ps, r.base);
            put32(e + 3 * ps, r.size);
            put32(e + 3 * ps + 4, r.flags);
            put16(e + 3 * ps + 8, 0);    // LoadOrderIndex: 0 for every module (measured)
            put16(e + 3 * ps + 10, 0);   // InitOrderIndex
            put16(e + 3 * ps + 12, r.load_count);
            put16(e + 3 * ps + 14, r.name_offset);
            for (usize k = 0; k < r.path.size(); ++k) bytes[e + 3 * ps + 16 + k] = static_cast<u8>(r.path[k]);
        }
        if (m.memory().write_bytes(block, bytes.data(), bytes.size()).is_err()) { fault(m, true, block); return; }
        (void)m.write_ptr(slot(buffer, kModules, ps), view.value() + offset_free.value());
        (void)m.write_ptr(slot(buffer, kOffsetFree, ps), offset_free.value() + block_size);
    }
    (void)m.write_ptr(slot(buffer, kFlags, ps), flags);
    m.set_return(kStatusSuccess);
}

constexpr ExportRow<RtlStaplesCtx> kDebugBufferRows[] = {
    row<RtlStaplesCtx, rtl_create_query_debug_buffer>("RtlCreateQueryDebugBuffer", 0, 8),
    row<RtlStaplesCtx, rtl_query_process_debug_information>("RtlQueryProcessDebugInformation", 0, 12),
    row<RtlStaplesCtx, rtl_destroy_query_debug_buffer>("RtlDestroyQueryDebugBuffer", 0, 4),
};

}  // namespace

std::span<const ExportRow<RtlStaplesCtx>> rtl_staples::debug_buffer_rows() {
    return kDebugBufferRows;
}

}  // namespace vitreo::winapi::ntdll
