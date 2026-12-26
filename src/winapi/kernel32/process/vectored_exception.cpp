// SPDX-License-Identifier: LGPL-2.1-only

/// @file vectored_exception.cpp
/// @brief Process-wide vectored exception and continue handler lists.
///
/// The handler lists and their one handle space, and the
/// AddVectoredExceptionHandler / RemoveVectoredExceptionHandler exports of
/// Kernel32ExtManager that register into them.

#include "core/pe/loader/teb_setup.hpp"
#include "winapi/kernel32/process/vectored_exception.hpp"
#include "winapi/kernel32/kernel32_ext.hpp"
#include "winapi/core/marshaler.hpp"
#include <vitreo/diagnostics.hpp>

#include <mutex>
#include <vector>

namespace vitreo::winapi::inline kernel32 {
namespace {

struct VehEntry {
    u64 handle = 0;
    u64 handler = 0;
};

std::mutex g_veh_mu;
std::vector<VehEntry> g_veh_list;
std::vector<VehEntry> g_vch_list;
// One handle space for both lists, so a handle names one registration and
// the other list's Remove refuses it.
u64 g_veh_next_handle = 1;

u64 add_to(std::vector<VehEntry>& list, u32 first, u64 handler) noexcept {
    std::lock_guard<std::mutex> lock(g_veh_mu);
    const u64 handle = g_veh_next_handle++;
    if (g_veh_next_handle == 0) {
        g_veh_next_handle = 1;
    }
    const VehEntry entry{handle, handler};
    if (first != 0) {
        list.insert(list.begin(), entry);
    } else {
        list.push_back(entry);
    }
    return entry.handle;
}

bool remove_from(std::vector<VehEntry>& list, u64 handle) noexcept {
    if (handle == 0) {
        return false;
    }
    std::lock_guard<std::mutex> lock(g_veh_mu);
    for (auto it = list.begin(); it != list.end(); ++it) {
        if (it->handle == handle) {
            list.erase(it);
            return true;
        }
    }
    return false;
}

std::vector<u64> snapshot_of(const std::vector<VehEntry>& list) {
    std::lock_guard<std::mutex> lock(g_veh_mu);
    std::vector<u64> handlers;
    handlers.reserve(list.size());
    for (const auto& entry : list) {
        handlers.push_back(entry.handler);
    }
    return handlers;
}

} // namespace

u64 add_vectored_exception_handler(u32 first, u64 handler) noexcept {
    return add_to(g_veh_list, first, handler);
}

bool remove_vectored_exception_handler(u64 handle) noexcept {
    return remove_from(g_veh_list, handle);
}

std::vector<u64> snapshot_vectored_exception_handlers() {
    return snapshot_of(g_veh_list);
}

u64 add_vectored_continue_handler(u32 first, u64 handler) noexcept {
    return add_to(g_vch_list, first, handler);
}

bool remove_vectored_continue_handler(u64 handle) noexcept {
    return remove_from(g_vch_list, handle);
}

std::vector<u64> snapshot_vectored_continue_handlers() {
    return snapshot_of(g_vch_list);
}

void publish_vectored_handler_flags(GuestMemory& memory, bool is_64bit) noexcept {
    constexpr u32 kProcessUsingVeh = 0x4, kProcessUsingVch = 0x8;
    u32 wanted = 0;
    {
        std::lock_guard<std::mutex> lock(g_veh_mu);
        if (!g_veh_list.empty()) wanted |= kProcessUsingVeh;
        if (!g_vch_list.empty()) wanted |= kProcessUsingVch;
    }
    const GuestAddr flags = pe::primary_peb_address() + (is_64bit ? 0x50u : 0x28u);
    const auto current = memory.read_u32(flags);
    if (current.is_err()) return;
    const u32 updated = (current.value() & ~(kProcessUsingVeh | kProcessUsingVch)) | wanted;
    if (updated != current.value()) (void)memory.write_u32(flags, updated);
}

void clear_vectored_exception_handlers_for_test() noexcept {
    std::lock_guard<std::mutex> lock(g_veh_mu);
    g_veh_list.clear();
    g_vch_list.clear();
    g_veh_next_handle = 1;
}

void Kernel32ExtManager::impl_AddVectoredExceptionHandler(Marshaler& m) {
    // Learn: AddVectoredExceptionHandler(ULONG First, PVECTORED_EXCEPTION_HANDLER)
    // First != 0 inserts at the front; First == 0 appends. Failure returns NULL.
    const u32 first = static_cast<u32>(m.arg(0));
    const u64 handler = m.arg(1);
    const u64 handle = add_vectored_exception_handler(first, handler);
    publish_vectored_handler_flags(m.memory(), m.cpu_is_64bit());
    VITREO_TRACE("[k32ext] AddVectoredExceptionHandler(first=%u, handler=0x%llx) -> 0x%llx\n",
                 first,
                 static_cast<unsigned long long>(handler),
                 static_cast<unsigned long long>(handle));
    m.set_return(handle);
}

void Kernel32ExtManager::impl_RemoveVectoredExceptionHandler(Marshaler& m) {
    // Learn: RemoveVectoredExceptionHandler(PVOID Handle) -- nonzero on success.
    const u64 handle = m.arg(0);
    const bool removed = remove_vectored_exception_handler(handle);
    publish_vectored_handler_flags(m.memory(), m.cpu_is_64bit());
    VITREO_TRACE("[k32ext] RemoveVectoredExceptionHandler(0x%llx) -> %u\n",
                 static_cast<unsigned long long>(handle), removed ? 1u : 0u);
    m.set_return(removed ? 1u : 0u);
}

} // namespace vitreo::winapi::kernel32
