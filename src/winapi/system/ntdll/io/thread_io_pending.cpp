// SPDX-License-Identifier: LGPL-2.1-only
/// @file thread_io_pending.cpp
/// @brief Per-thread outstanding-I/O counts (see thread_io_pending.hpp).

#include "winapi/system/ntdll/io/thread_io_pending.hpp"

#include "winapi/system/ntdll/thread/thread.hpp"

#include <mutex>
#include <unordered_map>

namespace vitreo::winapi::inline ntdll {

namespace {

struct Counts {
    std::mutex mutex;
    std::unordered_map<u32, u32> by_thread;
};

Counts& counts() {
    static Counts* instance = new Counts();  // outlives every static destructor
    return *instance;
}

} // namespace

IoPendingMark::IoPendingMark(u32 thread_id) noexcept : m_thread_id(thread_id) {
    auto& c = counts();
    std::lock_guard lock(c.mutex);
    ++c.by_thread[m_thread_id];
}

IoPendingMark::~IoPendingMark() {
    auto& c = counts();
    std::lock_guard lock(c.mutex);
    const auto it = c.by_thread.find(m_thread_id);
    if (it == c.by_thread.end()) return;
    if (--it->second == 0) c.by_thread.erase(it);
}

IoPendingToken io_pending_for_thread(u32 thread_id) {
    if (thread_id == 0) return nullptr;
    return std::make_shared<IoPendingMark>(thread_id);
}

IoPendingToken io_pending_for_current_thread() {
    return io_pending_for_thread(ThreadManager::get_current_thread_id_static());
}

IoPendingScope::IoPendingScope() : m_token(io_pending_for_current_thread()) {}

u32 io_pending_count(u32 thread_id) noexcept {
    auto& c = counts();
    std::lock_guard lock(c.mutex);
    const auto it = c.by_thread.find(thread_id);
    return it == c.by_thread.end() ? 0u : it->second;
}

} // namespace vitreo::winapi::ntdll
