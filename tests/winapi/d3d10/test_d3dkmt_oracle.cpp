// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_d3dkmt_oracle.cpp
/// @brief D3DKMTOpenAdapterFromHdc / QueryAdapterInfo / CloseAdapter of
/// d3d10core.dll, d3d10_1core.dll and gdi32.dll, replayed against
/// tests/oracle_data/d3dkmt_pair_probe{32,64}.expected and
/// d3dkmt_core_query_probe{32,64}.expected (tools/oracle_probe/). Each test
/// prints the probe's own lines from Vitreo's exports and compares them with
/// the recorded ones.

#include "winapi/graphics/d3d11/d3d11.hpp"
#include "winapi/graphics/gdi32/gdi32_registration_internal.hpp"
#include "winapi/common/display_device_identity.hpp"
#include "winapi/common/locally_unique_id.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/object/handle.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <regex>
#include <string>
#include <utility>
#include <vector>

namespace vitreo::winapi {
namespace {

constexpr GuestAddr REGION = 0x10000;
constexpr GuestAddr STACK = 0x1F000;
constexpr GuestAddr OPEN = 0x11000;
constexpr GuestAddr QUERY = 0x11100;
constexpr GuestAddr CLOSE = 0x11200;
constexpr GuestAddr DATA = 0x12000;
constexpr u32 FILL = 0xCCCCCCCCu;

std::string format(const char* fmt, ...) {
    std::array<char, 512> text{};
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(text.data(), text.size(), fmt, args);
    va_end(args);
    return text.data();
}

std::string hex(const std::vector<u8>& bytes) {
    std::string text;
    for (const u8 byte : bytes) text += format("%02x", byte);
    return text;
}

std::vector<std::string> expected_lines(const char* probe, bool is64) {
    const auto path = std::filesystem::path(__FILE__).parent_path() /
                      "../../oracle_data" /
                      (std::string(probe) + (is64 ? "64" : "32") +
                       ".expected");
    std::ifstream file(path);
    EXPECT_TRUE(file.is_open()) << path;
    std::vector<std::string> lines;
    for (std::string line; std::getline(file, line);) {
        if (line.ends_with('\r')) line.pop_back();
        lines.push_back(line);
    }
    return lines;
}

struct Dll {
    const char* name;
    DllExports exports;
    const ExportEntry* find(const char* api) const {
        for (const auto& entry : exports.entries) {
            if (entry.name == api) return &entry;
        }
        return nullptr;
    }
};

/// What a call left behind: its NTSTATUS, or the access violation it raised.
struct Outcome {
    u32 status = 0;
    bool faulted = false;
    bool fault_write = false;
    u64 fault_address = 0;
};

class D3dkmtOracle : public ::testing::TestWithParam<bool> {
protected:
    void SetUp() override {
        ASSERT_TRUE(memory.map_region(REGION, 0x10000,
                                      MemoryProtection::ReadWrite).is_ok());
        dlls[1].exports = create_d3d10core_thunks(false);
        dlls[2].exports = create_d3d10core_thunks(true);
        hdc = gdi.get_dc(0);
        ASSERT_NE(hdc, 0u);
        add_gdi32_d3dkmt_exports(dlls[0].exports, gdi, [] { return "Test adapter"; });
    }

    [[nodiscard]] bool is64() const { return GetParam(); }
    [[nodiscard]] u32 ptr_size() const { return is64() ? 8u : 4u; }

    Outcome call(const Dll& dll, const char* api, GuestAddr arg) {
        const ExportEntry* entry = dll.find(api);
        EXPECT_NE(entry, nullptr) << dll.name << "!" << api;
        if (entry == nullptr) return {};
        cpu::CpuState cpu;
        if (is64()) {
            cpu.init_long_mode();
            cpu.gpr.rcx = arg;
            cpu.gpr.rsp = STACK;
        } else {
            cpu.init_protected_mode();
            cpu.set_sp(STACK);
            EXPECT_TRUE(memory.write_u32(STACK + 4, static_cast<u32>(arg))
                            .is_ok());
        }
        cpu.gpr.rax = 0xDEADBEEFu;
        Marshaler m(memory);
        m.attach_cpu(cpu);
        entry->handler(m);
        Outcome outcome;
        outcome.status = static_cast<u32>(cpu.gpr.rax);
        if (cpu.pending_raise.active) {
            EXPECT_EQ(cpu.pending_raise.code, 0xC0000005u);
            outcome.faulted = true;
            outcome.fault_write = cpu.pending_raise.args[0] != 0;
            outcome.fault_address = cpu.pending_raise.args[1];
        }
        return outcome;
    }

