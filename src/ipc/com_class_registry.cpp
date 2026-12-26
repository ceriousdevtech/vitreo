// SPDX-License-Identifier: LGPL-2.1-only
/// @file com_class_registry.cpp

#include "ipc/com_class_registry.hpp"

#include <vitreo/hash.hpp>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <cstdio>
#include <utility>
#include <vector>

#include <csignal>
#include <fcntl.h>
#include <sys/event.h>
#include <time.h>
#include <unistd.h>

namespace vitreo::ipc {

namespace fs = std::filesystem;

namespace {

constexpr u32 kRegistryMagic = 0x5654434f; // "VTCO"
constexpr u32 kRegistryVersion = 2;
constexpr u32 kRotMagic = 0x5654524f; // "VTRO"
constexpr u32 kRotVersion = 1;

struct RegistryRecord {
    u32 magic;
    u32 version;
    u32 owner_pid;
    u32 cookie;
    u64 class_object;
    u32 context;
    u32 flags;
    u32 suspended;
    u32 pointer_size;
};

static_assert(sizeof(RegistryRecord) == 40);

struct RotRecord {
    u32 magic;
    u32 version;
    u32 owner_pid;
    u32 cookie;
    u64 object;
    u32 pointer_size;
    u32 moniker_size;
};

static_assert(sizeof(RotRecord) == 32);

std::string class_id_text(const ComClassId& clsid) {
    static constexpr char hex[] = "0123456789abcdef";
    std::string result;
    result.reserve(clsid.size() * 2);
    for (const u8 byte : clsid) {
        result.push_back(hex[byte >> 4]);
        result.push_back(hex[byte & 0x0f]);
    }
    return result;
}

std::string class_directory(const std::string& capsule_root,
                            const ComClassId& clsid) {
    return capsule_root + "/runtime/com/classes/" + class_id_text(clsid);
}

u64 rot_moniker_hash(std::string_view moniker) {
    return vitreo::fnv1a64(moniker);
}

std::string rot_directory(const std::string& capsule_root,
                          std::string_view moniker) {
    char hash[17]{};
    (void)std::snprintf(hash, sizeof(hash), "%016llx",
                        static_cast<unsigned long long>(
                            rot_moniker_hash(moniker)));
    return capsule_root + "/runtime/com/rot/" + hash;
}

bool process_is_live(pid_t pid) {
    if (pid <= 0) return false;
    if (::kill(pid, 0) == 0) return true;
    return errno == EPERM;
}

class FileDescriptor {
public:
    explicit FileDescriptor(int fd) noexcept : m_fd(fd) {}
    ~FileDescriptor() { reset(-1); }
    FileDescriptor(const FileDescriptor&) = delete;
    FileDescriptor& operator=(const FileDescriptor&) = delete;

