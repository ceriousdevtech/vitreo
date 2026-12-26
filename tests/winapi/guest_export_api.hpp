// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
/// @file guest_export_api.hpp
/// @brief Call any DllExports table through its thunks at either pointer
///        width, the way a guest does, for the oracle-replay tests.

#include <gtest/gtest.h>
#include <vitreo/common.hpp>
#include <core/cpu/state/cpu_state.hpp>
#include <core/memory/guest_memory.hpp>
#include <winapi/core/marshaler.hpp>
#include <winapi/core/thunk_registry.hpp>

#include <cstdio>
#include <fstream>
#include <initializer_list>
#include <string>
#include <vector>

namespace vitreo::winapi::test {

class GuestExportApi {
public:
    explicit GuestExportApi(bool is64) : m_is64(is64) {
        m_base = is64 ? 0x200100000ULL : 0x00100000ULL;
        EXPECT_TRUE(m_memory.map_region(m_base, kData + kStack, MemoryProtection::ReadWrite).is_ok());
        if (is64) m_cpu.init_long_mode(); else m_cpu.init_protected_mode();
        m_next = m_base;
    }
    void use(DllExports exports) { m_exports = std::move(exports); }
    [[nodiscard]] bool is64() const { return m_is64; }
    [[nodiscard]] u32 ps() const { return m_is64 ? 8u : 4u; }
    [[nodiscard]] GuestMemory& memory() { return m_memory; }
    [[nodiscard]] cpu::CpuState& cpu() { return m_cpu; }
    [[nodiscard]] const ExportEntry* find(const char* name) const {
        for (const auto& e : m_exports.entries) if (e.name == name) return &e;
        return nullptr;
    }
    u64 call(const char* name, std::initializer_list<u64> args) {
        return call(name, std::vector<u64>(args));
    }
    u64 call(const char* name, const std::vector<u64>& args) {
        const ExportEntry* entry = find(name);
        EXPECT_NE(entry, nullptr) << name;
        if (entry == nullptr) return 0;
        const GuestAddr sp = m_base + kData + kStack - 0x400;
        m_cpu.set_sp(sp);
        for (usize i = 0; i < args.size(); ++i) {
            const u64 v = args[i];
            if (m_is64) {
                switch (i) {
                    case 0: m_cpu.gpr.rcx = v; break;
                    case 1: m_cpu.gpr.rdx = v; break;
                    case 2: m_cpu.gpr.r8 = v; break;
                    case 3: m_cpu.gpr.r9 = v; break;
                    default: EXPECT_TRUE(m_memory.write_u64(sp + 8 + 8 * i, v).is_ok());
                }
            } else {
                EXPECT_TRUE(m_memory.write_u32(sp + 4 + 4 * i, static_cast<u32>(v)).is_ok());
            }
        }
        m_cpu.gpr.rax = 0xBADBADBADBADull;
        Marshaler marshaler(m_memory);
        marshaler.attach_cpu(m_cpu);
        entry->handler(marshaler);
        return m_is64 ? m_cpu.gpr.rax : static_cast<u32>(m_cpu.gpr.rax);
    }
    GuestAddr alloc(usize n, usize align = 16) {
        m_next = (m_next + align - 1) / align * align;
        const GuestAddr at = m_next;
        m_next += n ? n : 1;
        EXPECT_LE(m_next, m_base + kData);
        for (usize i = 0; i < n; ++i) (void)m_memory.write_u8(at + i, 0);
        return at;
    }
    GuestAddr put(const void* data, usize n, usize align = 8) {
        const GuestAddr at = alloc(n, align);
        if (n) EXPECT_TRUE(m_memory.write_bytes(at, static_cast<const u8*>(data), n).is_ok());
        return at;
    }
    GuestAddr put(const std::vector<u8>& bytes) { return put(bytes.data(), bytes.size()); }
    GuestAddr put_wstring(const std::u16string& s) {
        std::vector<u8> b;
        for (char16_t c : s) { b.push_back(static_cast<u8>(c)); b.push_back(static_cast<u8>(c >> 8)); }
        b.push_back(0); b.push_back(0);
        return put(b);
    }
    GuestAddr put_string(const std::string& s) { return put(s.c_str(), s.size() + 1, 1); }
    u32 u32_at(GuestAddr a) { return m_memory.read_u32(a).value_or(0xFEEEFEEE); }
    u16 u16_at(GuestAddr a) { return m_memory.read_u16(a).value_or(0xFEEE); }
    u64 ptr_at(GuestAddr a) {
        return m_is64 ? m_memory.read_u64(a).value_or(0) : m_memory.read_u32(a).value_or(0);
    }
    void w32(GuestAddr a, u32 v) { EXPECT_TRUE(m_memory.write_u32(a, v).is_ok()); }
    void w16(GuestAddr a, u16 v) { EXPECT_TRUE(m_memory.write_u16(a, v).is_ok()); }
    void wptr(GuestAddr a, u64 v) {
        if (m_is64) EXPECT_TRUE(m_memory.write_u64(a, v).is_ok());
        else EXPECT_TRUE(m_memory.write_u32(a, static_cast<u32>(v)).is_ok());
    }
    std::string wstring_at(GuestAddr a) {
        std::string out;
        for (;; a += 2) {
            const u16 c = u16_at(a);
            if (c == 0 || out.size() > 4096) break;
            out.push_back(c < 0x80 ? static_cast<char>(c) : '?');
        }
        return out;
    }
    std::vector<u8> bytes_at(GuestAddr a, usize n) {
        std::vector<u8> out(n);
        if (n) EXPECT_TRUE(m_memory.read_bytes(a, out.data(), n).is_ok());
        return out;
    }

private:
    static constexpr u64 kData = 0x200000, kStack = 0x10000;
    bool m_is64;
    GuestAddr m_base{0}, m_next{0};
    GuestMemory m_memory;
    cpu::CpuState m_cpu;
    DllExports m_exports;
};

inline std::string hexs(u64 v) {
    char b[24];
    std::snprintf(b, sizeof b, "%llx", static_cast<unsigned long long>(v));
    return b;
}

/// The lines of tests/oracle_data/<name>, CR stripped.
inline std::vector<std::string> oracle_lines(const std::string& name) {
    std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) + "/" + name);
    EXPECT_TRUE(in.good()) << name;
    std::vector<std::string> lines;
    for (std::string l; std::getline(in, l);) {
        if (!l.empty() && l.back() == '\r') l.pop_back();
        lines.push_back(l);
    }
    return lines;
}

/// The oracle line whose first tab-separated field is `key` ("" if none).
inline std::string oracle_row(const std::vector<std::string>& lines, const std::string& key) {
    for (const auto& l : lines) {
        if (l.compare(0, key.size(), key) == 0 && (l.size() == key.size() || l[key.size()] == '\t')) return l;
    }
    return {};
}

} // namespace vitreo::winapi::test
