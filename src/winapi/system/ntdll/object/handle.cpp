/// @file handle.cpp
/// @brief Handle management implementation

#include "winapi/system/ntdll/object/handle.hpp"
#include "winapi/system/ntdll/object/synthetic_handle_registry.hpp"
#include "winapi/system/ntdll/ntdll_switches.hpp"
#include "core/base/diag_switches.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/core/thunk_registry.hpp"
#include "winapi/core/export_table.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "ipc/process_handle.hpp"

#include <algorithm>
#include <cstdlib>
#include <unistd.h>

namespace vitreo::winapi {

namespace {

bool handle_trace_enabled() {
    return switches::ntdll::handle_trace.enabled();
}

void trace_handle(const char* operation, Handle handle, HandleType type, u32 flags) {
    if (!handle_trace_enabled()) return;
    std::fprintf(stderr, "[handle-trace pid=%d] %s h=0x%x type=%u flags=0x%x\n",
                 static_cast<int>(::getpid()), operation,
                 static_cast<unsigned>(handle), static_cast<unsigned>(type), flags);
}

} // namespace

// =============================================================================
// HandleTable Implementation
// =============================================================================

HandleTable::HandleTable()
    : next_handle_(FIRST_HANDLE)
    , close_callback_(nullptr)
{
}

HandleTable::HandleTable(HandleCloseCallback close_callback)
    : next_handle_(FIRST_HANDLE)
    , close_callback_(close_callback)
{
}

HandleTable::HandleTable(std::span<const Handle> inherited_values)
    : inherited_values_(inherited_values.begin(), inherited_values.end())
    , next_handle_(FIRST_HANDLE)
    , close_callback_(nullptr)
{
}

HandleTable::~HandleTable() {
    // Close all remaining handles
    // Lock not needed in destructor (single-threaded access assumed)
    for (auto& [handle, entry] : handles_) {
        if (entry.is_valid() && close_callback_) {
            close_callback_(handle, entry.type, entry.object);
        }
    }
    handles_.clear();
}

Handle HandleTable::allocate(HandleType type, void* object, u32 flags,
                             u32 access) {
    return allocate_at_least(0, type, object, flags, access);
}

Handle HandleTable::allocate_at_least(Handle floor, HandleType type,
                                      void* object, u32 flags, u32 access) {
    std::lock_guard<std::mutex> lock(mutex_);
    
    Handle h = allocate_handle_value(floor);
    if (h == NULL_HANDLE) return NULL_HANDLE;
    
    HandleEntry entry{};
    entry.type = type;
    entry.object = object;
    entry.flags = flags;
    entry.access = access;
    
    handles_.emplace(h, entry);
    publish(h, entry);

    trace_handle("allocate", h, type, flags);
    
    return h;
}

bool HandleTable::allocate_at(Handle handle, HandleType type, void* object,
                              u32 flags, u32 access) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (handle == NULL_HANDLE || handle == INVALID_HANDLE ||
        handles_.contains(handle)) {
        return false;
    }
    const HandleEntry entry{type, object, flags, access};
    handles_.emplace(handle, entry);
    publish(handle, entry);
    inherited_values_.erase(handle);
    trace_handle("import", handle, type, flags);
    if (handle >= next_handle_) {
        next_handle_ = handle + HANDLE_INCREMENT;
        if (next_handle_ <= handle) next_handle_ = FIRST_HANDLE;
    }
    return true;
}

bool HandleTable::close(Handle h) {
    HandleEntry entry{};
    HandleCloseCallback close_callback;
    {
        std::lock_guard<std::mutex> lock(mutex_);

        auto it = handles_.find(h);
        if (it == handles_.end()) {
            trace_handle("close-missing", h, HandleType::Invalid, 0);
            return false;
        }

        entry = it->second;

        // Check if protected from close
        if (entry.flags & HandleFlags::ProtectFromClose) {
            trace_handle("close-protected", h, entry.type, entry.flags);
            return false;
        }

        trace_handle("close", h, entry.type, entry.flags);
        handles_.erase(it);
        withdraw(h);
        close_callback = close_callback_;
    }

    // Cleanup may acquire a subsystem lock. Invoke it after releasing the
    // table mutex so allocation paths that take the subsystem lock first
    // cannot deadlock with CloseHandle.
    return !close_callback || !entry.is_valid()
        ? true
        : close_callback(h, entry.type, entry.object);
}

bool HandleTable::read_published(Handle h, HandleEntry& entry) const noexcept {
    const PublishedEntry& slot = published_slot(h);
    const u32 sequence = slot.sequence.load(std::memory_order_acquire);
    if ((sequence & 1u) != 0) return false;
    const Handle handle = slot.handle.load(std::memory_order_relaxed);
    entry.type = slot.type.load(std::memory_order_relaxed);
    entry.object = slot.object.load(std::memory_order_relaxed);
    entry.flags = slot.flags.load(std::memory_order_relaxed);
    entry.access = slot.access.load(std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_acquire);
    return slot.sequence.load(std::memory_order_relaxed) == sequence &&
           handle == h && entry.is_valid();
}