    [[nodiscard]] int get() const noexcept { return m_fd; }
    void reset(int fd) noexcept {
        if (m_fd >= 0) ::close(m_fd);
        m_fd = fd;
    }

private:
    int m_fd;
};

enum class DirectoryWatch { Failed, Ancestor, ClassDirectory };

/// Watch the class directory for entries created or renamed into it (a
/// publication is temp file + rename). Until the directory exists, watch its
/// nearest existing ancestor instead. Replacing @p watched closes the previous
/// descriptor, which drops its kqueue registration.
DirectoryWatch watch_class_directory(int queue, const std::string& directory,
                                     FileDescriptor& watched) {
    const fs::path target(directory);
    fs::path path = target;
    fs::path missing_child;
    for (;;) {
        const int fd = ::open(path.c_str(), O_EVTONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd >= 0) {
            watched.reset(fd);
            struct kevent change {};
            EV_SET(&change, static_cast<uintptr_t>(fd), EVFILT_VNODE,
                   EV_ADD | EV_CLEAR,
                   NOTE_WRITE | NOTE_EXTEND | NOTE_RENAME | NOTE_DELETE, 0,
                   nullptr);
            if (::kevent(queue, &change, 1, nullptr, 0, nullptr) != 0) {
                return DirectoryWatch::Failed;
            }
            if (path == target) return DirectoryWatch::ClassDirectory;
            // A child created between its failed open and this watch being
            // armed raised no event on the ancestor.
            std::error_code ec;
            if (!fs::exists(missing_child, ec)) return DirectoryWatch::Ancestor;
            path = target;
            continue;
        }
        if (errno != ENOENT) return DirectoryWatch::Failed;
        fs::path parent = path.parent_path();
        if (parent.empty() || parent == path) return DirectoryWatch::Failed;
        missing_child = std::move(path);
        path = std::move(parent);
    }
}

} // namespace

ComClassRegistration::ComClassRegistration(
    const std::string& capsule_root, const ComClassId& clsid, u32 cookie,
    u64 class_object, u32 context, u32 flags, u32 pointer_size,
    bool suspended) {
    if (capsule_root.empty() || cookie == 0 || class_object == 0 ||
        (pointer_size != 4 && pointer_size != 8)) {
        return;
    }

    const std::string directory = class_directory(capsule_root, clsid);
    std::error_code ec;
    fs::create_directories(directory, ec);
    if (ec) return;

    m_snapshot = ComClassSnapshot{
        static_cast<u32>(::getpid()), cookie, class_object, context, flags,
        pointer_size};
    m_path = directory + "/" + std::to_string(m_snapshot.owner_pid) + "-" +
             std::to_string(cookie);
    m_temp_path = m_path + ".tmp";
    if (!write_record(suspended)) {
        m_path.clear();
        m_temp_path.clear();
    }
}

ComClassRegistration::~ComClassRegistration() {
    if (m_path.empty()) return;
    std::error_code ec;
    fs::remove(m_path, ec);
    fs::remove(m_temp_path, ec);
}

ComClassRegistration::ComClassRegistration(
    ComClassRegistration&& other) noexcept
    : m_path(std::move(other.m_path))
    , m_temp_path(std::move(other.m_temp_path))
    , m_snapshot(other.m_snapshot) {
    other.m_path.clear();
    other.m_temp_path.clear();
}

ComClassRegistration& ComClassRegistration::operator=(
    ComClassRegistration&& other) noexcept {
    if (this == &other) return *this;
    if (!m_path.empty()) {
        std::error_code ec;
        fs::remove(m_path, ec);
        fs::remove(m_temp_path, ec);
    }
    m_path = std::move(other.m_path);
    m_temp_path = std::move(other.m_temp_path);
    m_snapshot = other.m_snapshot;
    other.m_path.clear();
    other.m_temp_path.clear();
    return *this;
}

bool ComClassRegistration::write_record(bool suspended) {
    if (m_path.empty()) return false;
    const RegistryRecord record{
        kRegistryMagic, kRegistryVersion, m_snapshot.owner_pid,
        m_snapshot.cookie, m_snapshot.class_object, m_snapshot.context,
        m_snapshot.flags, suspended ? 1u : 0u, m_snapshot.pointer_size};
    {
        std::ofstream out(m_temp_path, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out.write(reinterpret_cast<const char*>(&record), sizeof(record));
        out.close();
        if (!out) return false;
    }
    std::error_code ec;
    fs::rename(m_temp_path, m_path, ec);
    if (!ec) return true;
    fs::remove(m_path, ec);
    ec.clear();
    fs::rename(m_temp_path, m_path, ec);
    return !ec;
}

bool ComClassRegistration::set_suspended(bool suspended) {
    return write_record(suspended);
}

bool find_com_class(const std::string& capsule_root, const ComClassId& clsid,
                    u32 requested_context, ComClassSnapshot& result) {
    const std::string directory = class_directory(capsule_root, clsid);
    std::error_code ec;
    fs::directory_iterator it(directory, ec);
    if (ec) return false;

    for (const auto& item : it) {
        if (!item.is_regular_file(ec) || ec) {
            ec.clear();
            continue;
        }
        // A publisher's record before its rename; it may still be partial.
        if (item.path().extension() == ".tmp") continue;
        RegistryRecord record{};
        std::ifstream in(item.path(), std::ios::binary);
        in.read(reinterpret_cast<char*>(&record), sizeof(record));
        if (!in || record.magic != kRegistryMagic ||
            record.version != kRegistryVersion || record.owner_pid == 0 ||
            record.cookie == 0 || record.class_object == 0 ||
            (record.pointer_size != 4 && record.pointer_size != 8) ||
            !process_is_live(static_cast<pid_t>(record.owner_pid))) {
            fs::remove(item.path(), ec);
            ec.clear();
            continue;
        }
        if (record.suspended != 0 ||
            (record.context & requested_context) == 0) {
            continue;
        }
        result = ComClassSnapshot{
            record.owner_pid, record.cookie, record.class_object,
            record.context, record.flags, record.pointer_size};
        return true;
    }
    return false;
}

ComClassWait::ComClassWait() : m_queue(::kqueue()) {
    if (m_queue < 0) return;
    struct kevent change {};
    EV_SET(&change, 0, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
    if (::kevent(m_queue, &change, 1, nullptr, 0, nullptr) != 0) {
        ::close(m_queue);
        m_queue = -1;
    }
}

ComClassWait::~ComClassWait() {
    if (m_queue >= 0) ::close(m_queue);
}

void ComClassWait::wake() noexcept {
    if (m_queue < 0) return;
    struct kevent change {};
    EV_SET(&change, 0, EVFILT_USER, 0, NOTE_TRIGGER, 0, nullptr);
    (void)::kevent(m_queue, &change, 1, nullptr, 0, nullptr);
}

ComClassWaitResult ComClassWait::wait(
    const std::string& capsule_root, const ComClassId& clsid,
    u32 requested_context, pid_t server_pid,
    std::chrono::milliseconds timeout,
    const std::function<bool()>& cancelled, ComClassSnapshot& result) {
    if (capsule_root.empty() || m_queue < 0) return ComClassWaitResult::Failed;

    // Both watches are armed before the first lookup, so a publication or an
    // exit between the lookup and kevent() is still delivered.
    const std::string directory = class_directory(capsule_root, clsid);
    FileDescriptor watched(-1);
    DirectoryWatch watch = watch_class_directory(m_queue, directory, watched);
    if (watch == DirectoryWatch::Failed) return ComClassWaitResult::Failed;

    bool server_exited = false;
    if (server_pid > 0) {
        struct kevent change {};
        EV_SET(&change, static_cast<uintptr_t>(server_pid), EVFILT_PROC,
               EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, nullptr);
        if (::kevent(m_queue, &change, 1, nullptr, 0, nullptr) != 0) {
            if (errno != ESRCH) return ComClassWaitResult::Failed;
            server_exited = true;
        }
    }

    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
        if (cancelled && cancelled()) return ComClassWaitResult::Cancelled;
        if (find_com_class(capsule_root, clsid, requested_context, result)) {
            return ComClassWaitResult::Found;
        }
        if (server_exited) return ComClassWaitResult::ServerExited;

        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) return ComClassWaitResult::TimedOut;
        const auto remaining =
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                deadline - now).count();
        timespec wait_time{};
        wait_time.tv_sec = static_cast<time_t>(remaining / 1000000000);
        wait_time.tv_nsec = static_cast<long>(remaining % 1000000000);

        struct kevent events[3]{};
        const int count = ::kevent(m_queue, nullptr, 0, events, 3, &wait_time);
        if (count < 0) {
            if (errno == EINTR) continue;
            return ComClassWaitResult::Failed;
        }
        bool rewatch = false;
        for (int i = 0; i < count; ++i) {
            if (events[i].filter == EVFILT_PROC) {
                server_exited = true;
            } else if (events[i].filter == EVFILT_VNODE &&
                       (watch == DirectoryWatch::Ancestor ||
                        (events[i].fflags & (NOTE_DELETE | NOTE_RENAME)) != 0)) {
                rewatch = true;
            }
        }
        if (rewatch) {
            watch = watch_class_directory(m_queue, directory, watched);
            if (watch == DirectoryWatch::Failed) {
                return ComClassWaitResult::Failed;
            }
        }
    }
}

