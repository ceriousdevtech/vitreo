// SPDX-License-Identifier: LGPL-2.1-only
// The CreateFileW family over a host temporary directory (MfFileIo test
// double): dispositions, share modes, access checks and delete-on-close as
// CreateFileW defines them. Shared by the M1 byte-stream tests and the M5
// source / resolver / reader tests.
#pragma once

#include "winapi/media/mfplat/mf_file_io.hpp"

#include <fcntl.h>
#include <map>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace vitreo::winapi::mftest {

constexpr u32 kHostIoW32(u32 e) { return 0x80070000u | e; }

/// CreateFileW family over a host directory ("C:\" is its root).
class HostMfFileIo final : public MfFileIo {
public:
    explicit HostMfFileIo(std::string root) : m_root(std::move(root)) {}
    std::string host(const std::u16string& p) const {
        std::string s;
        for (char16_t c : p) s.push_back(c == u'\\' ? '/' : static_cast<char>(c));
        if (s.rfind("C:/", 0) == 0) s = s.substr(3);
        return m_root + "/" + s;
    }
    u32 open(Marshaler&, const std::u16string& path, u32 access, u32 share, u32 disposition, u32 attrs,
             u64& handle) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        // CreateFileW: ':' only after a drive letter (an MF "file:///" URL is
        // not a file name).
        for (usize i = 0; i < path.size(); ++i) {
            if (path[i] == u':' && i != 1) return kHostIoW32(123);  // ERROR_INVALID_NAME
        }
        const std::string h = host(path);
        const bool want_read = (access & 0x80000000u) != 0, want_write = (access & 0x40000000u) != 0;
        for (const auto& [k, o] : m_open) {
            if (o.path != h) continue;
            if ((want_read && !(o.share & 1)) || (want_write && !(o.share & 2)) || (o.read && !(share & 1)) ||
                (o.write && !(share & 2))) {
                return kHostIoW32(32);  // ERROR_SHARING_VIOLATION
            }
        }
        struct stat st;
        const bool exists = ::stat(h.c_str(), &st) == 0;
        int flags = O_RDWR;
        switch (disposition) {
            case 1: if (exists) return kHostIoW32(80); flags |= O_CREAT | O_EXCL; break;     // CREATE_NEW
            case 2: flags |= O_CREAT | O_TRUNC; break;                                 // CREATE_ALWAYS
            case 3: if (!exists) return kHostIoW32(2); break;                                 // OPEN_EXISTING
            case 4: flags |= O_CREAT; break;                                           // OPEN_ALWAYS
            case 5: if (!exists) return kHostIoW32(2); if (!want_write) return kHostIoW32(87); flags |= O_TRUNC; break;
            default: return kHostIoW32(87);
        }
        const int fd = ::open(h.c_str(), flags, 0644);
        if (fd < 0) return kHostIoW32(5);
        handle = m_next++;
        m_open[handle] = Open{fd, want_read, want_write, share, h, (attrs & 0x04000000u) != 0};
        return S_OK_HR;
    }
    u32 read_at(Marshaler& m, u64 h, GuestAddr buf, u32 n, u64 off, u32& got) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_open.find(h);
        if (it == m_open.end()) return kHostIoW32(6);
        if (!it->second.read) return kHostIoW32(5);
        std::vector<u8> b(n);
        const ssize_t r = ::pread(it->second.fd, b.data(), n, static_cast<off_t>(off));
        got = r > 0 ? static_cast<u32>(r) : 0u;
        if (got) (void)m.memory().write_bytes(buf, b.data(), got);
        return S_OK_HR;
    }
    u32 write_at(Marshaler& m, u64 h, GuestAddr buf, u32 n, u64 off, u32& put) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_open.find(h);
        if (it == m_open.end()) return kHostIoW32(6);
        if (!it->second.write) return kHostIoW32(5);
        std::vector<u8> b(n);
        if (n) (void)m.memory().read_bytes(buf, b.data(), n);
        const ssize_t r = ::pwrite(it->second.fd, b.data(), n, static_cast<off_t>(off));
        put = r > 0 ? static_cast<u32>(r) : 0u;
        return S_OK_HR;
    }
    u32 size(Marshaler&, u64 h, u64& out) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_open.find(h);
        if (it == m_open.end()) return kHostIoW32(6);
        struct stat st;
        ::fstat(it->second.fd, &st);
        out = static_cast<u64>(st.st_size);
        return S_OK_HR;
    }
    u32 set_size(Marshaler&, u64 h, u64 n) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_open.find(h);
        if (it == m_open.end()) return kHostIoW32(6);
        if (!it->second.write) return kHostIoW32(5);
        return ::ftruncate(it->second.fd, static_cast<off_t>(n)) == 0 ? S_OK_HR : kHostIoW32(112);
    }
    u32 flush(Marshaler&, u64 h) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_open.find(h);
        if (it == m_open.end()) return kHostIoW32(6);
        if (!it->second.write) return kHostIoW32(5);  // FlushFileBuffers needs GENERIC_WRITE
        ::fsync(it->second.fd);
        return S_OK_HR;
    }
    u32 last_write_time(Marshaler&, u64 h, u64& ft) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_open.count(h) == 0) return kHostIoW32(6);
        ft = 0x01D0000000000000ull;
        return S_OK_HR;
    }
    void close(Marshaler&, u64 h) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_open.find(h);
        if (it == m_open.end()) return;
        ::close(it->second.fd);
        if (it->second.del) ::unlink(it->second.path.c_str());
        m_open.erase(it);
    }
    u32 temp_directory(Marshaler&, std::u16string& dir) override {
        dir = u"C:\\tmp\\";
        return S_OK_HR;
    }
    bool exists(const std::u16string& p) const {
        struct stat st;
        return ::stat(host(p).c_str(), &st) == 0;
    }
    usize open_count() {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_open.size();
    }

private:
    struct Open { int fd; bool read; bool write; u32 share; std::string path; bool del; };
    std::string m_root;
    std::mutex m_mutex;
    std::map<u64, Open> m_open;
    u64 m_next{0x500};
};

}  // namespace vitreo::winapi::mftest
