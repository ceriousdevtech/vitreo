// SPDX-License-Identifier: LGPL-2.1-only

/// @file thread_registry.cpp
/// @brief See thread_registry.hpp. One file per process,
///        `<capsule>/runtime/threads/<host pid>`, holding its thread IDs.

#include "ipc/thread_registry.hpp"

#include "ipc/process_registry.hpp"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace vitreo::ipc {

namespace {

namespace fs = std::filesystem;

std::string capsule_root() {
    const char* scope = ::getenv("VITREO_IPC_SCOPE");
    if (scope == nullptr || scope[0] == '\0') return {};
    return scope;
}

std::string threads_directory(const std::string& root) {
    return root + "/runtime/threads";
}

/// A process cannot have more live threads than this; a larger file is not a
/// thread list.
constexpr usize kMaxThreads = 1u << 16;

}  // namespace

void thread_registry_publish(const std::vector<u32>& live_thread_ids) {
    const std::string root = capsule_root();
    if (root.empty()) return;
    const std::string dir = threads_directory(root);
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) return;
    const std::string final_path = dir + "/" + std::to_string(::getpid());
    const std::string temp_path = final_path + ".tmp";
    const int fd = ::open(temp_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return;
    const usize bytes = live_thread_ids.size() * sizeof(u32);
    const bool ok = bytes == 0 ||
                    ::write(fd, live_thread_ids.data(), bytes) == static_cast<ssize_t>(bytes);
    ::close(fd);
    if (!ok || ::rename(temp_path.c_str(), final_path.c_str()) != 0) {
        (void)::unlink(temp_path.c_str());
    }
}

std::vector<PeerThread> thread_registry_peers() {
    std::vector<PeerThread> out;
    const std::string root = capsule_root();
    if (root.empty()) return out;
    const std::string dir = threads_directory(root);
    const u32 self = static_cast<u32>(::getpid());
    for (const ProcessSnapshotEntry& process : list_processes(root)) {
        if (process.host_pid == self || process.host_pid == 0 || process.pid == 0) continue;
        const std::string path = dir + "/" + std::to_string(process.host_pid);
        std::vector<u32> ids;
        const int fd = ::open(path.c_str(), O_RDONLY);
        if (fd >= 0) {
            struct stat st {};
            if (::fstat(fd, &st) == 0 && st.st_size > 0 &&
                static_cast<usize>(st.st_size) <= kMaxThreads * sizeof(u32) &&
                static_cast<usize>(st.st_size) % sizeof(u32) == 0) {
                ids.resize(static_cast<usize>(st.st_size) / sizeof(u32));
                if (::pread(fd, ids.data(), static_cast<usize>(st.st_size), 0) != st.st_size) {
                    ids.clear();
                }
            }
            ::close(fd);
        }
        if (ids.empty() && process.primary_thread_id != 0) {
            ids.push_back(process.primary_thread_id);
        }
        for (const u32 tid : ids) {
            if (tid != 0) out.push_back(PeerThread{process.pid, tid});
        }
    }
    return out;
}

}  // namespace vitreo::ipc