ComClassWaitResult wait_for_com_class(
    const std::string& capsule_root, const ComClassId& clsid,
    u32 requested_context, pid_t server_pid,
    std::chrono::milliseconds timeout, ComClassSnapshot& result) {
    ComClassWait wait;
    return wait.wait(capsule_root, clsid, requested_context, server_pid,
                     timeout, {}, result);
}

RotObjectRegistration::RotObjectRegistration(
    const std::string& capsule_root, std::string_view moniker, u32 cookie,
    u64 object, u32 pointer_size) {
    if (capsule_root.empty() || moniker.empty() || cookie == 0 || object == 0 ||
        (pointer_size != 4 && pointer_size != 8) ||
        moniker.size() > 0x10000u) {
        return;
    }
    const std::string directory = rot_directory(capsule_root, moniker);
    std::error_code ec;
    fs::create_directories(directory, ec);
    if (ec) return;

    m_path = directory + "/" + std::to_string(::getpid()) + "-" +
             std::to_string(cookie);
    m_temp_path = m_path + ".tmp";
    const RotRecord record{
        kRotMagic, kRotVersion, static_cast<u32>(::getpid()), cookie, object,
        pointer_size, static_cast<u32>(moniker.size())};
    {
        std::ofstream out(m_temp_path, std::ios::binary | std::ios::trunc);
        if (!out) {
            m_path.clear();
            m_temp_path.clear();
            return;
        }
        out.write(reinterpret_cast<const char*>(&record), sizeof(record));
        out.write(moniker.data(), static_cast<std::streamsize>(moniker.size()));
        out.close();
        if (!out) {
            fs::remove(m_temp_path, ec);
            m_path.clear();
            m_temp_path.clear();
            return;
        }
    }
    fs::rename(m_temp_path, m_path, ec);
    if (ec) {
        fs::remove(m_path, ec);
        ec.clear();
        fs::rename(m_temp_path, m_path, ec);
    }
    if (ec) {
        fs::remove(m_temp_path, ec);
        m_path.clear();
        m_temp_path.clear();
    }
}