    void fill(GuestAddr at, usize size) {
        const std::vector<u8> bytes(size, 0xCC);
        ASSERT_TRUE(memory.write_bytes(at, bytes.data(), bytes.size()).is_ok());
    }

    std::vector<u8> bytes(GuestAddr at, usize size) {
        std::vector<u8> out(size);
        EXPECT_TRUE(memory.read_bytes(at, out.data(), out.size()).is_ok());
        return out;
    }

    /// D3DKMT_OPENADAPTERFROMHDC: hDc, then hAdapter, AdapterLuid and
    /// VidPnSourceId.
    [[nodiscard]] u32 open_size() const { return ptr_size() + 16; }
    [[nodiscard]] GuestAddr open_field(u32 offset) const {
        return OPEN + ptr_size() + offset;
    }

    struct Opened {
        u32 status, handle, luid_low, luid_high, vidpn;
    };
    Opened open(const Dll& dll, u64 dc) {
        fill(OPEN, open_size());
        if (is64()) {
            EXPECT_TRUE(memory.write_u64(OPEN, dc).is_ok());
        } else {
            EXPECT_TRUE(memory.write_u32(OPEN, static_cast<u32>(dc)).is_ok());
        }
        const Outcome outcome = call(dll, "D3DKMTOpenAdapterFromHdc", OPEN);
        EXPECT_FALSE(outcome.faulted);
        return {outcome.status, memory.read_u32(open_field(0)).value(),
                memory.read_u32(open_field(4)).value(),
                memory.read_u32(open_field(8)).value(),
                memory.read_u32(open_field(12)).value()};
    }

    /// D3DKMT_QUERYADAPTERINFO: hAdapter, Type, pPrivateDriverData,
    /// PrivateDriverDataSize.
    Outcome query(const Dll& dll, u32 handle, u32 type, GuestAddr data,
                  u32 size) {
        EXPECT_TRUE(memory.write_u32(QUERY, handle).is_ok());
        EXPECT_TRUE(memory.write_u32(QUERY + 4, type).is_ok());
        if (is64()) {
            EXPECT_TRUE(memory.write_u64(QUERY + 8, data).is_ok());
            EXPECT_TRUE(memory.write_u32(QUERY + 16, size).is_ok());
        } else {
            EXPECT_TRUE(memory.write_u32(QUERY + 8, static_cast<u32>(data))
                            .is_ok());
            EXPECT_TRUE(memory.write_u32(QUERY + 12, size).is_ok());
        }
        return call(dll, "D3DKMTQueryAdapterInfo", QUERY);
    }

    u32 close(const Dll& dll, u32 handle) {
        EXPECT_TRUE(memory.write_u32(CLOSE, handle).is_ok());
        return call(dll, "D3DKMTCloseAdapter", CLOSE).status;
    }

    /// The lines of @p expected that start with one of @p prefixes.
    static std::vector<std::string> select(
        const std::vector<std::string>& expected,
        std::initializer_list<const char*> prefixes) {
        std::vector<std::string> out;
        for (const auto& line : expected) {
            for (const char* prefix : prefixes) {
                if (line.starts_with(prefix)) {
                    out.push_back(line);
                    break;
                }
            }
        }
        return out;
    }

    static void compare(const std::vector<std::string>& expected,
                        const std::vector<std::string>& actual) {
        ASSERT_EQ(actual.size(), expected.size());
        for (usize i = 0; i < expected.size(); ++i) {
            EXPECT_EQ(actual[i], expected[i]) << "line " << i;
        }
    }