void HandleTable::write_slot(PublishedEntry& slot, Handle h,
                             const HandleEntry& entry) noexcept {
    const u32 sequence = slot.sequence.load(std::memory_order_relaxed);
    slot.sequence.store(sequence + 1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    slot.handle.store(h, std::memory_order_relaxed);
    slot.type.store(entry.type, std::memory_order_relaxed);
    slot.object.store(entry.object, std::memory_order_relaxed);
    slot.flags.store(entry.flags, std::memory_order_relaxed);
    slot.access.store(entry.access, std::memory_order_relaxed);
    slot.sequence.store(sequence + 2, std::memory_order_release);
}

void HandleTable::publish(Handle h, const HandleEntry& entry) const noexcept {
    PublishedEntry& slot = published_slot(h);
    const bool free =
        slot.type.load(std::memory_order_relaxed) == HandleType::Invalid;
    if (free || slot.handle.load(std::memory_order_relaxed) == h) {
        write_slot(slot, h, entry);
    }
}

void HandleTable::withdraw(Handle h) const noexcept {
    PublishedEntry& slot = published_slot(h);
    if (slot.handle.load(std::memory_order_relaxed) == h) {
        write_slot(slot, NULL_HANDLE, HandleEntry{});
    }
}

HandleEntry HandleTable::lookup(Handle h) const {
    HandleEntry entry{};
    if (read_published(h, entry)) return entry;
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = handles_.find(h);
    if (it == handles_.end()) return HandleEntry{};
    // The handle that kept this one out of its slot may be closed by now.
    publish(h, it->second);
    return it->second;
}

void* HandleTable::get(Handle h, HandleType expected_type) const {
    const HandleEntry entry = lookup(h);
    // Check type if specified
    if (expected_type != HandleType::Invalid && entry.type != expected_type) {
        return nullptr;
    }
    return entry.object;
}

usize HandleTable::count_object(void* object, HandleType type) const {
    if (object == nullptr) return 0;
    std::lock_guard<std::mutex> lock(mutex_);
    usize count = 0;
    for (const auto& [h, entry] : handles_) {
        (void)h;
        if (entry.type == type && entry.object == object) {
            ++count;
        }
    }
    return count;
}

bool HandleTable::is_valid(Handle h) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return handles_.find(h) != handles_.end();
}

HandleType HandleTable::get_type(Handle h) const {
    return lookup(h).type;
}

const HandleEntry* HandleTable::get_entry(Handle h) const {
    std::lock_guard<std::mutex> lock(mutex_);
    
    auto it = handles_.find(h);
    if (it == handles_.end()) {
        return nullptr;
    }
    
    return &it->second;
}

u32 HandleTable::get_flags(Handle h) const {
    return lookup(h).flags;
}

u32 HandleTable::get_access(Handle h) const {
    return lookup(h).access;
}

bool HandleTable::set_flags(Handle h, u32 mask, u32 flags) {
    std::lock_guard<std::mutex> lock(mutex_);
    
    auto it = handles_.find(h);
    if (it == handles_.end()) {
        return false;
    }
    
    HandleEntry& entry = it->second;
    entry.flags = (entry.flags & ~mask) | (flags & mask);
    publish(h, entry);
    
    return true;
}

bool HandleTable::set_access(Handle h, u32 access) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = handles_.find(h);
    if (it == handles_.end()) return false;
    it->second.access = access;
    publish(h, it->second);
    return true;
}

usize HandleTable::count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return handles_.size();
}

std::vector<Handle> HandleTable::snapshot_handles() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<Handle> result;
    result.reserve(handles_.size());
    for (const auto& [handle, entry] : handles_) {
        (void)entry;
        result.push_back(handle);
    }
    return result;
}

std::vector<Handle> HandleTable::handles_with_flags(u32 flags) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<Handle> result;
    result.reserve(handles_.size());
    for (const auto& [handle, entry] : handles_) {
        if ((entry.flags & flags) == flags) result.push_back(handle);
    }
    return result;
}

bool HandleTable::empty() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return handles_.empty();
}

void HandleTable::set_close_callback(HandleCloseCallback callback) {
    std::lock_guard<std::mutex> lock(mutex_);
    close_callback_ = callback;
}

Handle HandleTable::allocate_handle_value(Handle floor) {
    // Note: mutex_ must be held by caller
    const Handle first = next_handle_;
    do {
        const Handle h = next_handle_;
        next_handle_ += HANDLE_INCREMENT;
        if (next_handle_ <= h) next_handle_ = FIRST_HANDLE;
        if (h >= floor && h != NULL_HANDLE && h != INVALID_HANDLE &&
            !handles_.contains(h) && !inherited_values_.contains(h)) return h;
    } while (next_handle_ != first);
    return NULL_HANDLE;
}

} // namespace vitreo::winapi