RotObjectRegistration::~RotObjectRegistration() {
    if (m_path.empty()) return;
    std::error_code ec;
    fs::remove(m_path, ec);
    fs::remove(m_temp_path, ec);
}

bool find_rot_object(const std::string& capsule_root, std::string_view moniker,
                     RotObjectSnapshot& result) {
    if (capsule_root.empty() || moniker.empty()) return false;
    const std::string directory = rot_directory(capsule_root, moniker);
    std::error_code ec;
    fs::directory_iterator it(directory, ec);
    if (ec) return false;

    for (const auto& item : it) {
        if (!item.is_regular_file(ec) || ec) {
            ec.clear();
            continue;
        }
        // A publisher's record before its rename; it may still be partial.
        if (item.path().extension() == ".tmp") continue;
        RotRecord record{};
        std::ifstream in(item.path(), std::ios::binary);
        in.read(reinterpret_cast<char*>(&record), sizeof(record));
        if (!in || record.magic != kRotMagic ||
            record.version != kRotVersion || record.owner_pid == 0 ||
            record.cookie == 0 || record.object == 0 ||
            (record.pointer_size != 4 && record.pointer_size != 8) ||
            record.moniker_size == 0 || record.moniker_size > 0x10000u ||
            !process_is_live(static_cast<pid_t>(record.owner_pid))) {
            fs::remove(item.path(), ec);
            ec.clear();
            continue;
        }
        std::string published(record.moniker_size, '\0');
        in.read(published.data(),
                static_cast<std::streamsize>(published.size()));
        if (!in || published != moniker) continue;
        result = RotObjectSnapshot{
            record.owner_pid, record.cookie, record.object,
            record.pointer_size};
        return true;
    }
    return false;
}

} // namespace vitreo::ipc
