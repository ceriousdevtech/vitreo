#pragma once

/// @file wine_staples_test_support.hpp
/// @brief Shared pieces of the wine-staples export tests: a guest-call
///        fixture for either bitness and a reader for the oracle probes'
///        "name ret=<hex> err=<hex>" lines
///        (tools/oracle_probe/wine_staples_misc_probe.c and friends).

#include <gtest/gtest.h>

#include <core/cpu/state/cpu_state.hpp>
#include <core/memory/guest_memory.hpp>
#include <winapi/core/marshaler.hpp>
#include <winapi/core/thunk_registry.hpp>
#include <winapi/system/ntdll/error/error.hpp>

#include <cstdlib>
#include <fstream>
#include <initializer_list>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace vitreo::wine_staples_test {

using namespace vitreo::winapi;

inline ExportEntry* find_export(DllExports& exports, std::string_view name) {
    for (auto& e : exports.entries) {
        if (e.name == name) return &e;
    }
    return nullptr;
}

/// One stdcall (x86) or Microsoft x64 call into an export handler.
struct GuestCall {
    static constexpr GuestAddr kData = 0x100000;
    static constexpr u64 kDataSize = 0x80000;
    static constexpr GuestAddr kStack = 0x200000;

    GuestMemory memory;
    cpu::CpuState cpu;
    Marshaler m{memory};
    bool is64 = false;
    GuestAddr cursor = kData;

    void setup(bool x64) {
        is64 = x64;
        ASSERT_TRUE(memory.map_region(kData, kDataSize, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory.map_region(kStack, 0x10000, MemoryProtection::ReadWrite).is_ok());
        if (x64) cpu.init_long_mode(); else cpu.init_protected_mode();
        cpu.gpr.rsp = kStack + 0x8000;
        m.attach_cpu(cpu);
    }

    /// Reserve @p size zeroed bytes of guest data (16-byte aligned).
    GuestAddr alloc(u64 size) {
        const GuestAddr at = cursor;
        cursor += (size + 15) & ~u64{15};
        std::vector<u8> zeros(size, 0);
        if (size) (void)memory.write_bytes(at, zeros.data(), size);
        return at;
    }
    GuestAddr bytes(const void* data, u64 size) {
        const GuestAddr at = alloc(size);
        (void)memory.write_bytes(at, static_cast<const u8*>(data), size);
        return at;
    }
    GuestAddr wstr(std::u16string_view s) {
        std::vector<u16> units(s.begin(), s.end());
        units.push_back(0);
        return bytes(units.data(), units.size() * 2);
    }
    GuestAddr str(std::string_view s) {
        std::string z(s);
        return bytes(z.c_str(), z.size() + 1);
    }
    u32 u32_at(GuestAddr a) { return memory.read_u32(a).value(); }
    u64 ptr_at(GuestAddr a) { return is64 ? memory.read_u64(a).value() : memory.read_u32(a).value(); }
    void put_ptr(GuestAddr a, u64 v) {
        if (is64) (void)memory.write_u64(a, v); else (void)memory.write_u32(a, static_cast<u32>(v));
    }

    void set_args(std::initializer_list<u64> args) {
        usize i = 0;
        for (u64 v : args) {
            if (is64) {
                switch (i) {
                    case 0: cpu.gpr.rcx = v; break;
                    case 1: cpu.gpr.rdx = v; break;
                    case 2: cpu.gpr.r8 = v; break;
                    case 3: cpu.gpr.r9 = v; break;
                    default: (void)memory.write_u64(cpu.gpr.rsp + 0x28 + 8 * (i - 4), v); break;
                }
            } else {
                (void)memory.write_u32(cpu.gpr.rsp + 4 + 4 * i, static_cast<u32>(v));
            }
            ++i;
        }
    }

    /// Call @p e with the last error primed to 0xDEAD, as the probes do.
    u64 call(ExportEntry& e, std::initializer_list<u64> args) {
        set_args(args);
        set_last_error(0xDEAD);
        e.handler(m);
        return is64 ? cpu.gpr.rax : (cpu.gpr.rax & 0xFFFFFFFFull);
    }
};

/// "name ret=<hex> err=<hex> ..." lines of an oracle .expected file, keyed
/// "<section>/<name>" where <section> is the text after the last "-- ".
class OracleLines {
public:
    static OracleLines load(const std::string& file) {
        OracleLines o;
        std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) + "/" + file);
        std::string line, section;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.rfind("-- ", 0) == 0) {
                section = line.substr(3);
                continue;
            }
            std::istringstream ss(line);
            std::string name;
            ss >> name;
            std::map<std::string, std::string> fields;
            std::string kv;
            while (ss >> kv) {
                const auto eq = kv.find('=');
                if (eq != std::string::npos) fields[kv.substr(0, eq)] = kv.substr(eq + 1);
            }
            if (!fields.empty()) {
                o.rows_.push_back(Row{section, name, fields});
                o.lines_[section + "/" + name] = std::move(fields);
            }
        }
        o.loaded_ = !o.lines_.empty();
        return o;
    }
    [[nodiscard]] bool loaded() const { return loaded_; }
    /// The hex field @p key of line @p name, or nullopt.
    [[nodiscard]] std::optional<u64> field(const std::string& name, const std::string& key) const {
        auto it = lines_.find(name);
        if (it == lines_.end()) return std::nullopt;
        auto f = it->second.find(key);
        if (f == it->second.end()) return std::nullopt;
        return std::strtoull(f->second.c_str(), nullptr, 16);
    }
    [[nodiscard]] u64 ret(const std::string& name) const { return field(name, "ret").value_or(~0ull); }
    [[nodiscard]] u32 err(const std::string& name) const {
        return static_cast<u32>(field(name, "err").value_or(~0ull));
    }

    struct Row {
        std::string section, name;
        std::map<std::string, std::string> fields;
        [[nodiscard]] u64 hex(const std::string& key) const {
            auto f = fields.find(key);
            return f == fields.end() ? ~0ull : std::strtoull(f->second.c_str(), nullptr, 16);
        }
    };
    /// Every line, in file order (lines that repeat a name included).
    [[nodiscard]] const std::vector<Row>& rows() const { return rows_; }

private:
    std::map<std::string, std::map<std::string, std::string>> lines_;
    std::vector<Row> rows_;
    bool loaded_ = false;
};

}  // namespace vitreo::wine_staples_test