    GuestMemory memory;
    HandleTable handles;
    GdiManager gdi{handles};
    Handle hdc = 0;
    std::array<Dll, 3> dlls{{{"gdi32.dll", {}},
                             {"d3d10core.dll", {}},
                             {"d3d10_1core.dll", {}}}};
};

// d3dkmt_pair_probe: each DLL's handle through every DLL's QueryAdapterInfo
// and CloseAdapter. The DXGI adapter list is Vitreo's single adapter.
TEST_P(D3dkmtOracle, PairProbeReplays) {
    const auto expected = expected_lines("d3dkmt_pair_probe", is64());
    std::vector<std::string> actual;
    for (const Dll& dll : dlls) {
        actual.push_back(format(
            "dll %-12s loaded=1 open=%d query=%d close=%d", dll.name,
            dll.find("D3DKMTOpenAdapterFromHdc") != nullptr,
            dll.find("D3DKMTQueryAdapterInfo") != nullptr,
            dll.find("D3DKMTCloseAdapter") != nullptr));
    }
    std::array<std::array<Opened, 2>, 3> opened{};
    for (usize d = 0; d < dlls.size(); ++d) {
        opened[d][0] = open(dlls[d], hdc);
        opened[d][1] = open(dlls[d], hdc);
    }
    const auto same_luid = [](const Opened& a, const Opened& b) {
        return a.luid_low == b.luid_low && a.luid_high == b.luid_high;
    };
    const auto dxgi_index = [](const Opened& o) {
        return o.luid_low == display_device_identity::ADAPTER_LUID_LOW &&
                       o.luid_high == display_device_identity::ADAPTER_LUID_HIGH
                   ? 0
                   : -1;
    };
    for (usize d = 1; d < dlls.size(); ++d) {
        const Opened& o = opened[d][0];
        actual.push_back(format(
            "open %-12s st=0x%08x second_st=0x%08x hAdapter_nonzero=%d "
            "second_same_handle=%d second_same_luid=%d luid_eq_dxgi=%d "
            "luid_dxgi_index=%d luid_eq_gdi32=%d vidpn=%u",
            dlls[d].name, o.status, opened[d][1].status, o.handle != 0,
            o.handle == opened[d][1].handle, same_luid(o, opened[d][1]),
            dxgi_index(o) == 0, dxgi_index(o), same_luid(o, opened[0][0]),
            o.vidpn));
    }

    static constexpr struct { u32 type, size; const char* name; } kTypes[] = {
        {1, 4 + 260 * 2, "UMDRIVERNAME"}, {4, 16, "ADAPTERGUID"},
        {6, 12, "ADAPTERADDRESS"}, {11, 4, "CHECKDRIVERUPDATESTATUS"},
        {13, 4, "DRIVERVERSION"},
    };
    const auto query_rows = [&](const Dll& via, const char* owner,
                                u32 handle) {
        for (const auto& t : kTypes) {
            fill(DATA, 1024);
            if (t.type == 1) ASSERT_TRUE(memory.write_u32(DATA, 1).is_ok());
            const u32 st = query(via, handle, t.type, DATA, t.size).status;
            const auto data = bytes(DATA, t.size);
            bool written = false;
            for (u32 i = t.type == 1 ? 4 : 0; i < t.size; ++i) {
                written |= data[i] != 0xCC;
            }
            std::string line = format(
                "query handle=%-12s via=%-12s type=%-2u %-24s st=0x%08x "
                "written=%d",
                owner, via.name, t.type, t.name, st, written);
            if (st == 0 && t.type == 1) {
                std::string file;
                for (u32 i = 4; i + 1 < t.size; i += 2) {
                    const u16 c = static_cast<u16>(data[i] | data[i + 1] << 8);
                    if (c == 0) break;
                    if (c == '\\') file.clear();
                    else file.push_back(c < 0x80 ? static_cast<char>(c) : '?');
                }
                line += " file=" + file;
            } else if (st == 0 && t.type != 4) {
                line += " value=" + hex(data);
            }
            actual.push_back(line);
        }
    };
    for (usize d = 0; d < dlls.size(); ++d) {
        for (usize v = 0; v < dlls.size(); ++v) {
            query_rows(dlls[v], dlls[d].name, opened[d][0].handle);
        }
    }
    for (const Dll& via : dlls) query_rows(via, "bogus", 0x00ABC123u);

    for (usize d = 0; d < dlls.size(); ++d) {
        for (int k = 0; k < 2; ++k) {
            for (int v = 2; v >= 0; --v) {
                actual.push_back(format(
                    "close handle=%-12s#%d via=%-12s st=0x%08x", dlls[d].name,
                    k, dlls[v].name, close(dlls[v], opened[d][k].handle)));
            }
        }
    }
    for (const Dll& via : dlls) {
        actual.push_back(format("close handle=bogus        via=%-12s st=0x%08x",
                                via.name, close(via, 0x00ABC123u)));
    }

    compare(select(expected, {"dll ", "open d3d10", "query ", "close "}), actual);

    // The oracle's display output belongs to a different DXGI adapter than
    // the GDI DC. Vitreo presents both through its one display adapter.
    const auto gdi32_row = select(expected, {"open gdi32.dll"});
    ASSERT_EQ(gdi32_row.size(), 1u);
    std::smatch match;
    ASSERT_TRUE(std::regex_search(
        gdi32_row[0], match,
        std::regex(R"(st=(\S+) second_st=(\S+) hAdapter_nonzero=(\d) )"
                   R"(second_same_handle=(\d) second_same_luid=(\d) )"
                   R"(luid_eq_dxgi=\d luid_dxgi_index=(-?\d+) )"
                   R"(luid_eq_gdi32=(\d) vidpn=(\d+))")));
    const Opened& g = opened[0][0];
    EXPECT_EQ(format("0x%08x", g.status), match[1].str());
    EXPECT_EQ(format("0x%08x", opened[0][1].status), match[2].str());
    EXPECT_EQ(std::to_string(g.handle != 0), match[3].str());
    EXPECT_EQ(std::to_string(g.handle == opened[0][1].handle), match[4].str());
    EXPECT_EQ(std::to_string(same_luid(g, opened[0][1])), match[5].str());
    EXPECT_GE(std::stoi(match[6].str()), 0);
    EXPECT_GE(dxgi_index(g), 0);
    EXPECT_EQ(std::to_string(same_luid(g, opened[0][0])), match[7].str());
    EXPECT_EQ(std::to_string(g.vidpn), match[8].str());
}

TEST_P(D3dkmtOracle, GdiQueryProbeReplays) {
    const Dll& dll = dlls[0];
    std::vector<std::string> actual;
    const auto invalid_open = [&](const char* label, u64 dc) {
        const Opened state = open(dll, dc);
        actual.push_back(format("open %s st=%08x adapter=%08x luid=%08x:%08x source=%08x",
            label, state.status, state.handle, state.luid_high, state.luid_low, state.vidpn));
    };
    const auto outcome = [&](std::string label, const Outcome& result) {
        label += result.faulted
            ? format(" fault=%u:%llx", result.fault_write,
                     static_cast<unsigned long long>(result.fault_address))
            : format(" st=%08x", result.status);
        actual.push_back(std::move(label));
    };
    invalid_open("zero_dc", 0);
    invalid_open("bad_dc", 0x12345678);
    const auto memory_dc = gdi.create_compatible_dc(hdc);
    ASSERT_NE(memory_dc, 0u);
    const auto memory_adapter = open(dll, memory_dc);
    actual.push_back(format("open memory_dc st=%08x written=%d",
                           memory_adapter.status, memory_adapter.handle != FILL));
    EXPECT_EQ(close(dll, memory_adapter.handle), 0u);
    outcome("open null_struct", call(dll, "D3DKMTOpenAdapterFromHdc", 0));
    outcome("query null_struct", call(dll, "D3DKMTQueryAdapterInfo", 0));
    outcome("close null_struct", call(dll, "D3DKMTCloseAdapter", 0));

    const auto a = open(dll, hdc);
    const auto b = open(dll, hdc);
    ASSERT_EQ(a.status, 0u);
    ASSERT_EQ(b.status, 0u);
    const auto query_row = [&](u32 handle, u32 type, u32 size, u32 version,
                               std::string_view label) {
        constexpr usize buffer_size = 1024;
        fill(DATA, buffer_size);
        const usize offset = label == "unaligned" ? 1 : 0;
        if (type == 1) ASSERT_TRUE(memory.write_u32(DATA + offset, version).is_ok());
        const GuestAddr ptr = label == "null" ? 0 : label == "bad" ? 0x100 : DATA + offset;
        const auto result = query(dll, handle, type, ptr, size);
        EXPECT_FALSE(result.faulted);
        const usize start = offset + (type == 1 ? sizeof(version) : 0);
        const auto output = bytes(DATA + start, buffer_size - start);
        usize count = 0;
        usize last = 0;
        for (usize i = 0; i < output.size(); ++i) {
            if (output[i] == 0xCC) continue;
            ++count;
            last = i;
        }
        std::string row = format(
            "query type=%u size=%u version=%u data=%.*s st=%08x written=%zu last=%zu",
            type, size, version, static_cast<int>(label.size()), label.data(),
            result.status, count, last);
        if (count && type == 1) {
            row += " name=";
            for (usize i = 0; i + 1 < output.size(); i += 2) {
                const u32 unit = output[i] | (u32{output[i + 1]} << 8);
                if (unit == 0 || unit == 0xCCCCu) break;
                row += unit < 0x80 ? static_cast<char>(unit) : '?';
            }
        }
        if (count && (type == 6 || type == 11 || type == 13)) {
            row += " value=" + hex(bytes(DATA + start, last + 1));
        }
        actual.push_back(std::move(row));
    };

    constexpr std::array types{std::pair{1u, 524u}, std::pair{4u, 16u},
                               std::pair{6u, 12u}, std::pair{11u, 4u},
                               std::pair{13u, 4u}};
    for (const auto [type, size] : types) {
        for (const u32 candidate : {0u, size - 1, size, size + 1}) {
            query_row(a.handle, type, candidate, 1, "valid");
        }
        for (const auto* label : {"null", "bad", "unaligned"}) {
            query_row(a.handle, type, size, 1, label);
        }
    }
    for (const u32 version : {0u, 2u, 3u, 4u, 5u, 6u, 7u}) {
        query_row(a.handle, 1, 524, version, "valid");
    }
    ASSERT_EQ(query(dll, a.handle, 4, DATA, 16).status, 0u);
    const auto first_guid = bytes(DATA, 16);
    ASSERT_EQ(query(dll, b.handle, 4, DATA, 16).status, 0u);
    actual.push_back(format("guid stable=%d", first_guid == bytes(DATA, 16)));
    actual.push_back(format("close live st=%08x", close(dll, a.handle)));
    actual.push_back(format("close twice st=%08x", close(dll, a.handle)));
    query_row(a.handle, 6, 12, 1, "valid");
    query_row(b.handle, 6, 12, 1, "valid");
    EXPECT_EQ(close(dll, b.handle), 0u);

    compare(select(expected_lines("d3dkmt_gdi_query_probe", is64()),
                   {"open ", "query ", "close ", "guid "}), actual);
}


// d3dkmt_core_query_probe: the core DLLs' exports byte for byte.
TEST_P(D3dkmtOracle, CoreQueryProbeReplays) {
    const auto expected = expected_lines("d3dkmt_core_query_probe", is64());
    std::vector<std::string> actual;
    for (usize d = 1; d < dlls.size(); ++d) {
        const Dll& dll = dlls[d];
        const std::string module_path =
            std::string("C:\\Windows\\System32\\") + dll.name;

        for (int dc = 0; dc < 2; ++dc) {
            const u64 before = allocate_locally_unique_id();
            const Opened o = open(dll, dc ? 0x12340000u : 0);
            const u64 after = allocate_locally_unique_id();
            const char* hdc = dc ? "bogus" : "NULL ";
            actual.push_back(format(
                "open %-15s hDc=%s st=0x%08x hAdapter=0x%08x "
                "luid_high=0x%08x vidpn=0x%08x size=%u "
                "luid_is_next_allocated=%d next_allocation_follows=%d",
                dll.name, hdc, o.status, o.handle, o.luid_high, o.vidpn,
                open_size(),
                (before >> 32) == 0 && o.luid_low == static_cast<u32>(before) + 1,
                static_cast<u32>(after) == o.luid_low + 1));
            ASSERT_TRUE(memory.write_u32(open_field(4), 0).is_ok());
            actual.push_back(format("open %-15s hDc=%s bytes(luid_low zeroed)=",
                                    dll.name, hdc) +
                             hex(bytes(OPEN, open_size())));
        }

        for (const u32 version : {0u, 1u, 2u, 3u, 99u}) {
            fill(DATA, 1100);
            ASSERT_TRUE(memory.write_u32(DATA, version).is_ok());
            const u32 st = query(dll, 0xF0F, 1, DATA, 4 + 260 * 2).status;
            const auto data = bytes(DATA, 1100);
            std::string path;
            for (usize i = 4; path.size() < 260; i += 2) {
                const u16 c = static_cast<u16>(data[i] | data[i + 1] << 8);
                if (c == 0 || c == 0xCCCC) break;
                path.push_back(c < 0x80 ? static_cast<char>(c) : '?');
            }
            const usize past = 4 + (path.size() + 1) * 2;
            usize rest_cc = 0, rest_zero = 0;
            for (usize i = past; i < 4 + 260 * 2; ++i) {
                rest_cc += data[i] == 0xCC;
                rest_zero += data[i] == 0;
            }
            bool beyond = false;
            for (usize i = 4 + 260 * 2; i < data.size(); ++i) {
                beyond |= data[i] != 0xCC;
            }
            std::string line = format(
                "umd %-15s version_in=%-2u st=0x%08x version_out=0x%08x "
                "eq_module_path=%d len=%u rest_cc=%u rest_zero=%u "
                "beyond_size_written=%d path=",
                dll.name, version, st, memory.read_u32(DATA).value(),
                path == module_path, static_cast<u32>(path.size()),
                static_cast<u32>(rest_cc), static_cast<u32>(rest_zero),
                beyond) + path;
            // GetModuleFileNameW's case is the loader's (C:\WINDOWS\SYSTEM32
            // on the oracle).
            std::transform(line.begin(), line.end(), line.begin(),
                           [](unsigned char c) { return std::tolower(c); });
            actual.push_back(line);
        }

        for (u32 type = 0; type <= 80; ++type) {
            for (const u32 size : {0u, 2u, 4u, 8u, 12u, 524u, 1024u}) {
                fill(DATA, 1100);
                if (type == 1) ASSERT_TRUE(memory.write_u32(DATA, 1).is_ok());
                const u32 st = query(dll, 0xF0F, type, DATA, size).status;
                const auto data = bytes(DATA, 1100);
                int first = -1, last = -1;
                for (int i = type == 1 ? 4 : 0;
                     i < static_cast<int>(data.size()); ++i) {
                    if (data[i] == 0xCC) continue;
                    if (first < 0) first = i;
                    last = i;
                }
                if (st == 0 && first < 0) continue;
                std::string line = format(
                    "type %-15s type=%-2u size=%-4u st=0x%08x written=[%d,%d]",
                    dll.name, type, size, st, first, last);
                if (type != 1 && first >= 0) {
                    line += " bytes=" + hex(std::vector<u8>(
                                            data.begin() + first,
                                            data.begin() + last + 1));
                }
                actual.push_back(line);
            }
        }
        fill(DATA, 16);
        const u32 st = query(dll, 0xF0F, 0xFFFFFFFFu, DATA, 16).status;
        actual.push_back(format(
            "type %-15s type=0xffffffff size=16 st=0x%08x untouched=%d",
            dll.name, st,
            memory.read_u8(DATA).value() == 0xCC &&
                memory.read_u8(DATA + 15).value() == 0xCC));

        fill(CLOSE, 16);
        actual.push_back(format("close %-15s st=0x%08x bytes=", dll.name,
                                close(dll, 0xF0F)) +
                         hex(bytes(CLOSE, 16)));

        const auto null_row = [&](const char* what, const Outcome& o) {
            std::string line = format("null %-15s %-34s ", dll.name, what);
            if (o.faulted) {
                line += format("fault=0xc0000005 write=%d address=0x%llx "
                               "exit=0xc0000005",
                               o.fault_write,
                               static_cast<unsigned long long>(o.fault_address));
            } else {
                line += format("exit=0x%08x", o.status);
            }
            actual.push_back(line);
        };
        null_row("open(NULL)", call(dll, "D3DKMTOpenAdapterFromHdc", 0));
        null_row("query(NULL)", call(dll, "D3DKMTQueryAdapterInfo", 0));
        null_row("close(NULL)", call(dll, "D3DKMTCloseAdapter", 0));
        null_row("query type=1 data=NULL size=524",
                 query(dll, 0xF0F, 1, 0, 524));
        null_row("query type=11 data=NULL size=4", query(dll, 0xF0F, 11, 0, 4));
        null_row("query type=6 data=NULL size=12", query(dll, 0xF0F, 6, 0, 12));
    }

    auto replayed = select(expected, {"open ", "umd ", "type ", "close ",
                                      "null "});
    for (auto& line : replayed) {
        if (!line.starts_with("umd ")) continue;
        std::transform(line.begin(), line.end(), line.begin(),
                       [](unsigned char c) { return std::tolower(c); });
    }
    compare(replayed, actual);
}

INSTANTIATE_TEST_SUITE_P(Bitness, D3dkmtOracle, ::testing::Values(false, true),
                         [](const auto& info) {
                             return info.param ? "x64" : "x86";
                         });

} // namespace
} // namespace vitreo::winapi
