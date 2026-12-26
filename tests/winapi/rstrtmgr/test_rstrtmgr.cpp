// SPDX-License-Identifier: LGPL-2.1-only
// Restart Manager contract. Expected behavior: Microsoft Learn
// restartmanager.h reference and tools/oracle_probe/rstrtmgr_probe{32,64}.expected
// (winoracle); the row names quoted beside each check are lines of those
// files, and the RM_FILTER_INFO bytes are read from them directly.
#include <gtest/gtest.h>

#include "winapi/system/rstrtmgr/rstrtmgr.hpp"
#include "winapi/core/marshaler.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <unistd.h>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

constexpr u32 kSelf = 100;
constexpr u32 kChild = 200;
constexpr u32 kConsole = 300;

/// The capsule as the Restart Manager sees it: three processes, one window
/// each for the GUI ones, and the messages each window received.
class ModelSystem final : public RmSystem {
public:
    struct App {
        RmProcess process;
        u32 type{kRmMainWindow};
        std::string name;
        std::vector<std::string> files;  // in use (image, handles, modules)
        bool windows{true};
        bool refuse{false};
        bool exits_on_end_session{false};
        bool exits_on_close{true};
        bool alive{true};
        std::vector<std::string> log;
    };
    std::map<u32, App> apps;
    std::map<std::string, RmServiceFacts> services;
    std::map<std::string, RmPathKind> paths;
    std::vector<std::string> service_log;

    ModelSystem() {
        add(kSelf, "C:\\Installer\\setup.exe", kRmMainWindow, "setup.exe");
        add(kChild, "C:\\App\\app.exe", kRmMainWindow, "App Description");
        add(kConsole, "C:\\App\\tool.exe", kRmConsole, "tool.exe");
        apps[kChild].files.push_back("C:\\App\\held.txt");
        apps[kChild].files.push_back("C:\\App\\lib.dll");
        apps[kConsole].windows = false;
        paths["C:\\App\\app.exe"] = RmPathKind::File;
        paths["C:\\App\\tool.exe"] = RmPathKind::File;
        paths["C:\\App\\held.txt"] = RmPathKind::File;
        paths["C:\\App\\lib.dll"] = RmPathKind::File;
        paths["C:\\App\\closed.txt"] = RmPathKind::File;
        paths["C:\\Installer\\setup.exe"] = RmPathKind::File;
        paths["C:\\App"] = RmPathKind::Directory;
    }
    void add(u32 pid, const std::string& image, u32 type, const std::string& name) {
        App app;
        app.process = RmProcess{pid, pid + 1, 0x01DD000000000000ULL + pid, image};
        app.type = type;
        app.name = name;
        app.files.push_back(image);
        apps[pid] = app;
    }

    u32 current_pid() override { return kSelf; }
    std::vector<RmProcess> processes() override {
        std::vector<RmProcess> out;
        for (auto& [pid, app] : apps)
            if (app.alive) out.push_back(app.process);
        return out;
    }
    RmPathKind classify_path(const std::string& path) override {
        for (auto& [known, kind] : paths)
            if (rm_same_path(known, path)) return kind;
        return RmPathKind::Missing;
    }
    std::vector<u32> processes_using(const std::string& path, const std::vector<RmProcess>& candidates) override {
        std::vector<u32> out;
        for (const auto& process : candidates)
            for (const auto& file : apps[process.pid].files)
                if (rm_same_path(file, path)) {
                    out.push_back(process.pid);
                    break;
                }
        return out;
    }
    RmAppFacts app_facts(const RmProcess& process) override {
        RmAppFacts facts;
        facts.name = apps[process.pid].name;
        facts.type = apps[process.pid].type;
        facts.session_id = 1;
        return facts;
    }
    RmServiceFacts service(const std::string& name) override {
        const auto it = services.find(name);
        return it == services.end() ? RmServiceFacts{} : it->second;
    }
    std::vector<std::string> services_in_process(u32) override { return {}; }
    bool process_alive(const RmProcess& process) override { return apps[process.pid].alive; }
    RmQueryResult query_end_session(const RmProcess& process) override {
        App& app = apps[process.pid];
        if (!app.windows) return RmQueryResult::NoWindows;
        app.log.push_back("QES lp=1");
        return app.refuse ? RmQueryResult::Refused : RmQueryResult::Accepted;
    }
    void end_session(const RmProcess& process, bool ending) override {
        App& app = apps[process.pid];
        app.log.push_back(ending ? "ENDSESSION wp=1 lp=1" : "ENDSESSION wp=0 lp=1");
        if (ending && app.exits_on_end_session) app.alive = false;
    }
    void close_windows(const RmProcess& process) override {
        App& app = apps[process.pid];
        app.log.push_back("CLOSE");
        if (app.exits_on_close) app.alive = false;
    }
    bool console_close(const RmProcess& process) override {
        apps[process.pid].log.push_back("CTRL_CLOSE");
        apps[process.pid].alive = false;
        return true;
    }
    bool wait_exit(const RmProcess& process, u32) override { return !apps[process.pid].alive; }
    bool terminate(const RmProcess& process) override {
        apps[process.pid].log.push_back("TERMINATE");
        apps[process.pid].alive = false;
        return true;
    }
    bool stop_service(const std::string& name) override {
        service_log.push_back("stop " + name);
        services[name].running = false;
        return true;
    }
    bool start_service(const std::string& name) override {
        service_log.push_back("start " + name);
        services[name].running = true;
        return true;
    }
};

/// One line of the winoracle recording.
std::string expected_line(int bits, const std::string& prefix) {
    std::ifstream in(std::string(VITREO_RM_PROBE_DIR) + "/rstrtmgr_probe" + std::to_string(bits) + ".expected");
    std::string line;
    while (std::getline(in, line))
        if (line.rfind(prefix, 0) == 0) return line;
    ADD_FAILURE() << "no line " << prefix;
    return {};
}

std::string field(const std::string& line, const std::string& name) {
    const auto at = line.find(" " + name + "=");
    if (at == std::string::npos) return {};
    const auto start = at + name.size() + 2;
    return line.substr(start, line.find(' ', start) - start);
}

u32 expected_rc(int bits, const std::string& prefix) {
    return static_cast<u32>(std::stoul(field(expected_line(bits, prefix), "rc")));
}

constexpr GuestAddr kBase = 0x10000;
constexpr GuestAddr kScratch = 0x20000;   // strings, pointer arrays
constexpr GuestAddr kOut = 0x30000;       // outputs
constexpr GuestAddr kList = 0x40000;      // RM_PROCESS_INFO arrays / filter buffers

struct Guest {
    explicit Guest(bool x64)
        : bits(x64 ? 64 : 32),
          store(std::filesystem::temp_directory_path() /
                ("vitreo_rm_test_" + std::to_string(::getpid()) + "_" + std::to_string(counter++))),
          manager(system, store.string()) {
        EXPECT_TRUE(memory.map_region(kBase, 0x80000, MemoryProtection::ReadWrite).is_ok());
        if (x64) cpu.init_long_mode(); else cpu.init_protected_mode();
        cpu.gpr.rsp = kBase + 0x800;
        m.attach_cpu(cpu);
        manager.set_timeouts(0, 0, 0);
        manager.set_guest_call([this](GuestAddr function, const u64* args, usize count, bool) -> u64 {
            EXPECT_EQ(function, 0x7000u);
            EXPECT_EQ(count, 1u);
            progress.push_back(static_cast<u32>(args[0]));
            return 0;
        });
        for (auto& entry : exports.entries) entries[entry.name] = &entry;
    }
    ~Guest() {
        std::error_code ec;
        std::filesystem::remove_all(store, ec);
    }

    u32 call(const std::string& name, std::initializer_list<u64> args) {
        const auto it = entries.find(name);
        if (it == entries.end()) {
            ADD_FAILURE() << name;
            return ~0u;
        }
        usize index = 0;
        for (u64 arg : args) {
            if (bits == 64) {
                switch (index) {
                    case 0: cpu.gpr.rcx = arg; break;
                    case 1: cpu.gpr.rdx = arg; break;
                    case 2: cpu.gpr.r8 = arg; break;
                    case 3: cpu.gpr.r9 = arg; break;
                    default: EXPECT_TRUE(memory.write_u64(cpu.gpr.rsp + 8 + index * 8, arg).is_ok()); break;
                }
            } else {
                EXPECT_TRUE(memory.write_u32(cpu.gpr.rsp + 4 + index * 4, static_cast<u32>(arg)).is_ok());
            }
            ++index;
        }
        it->second->handler(m);
        return static_cast<u32>(cpu.gpr.rax);
    }
    GuestAddr wide(const std::string& text) {
        const GuestAddr at = next_string;
        EXPECT_TRUE(m.write_wide_string(at, text).is_ok());
        next_string += static_cast<GuestAddr>((text.size() + 1) * 2 + 16) & ~GuestAddr{7};
        return at;
    }
    GuestAddr pointers(std::initializer_list<GuestAddr> values) {
        const GuestAddr at = next_string;
        usize i = 0;
        for (GuestAddr value : values) {
            EXPECT_TRUE(m.write_ptr(at + i * (bits / 8), value).is_ok());
            ++i;
        }
        next_string += 64;
        return at;
    }
    u32 u32_at(GuestAddr at) { return memory.read_u32(at).value(); }
    std::string key_at(GuestAddr at) { return m.read_wide_string(at).value(); }

    u32 start(u32* handle_out = nullptr, std::string* key_out = nullptr) {
        const u32 rc = call("RmStartSession", {kOut, 0, kOut + 0x100});
        if (handle_out) *handle_out = u32_at(kOut);
        if (key_out) *key_out = key_at(kOut + 0x100);
        return rc;
    }
    u32 register_file(u32 handle, const std::string& path) {
        return call("RmRegisterResources", {handle, 1, pointers({wide(path)}), 0, 0, 0, 0});
    }
    struct Row {
        u32 pid, low, high, type, status, ts, restartable;
        std::string app, svc;
    };
    u32 list(u32 handle, std::vector<Row>& rows, u32& reasons, u32 capacity = 8) {
        EXPECT_TRUE(memory.write_u32(kOut + 0x200, 0xdead).is_ok());
        EXPECT_TRUE(memory.write_u32(kOut + 0x204, capacity).is_ok());
        EXPECT_TRUE(memory.write_u32(kOut + 0x208, 0xdead).is_ok());
        const u32 rc = call("RmGetList", {handle, kOut + 0x200, kOut + 0x204, kList, kOut + 0x208});
        reasons = u32_at(kOut + 0x208);
        rows.clear();
        if (rc != 0) return rc;
        for (u32 i = 0; i < u32_at(kOut + 0x204); ++i) {
            const GuestAddr at = kList + i * 668;
            rows.push_back(Row{u32_at(at), u32_at(at + 4), u32_at(at + 8), u32_at(at + 652), u32_at(at + 656),
                               u32_at(at + 660), u32_at(at + 664), m.read_wide_string(at + 12).value(),
                               m.read_wide_string(at + 524).value()});
        }
        return rc;
    }

    int bits;
    GuestMemory memory;
    cpu::CpuState cpu;
    Marshaler m{memory};
    ModelSystem system;
    std::filesystem::path store;
    RestartManager manager;
    DllExports exports = create_rstrtmgr_thunks(manager);
    std::map<std::string, ExportEntry*> entries;
    std::vector<u32> progress;
    GuestAddr next_string = kScratch;
    static inline int counter = 0;
};

class RestartManagerTest : public ::testing::TestWithParam<bool> {};

TEST_P(RestartManagerTest, ExportsMatchWindowsOrdinalsAndStackBytes) {
    Guest g(GetParam());
    ASSERT_EQ(g.exports.entries.size(), std::size(kRmExports));
    for (const auto& contract : kRmExports) {
        ASSERT_TRUE(g.entries.count(contract.name)) << contract.name;
        EXPECT_EQ(g.entries[contract.name]->ordinal, contract.ordinal);
        EXPECT_EQ(g.entries[contract.name]->stdcall_bytes, contract.arguments * 4u);
    }
}

TEST_P(RestartManagerTest, SessionsKeysAndHandles) {
    Guest g(GetParam());
    const int bits = g.bits;
    u32 h1 = 0, h2 = 0;
    std::string key1, key2;
    // start rc=0 handle=0 keylen=32 hex=1 upper=0; start2 handle_delta=1 keys_differ=1
    ASSERT_EQ(g.start(&h1, &key1), 0u);
    EXPECT_EQ(h1, 0u);
    ASSERT_EQ(key1.size(), 32u);
    for (char c : key1) EXPECT_TRUE((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')) << key1;
    ASSERT_EQ(g.start(&h2, &key2), 0u);
    EXPECT_EQ(h2, 1u);
    EXPECT_NE(key1, key2);
    // start_null_handle / start_null_key rc=160 (handle untouched); start_flags1 rc=0.
    EXPECT_EQ(g.call("RmStartSession", {0, 0, kOut + 0x100}), expected_rc(bits, "start_null_handle"));
    ASSERT_TRUE(g.memory.write_u32(kOut, 0xdead).is_ok());
    EXPECT_EQ(g.call("RmStartSession", {kOut, 0, 0}), expected_rc(bits, "start_null_key"));
    EXPECT_EQ(g.u32_at(kOut), 0xdeadu);
    EXPECT_EQ(g.call("RmStartSession", {kOut, 1, kOut + 0x100}), expected_rc(bits, "start_flags1"));

    // Join: distinct handle; upper-case key accepted; bogus / short keys
    // refused with handle 0xFFFFFFFF; NULLs are bad arguments.
    EXPECT_EQ(g.call("RmJoinSession", {kOut, g.wide(key1)}), expected_rc(bits, "join "));
    const u32 joined = g.u32_at(kOut);
    EXPECT_NE(joined, h1);
    std::string upper = key1;
    for (char& c : upper) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    EXPECT_EQ(g.call("RmJoinSession", {kOut + 0x10, g.wide(upper)}), expected_rc(bits, "join_upper"));
    EXPECT_EQ(g.call("RmJoinSession", {kOut + 0x10, g.wide(std::string(32, '0'))}), expected_rc(bits, "join_bogus "));
    EXPECT_EQ(g.u32_at(kOut + 0x10), 0xFFFFFFFFu);  // join_bogus2 handle=0xffffffff
    EXPECT_EQ(g.call("RmJoinSession", {kOut + 0x10, g.wide("abc")}), expected_rc(bits, "join_short"));
    EXPECT_EQ(g.call("RmJoinSession", {0, g.wide(key1)}), expected_rc(bits, "join_null_handle"));
    EXPECT_EQ(g.call("RmJoinSession", {kOut + 0x10, 0}), expected_rc(bits, "join_null_key"));

    // A secondary installer may register and cancel, nothing else.
    EXPECT_EQ(g.call("RmAddFilter", {joined, g.wide("C:\\x\\a.exe"), 0, 0, 1}), expected_rc(bits, "join_addfilter"));
    EXPECT_EQ(g.call("RmGetFilterList", {joined, 0, 0, kOut + 0x20}), expected_rc(bits, "join_getfilterlist"));
    EXPECT_EQ(g.register_file(joined, "C:\\nonexistent\\rmprobe.txt"), expected_rc(bits, "join_register"));
    std::vector<Guest::Row> rows;
    u32 reasons = 0;
    EXPECT_EQ(g.list(joined, rows, reasons), expected_rc(bits, "join_getlist"));
    EXPECT_EQ(reasons, 0xdeadu);  // join_getlist reasons=0xdead
    EXPECT_EQ(g.call("RmShutdown", {joined, 0, 0}), expected_rc(bits, "join_shutdown"));
    EXPECT_EQ(g.call("RmRestart", {joined, 0, 0}), expected_rc(bits, "join_restart"));
    EXPECT_EQ(g.call("RmCancelCurrentTask", {joined}), expected_rc(bits, "join_cancel"));

    // Ending: the primary's end retires the key (join_ended rc=1219); a
    // second end and unknown handles are ERROR_INVALID_HANDLE.
    EXPECT_EQ(g.call("RmEndSession", {h1}), expected_rc(bits, "end_primary"));
    EXPECT_EQ(g.call("RmEndSession", {joined}), expected_rc(bits, "end_join_after"));
    EXPECT_EQ(g.call("RmJoinSession", {kOut + 0x10, g.wide(key1)}), expected_rc(bits, "join_ended"));
    EXPECT_EQ(g.call("RmEndSession", {h1}), expected_rc(bits, "end_again"));
    EXPECT_EQ(g.call("RmEndSession", {0x12345}), expected_rc(bits, "end_invalid"));
}

TEST_P(RestartManagerTest, SixtyFourSessionsAtOnce) {
    Guest g(GetParam());
    // limit opened=64 rc=353; limit_after_end rc=0 handle_reused=0.
    std::vector<u32> handles;
    u32 rc = 0;
    while (handles.size() < 100) {
        u32 handle = 0;
        rc = g.start(&handle);
        if (rc != 0) break;
        handles.push_back(handle);
    }
    EXPECT_EQ(handles.size(), 64u);
    EXPECT_EQ(rc, expected_rc(g.bits, "limit opened"));
    for (u32 handle : handles) EXPECT_EQ(g.call("RmEndSession", {handle}), 0u);
    u32 after = 0;
    EXPECT_EQ(g.start(&after), 0u);
    EXPECT_EQ(after, 64u);
}

TEST_P(RestartManagerTest, RegistrationValidationAndPathRules) {
    Guest g(GetParam());
    const int bits = g.bits;
    u32 s = 0;
    ASSERT_EQ(g.start(&s), 0u);
    EXPECT_EQ(g.register_file(0x12345, "C:\\x.txt"), expected_rc(bits, "reg_invalid"));
    EXPECT_EQ(g.call("RmRegisterResources", {s, 0, 0, 0, 0, 0, 0}), expected_rc(bits, "reg_nothing"));
    EXPECT_EQ(g.call("RmRegisterResources", {s, 1, 0, 0, 0, 0, 0}), expected_rc(bits, "reg_files_null"));
    EXPECT_EQ(g.call("RmRegisterResources", {s, 0, 0, 1, 0, 0, 0}), expected_rc(bits, "reg_apps_null"));
    EXPECT_EQ(g.call("RmRegisterResources", {s, 0, 0, 0, 0, 1, 0}), expected_rc(bits, "reg_svcs_null"));
    EXPECT_EQ(g.call("RmRegisterResources", {s, 1, g.pointers({0}), 0, 0, 0, 0}),
              expected_rc(bits, "reg_file_entry_null"));
    std::vector<Guest::Row> rows;
    u32 reasons = 0;
    EXPECT_EQ(g.list(s, rows, reasons), 0u);  // list_empty_session needed=0
    EXPECT_TRUE(rows.empty());
    EXPECT_EQ(g.register_file(s, "C:\\nonexistent\\rmprobe.txt"), expected_rc(bits, "reg_missing"));
    EXPECT_EQ(g.register_file(s, "C:\\App\\closed.txt"), 0u);
    EXPECT_EQ(g.list(s, rows, reasons), 0u);  // list_missing / list_closed needed=0
    EXPECT_TRUE(rows.empty());
    // A directory fails the query and leaves the outputs alone.
    EXPECT_EQ(g.register_file(s, "C:\\App"), expected_rc(bits, "reg_dir"));
    EXPECT_EQ(g.list(s, rows, reasons), expected_rc(bits, "list_dir"));
    EXPECT_EQ(g.u32_at(kOut + 0x200), 0xdeadu);
    EXPECT_EQ(reasons, 0xdeadu);
}

TEST_P(RestartManagerTest, GetListArgumentsAndMoreData) {
    Guest g(GetParam());
    const int bits = g.bits;
    u32 s = 0;
    ASSERT_EQ(g.start(&s), 0u);
    ASSERT_EQ(g.register_file(s, "C:\\Installer\\setup.exe"), 0u);
    // getlist_zero rc=234 needed=1 count=0 reasons=0x10
    ASSERT_TRUE(g.memory.write_u32(kOut + 0x204, 0).is_ok());
    EXPECT_EQ(g.call("RmGetList", {s, kOut + 0x200, kOut + 0x204, 0, kOut + 0x208}), expected_rc(bits, "getlist_zero"));
    EXPECT_EQ(g.u32_at(kOut + 0x200), 1u);
    EXPECT_EQ(g.u32_at(kOut + 0x204), 0u);
    EXPECT_EQ(g.u32_at(kOut + 0x208), kRmRebootReasonDetectedSelf);
    ASSERT_TRUE(g.memory.write_u32(kOut + 0x204, 2).is_ok());
    EXPECT_EQ(g.call("RmGetList", {s, kOut + 0x200, kOut + 0x204, 0, kOut + 0x208}),
              expected_rc(bits, "getlist_null_array"));
    EXPECT_EQ(g.call("RmGetList", {s, 0, kOut + 0x204, kList, kOut + 0x208}), expected_rc(bits, "getlist_null_needed"));
    EXPECT_EQ(g.call("RmGetList", {s, kOut + 0x200, 0, kList, kOut + 0x208}), expected_rc(bits, "getlist_null_count"));
    EXPECT_EQ(g.call("RmGetList", {s, kOut + 0x200, kOut + 0x204, kList, 0}), expected_rc(bits, "getlist_null_reasons"));
    EXPECT_EQ(g.call("RmGetList", {0x12345, kOut + 0x200, kOut + 0x204, kList, kOut + 0x208}),
              expected_rc(bits, "getlist_invalid"));
}

TEST_P(RestartManagerTest, RowsForSelfChildDeadAppAndServices) {
    Guest g(GetParam());
    std::vector<Guest::Row> rows;
    u32 reasons = 0;
    u32 s = 0;
    ASSERT_EQ(g.start(&s), 0u);
    // list_self_exe: type=1000 status=0x1 restartable=0, reasons=0x10, and a
    // case- and separator-insensitive path (list_self_open_upper / _slashes).
    ASSERT_EQ(g.register_file(s, "c:/installer/SETUP.EXE"), 0u);
    ASSERT_EQ(g.list(s, rows, reasons), 0u);
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0].pid, kSelf);
    EXPECT_EQ(rows[0].type, kRmCritical);
    EXPECT_EQ(rows[0].status, kRmStatusRunning);
    EXPECT_EQ(rows[0].restartable, 0u);
    EXPECT_EQ(rows[0].app, "setup.exe");
    EXPECT_EQ(reasons, kRmRebootReasonDetectedSelf);
    ASSERT_EQ(g.call("RmEndSession", {s}), 0u);

    // A child found through an image, a held file and a DLL lists once
    // (list_child_multi needed=1) with its own start time.
    ASSERT_EQ(g.start(&s), 0u);
    ASSERT_EQ(g.call("RmRegisterResources",
                     {s, 3, g.pointers({g.wide("C:\\App\\app.exe"), g.wide("C:\\App\\held.txt"), g.wide("C:\\App\\lib.dll")}),
                      0, 0, 0, 0}), 0u);
    // A registered RM_UNIQUE_PROCESS matches by ID; the start time reported
    // is the process's (list_child_app_wrong_time start_match=1). A process
    // that does not exist is listed as given (raw_bogus_app).
    const GuestAddr apps = g.next_string;
    ASSERT_TRUE(g.memory.write_u32(apps, kChild).is_ok());
    ASSERT_TRUE(g.memory.write_u32(apps + 4, 0x1000).is_ok());
    ASSERT_TRUE(g.memory.write_u32(apps + 8, 0).is_ok());
    ASSERT_TRUE(g.memory.write_u32(apps + 12, 0x7ffffff0u).is_ok());
    ASSERT_TRUE(g.memory.write_u32(apps + 16, 0x11111111u).is_ok());
    ASSERT_TRUE(g.memory.write_u32(apps + 20, 0x22222222u).is_ok());
    g.next_string += 64;
    g.system.services["RmProbeNoSuchService"] = RmServiceFacts{};
    ASSERT_EQ(g.call("RmRegisterResources", {s, 0, 0, 2, apps, 1, g.pointers({g.wide("RmProbeNoSuchService")})}), 0u);
    ASSERT_EQ(g.list(s, rows, reasons), 0u);
    ASSERT_EQ(rows.size(), 3u);
    EXPECT_EQ(reasons, 0u);
    EXPECT_EQ(rows[0].pid, kChild);
    EXPECT_EQ((static_cast<u64>(rows[0].high) << 32) | rows[0].low, 0x01DD000000000000ULL + kChild);
    EXPECT_EQ(rows[0].app, "App Description");
    EXPECT_EQ(rows[0].type, kRmMainWindow);
    EXPECT_EQ(rows[0].status, kRmStatusRunning);
    EXPECT_EQ(rows[0].ts, 1u);
    EXPECT_EQ(rows[1].pid, 0x7ffffff0u);
    EXPECT_EQ(rows[1].low, 0x11111111u);
    EXPECT_EQ(rows[1].high, 0x22222222u);
    EXPECT_EQ(rows[1].ts, kRmInvalidTsSession);  // raw_bogus_app ts=-1 type=0 status=0x4
    EXPECT_EQ(rows[1].type, kRmUnknownApp);
    EXPECT_EQ(rows[1].status, kRmStatusStoppedOther);
    EXPECT_EQ(rows[1].app, "");
    // raw_bogus_svc: pid 0, time 0, ts 0, type 3, status 0x4, restartable 1;
    // services after applications (raw_bogus_both_first).
    EXPECT_EQ(rows[2].pid, 0u);
    EXPECT_EQ(rows[2].low | rows[2].high, 0u);
    EXPECT_EQ(rows[2].ts, 0u);
    EXPECT_EQ(rows[2].type, kRmService);
    EXPECT_EQ(rows[2].status, kRmStatusStoppedOther);
    EXPECT_EQ(rows[2].restartable, 1u);
    EXPECT_EQ(rows[2].svc, "RmProbeNoSuchService");
    // getlist_more: too small a buffer -> ERROR_MORE_DATA with the count.
    EXPECT_EQ(g.list(s, rows, reasons, 1), expected_rc(g.bits, "getlist_more"));
    EXPECT_EQ(g.u32_at(kOut + 0x200), 3u);
}

TEST_P(RestartManagerTest, ShutdownAndRestartSequence) {
    Guest g(GetParam());
    const int bits = g.bits;
    std::vector<Guest::Row> rows;
    u32 reasons = 0;
    u32 s = 0;
    ASSERT_EQ(g.start(&s), 0u);
    EXPECT_EQ(g.call("RmRestart", {s, 0, 0}), expected_rc(bits, "restart_before_shutdown_empty"));
    ASSERT_EQ(g.register_file(s, "C:\\App\\app.exe"), 0u);
    EXPECT_EQ(g.call("RmRestart", {s, 0, 0}), expected_rc(bits, "restart_before_shutdown"));
    // RmShutdownOnlyRegistered with an unregistered application: nothing
    // happens (shutdown_onlyreg_alone rc=350 childlog=(none)).
    EXPECT_EQ(g.call("RmShutdown", {s, kRmShutdownOnlyRegistered, 0}), expected_rc(bits, "shutdown_onlyreg_alone"));
    EXPECT_TRUE(g.system.apps[kChild].log.empty());
    EXPECT_TRUE(g.system.apps[kChild].alive);
    // shutdown_gui: QES, ENDSESSION(TRUE), WM_CLOSE; status Stopped; 12
    // progress steps.
    EXPECT_EQ(g.call("RmShutdown", {s, 0, 0x7000}), expected_rc(bits, "shutdown_gui"));
    EXPECT_EQ(g.system.apps[kChild].log,
              (std::vector<std::string>{"QES lp=1", "ENDSESSION wp=1 lp=1", "CLOSE"}));
    EXPECT_EQ(g.progress, (std::vector<u32>{8, 16, 25, 33, 41, 50, 58, 66, 75, 83, 91, 100}));
    ASSERT_EQ(g.list(s, rows, reasons), 0u);
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0].status, kRmStatusStopped);  // after_shutdown_gui status=0x2
    EXPECT_EQ(g.call("RmShutdown", {s, 0, 0}), expected_rc(bits, "shutdown_again"));
    g.progress.clear();
    EXPECT_EQ(g.call("RmRestart", {s, 0, 0x7000}), expected_rc(bits, "restart_gui"));
    EXPECT_EQ(g.progress, (std::vector<u32>{25, 50, 75, 100}));
    ASSERT_EQ(g.list(s, rows, reasons), 0u);
    EXPECT_EQ(rows[0].status, kRmStatusStopped);  // after_restart_gui: not registered for restart
    EXPECT_EQ(g.call("RmRestart", {s, 0, 0}), expected_rc(bits, "restart_again"));
    EXPECT_EQ(g.register_file(s, "C:\\App\\held.txt"), expected_rc(bits, "register_after_restart"));
    EXPECT_EQ(g.call("RmShutdown", {s, 0, 0}), expected_rc(bits, "shutdown_force "));  // 776 after restart
    EXPECT_EQ(g.call("RmShutdown", {0x12345, 0, 0}), expected_rc(bits, "shutdown_invalid"));
    EXPECT_EQ(g.call("RmRestart", {0x12345, 0, 0}), expected_rc(bits, "restart_invalid"));
    EXPECT_EQ(g.call("RmCancelCurrentTask", {0x12345}), expected_rc(bits, "cancel_invalid"));
}

TEST_P(RestartManagerTest, RefusalForceSelfAndConsole) {
    Guest g(GetParam());
    const int bits = g.bits;
    std::vector<Guest::Row> rows;
    u32 reasons = 0;
    u32 s = 0;
    g.system.apps[kChild].refuse = true;
    ASSERT_EQ(g.start(&s), 0u);
    ASSERT_EQ(g.register_file(s, "C:\\App\\app.exe"), 0u);
    // shutdown_refuse rc=351: QES, then ENDSESSION(FALSE); still running.
    EXPECT_EQ(g.call("RmShutdown", {s, 0, 0}), expected_rc(bits, "shutdown_refuse "));
    EXPECT_EQ(g.system.apps[kChild].log, (std::vector<std::string>{"QES lp=1", "ENDSESSION wp=0 lp=1"}));
    ASSERT_EQ(g.list(s, rows, reasons), 0u);
    EXPECT_EQ(rows[0].status, kRmStatusRunning);
    EXPECT_EQ(g.call("RmShutdown", {s, 0, 0}), expected_rc(bits, "shutdown_refuse_b"));
    EXPECT_EQ(g.register_file(s, "C:\\App\\held.txt"), expected_rc(bits, "register_after_refuse"));
    // shutdown_force2: a forced shutdown sends ENDSESSION(TRUE) regardless.
    g.system.apps[kChild].log.clear();
    EXPECT_EQ(g.call("RmShutdown", {s, kRmForceShutdown, 0}), expected_rc(bits, "shutdown_force2"));
    EXPECT_EQ(g.system.apps[kChild].log,
              (std::vector<std::string>{"QES lp=1", "ENDSESSION wp=1 lp=1", "CLOSE"}));
    ASSERT_EQ(g.list(s, rows, reasons), 0u);
    EXPECT_EQ(rows[0].status, kRmStatusStopped);
    ASSERT_EQ(g.call("RmEndSession", {s}), 0u);

    // The caller itself blocks every action (shutdown_self rc=350).
    ASSERT_EQ(g.start(&s), 0u);
    ASSERT_EQ(g.register_file(s, "C:\\Installer\\setup.exe"), 0u);
    EXPECT_EQ(g.call("RmShutdown", {s, 0, 0}), expected_rc(bits, "shutdown_self"));
    EXPECT_EQ(g.call("RmRestart", {s, 0, 0}), 0u);  // restart_after_onlyreg rc=0
    ASSERT_EQ(g.call("RmEndSession", {s}), 0u);

    // A console application is sent its close notification
    // (shutdown_console rc=0 childlog=ctrl 2) and reads Stopped.
    ASSERT_EQ(g.start(&s), 0u);
    ASSERT_EQ(g.register_file(s, "C:\\App\\tool.exe"), 0u);
    ASSERT_EQ(g.list(s, rows, reasons), 0u);
    EXPECT_EQ(rows[0].type, kRmConsole);
    EXPECT_EQ(g.call("RmShutdown", {s, 0, 0}), expected_rc(bits, "shutdown_console"));
    EXPECT_EQ(g.system.apps[kConsole].log, (std::vector<std::string>{"CTRL_CLOSE"}));
    ASSERT_EQ(g.list(s, rows, reasons), 0u);
    EXPECT_EQ(rows[0].status, kRmStatusStopped);  // after_shutdown_console status=0x2
}

TEST_P(RestartManagerTest, ServicesStopAndRestart) {
    Guest g(GetParam());
    std::vector<Guest::Row> rows;
    u32 reasons = 0;
    u32 s = 0;
    g.system.services["Svc"] = RmServiceFacts{true, true, 0x500, 0x1234, "Display Name"};
    ASSERT_EQ(g.start(&s), 0u);
    ASSERT_EQ(g.call("RmRegisterResources", {s, 0, 0, 0, 0, 1, g.pointers({g.wide("Svc")})}), 0u);
    ASSERT_EQ(g.list(s, rows, reasons), 0u);
    ASSERT_EQ(rows.size(), 1u);
    // raw_eventlog_svc: pid, start time, ts 0, type 3, Running, restartable, display name.
    EXPECT_EQ(rows[0].pid, 0x500u);
    EXPECT_EQ(rows[0].low, 0x1234u);
    EXPECT_EQ(rows[0].app, "Display Name");
    EXPECT_EQ(rows[0].svc, "Svc");
    EXPECT_EQ(rows[0].status, kRmStatusRunning);
    EXPECT_EQ(rows[0].restartable, 1u);
    EXPECT_EQ(g.call("RmShutdown", {s, 0, 0}), 0u);
    ASSERT_EQ(g.list(s, rows, reasons), 0u);
    EXPECT_EQ(rows[0].status, kRmStatusStopped);
    EXPECT_EQ(g.call("RmRestart", {s, 0, 0}), 0u);
    ASSERT_EQ(g.list(s, rows, reasons), 0u);
    EXPECT_EQ(rows[0].status, kRmStatusRestarted);
    EXPECT_EQ(g.system.service_log, (std::vector<std::string>{"stop Svc", "start Svc"}));
}

TEST_P(RestartManagerTest, FiltersMaskStatusAndShutdown) {
    Guest g(GetParam());
    std::vector<Guest::Row> rows;
    u32 reasons = 0;
    u32 s = 0;
    ASSERT_EQ(g.start(&s), 0u);
    ASSERT_EQ(g.register_file(s, "C:\\App\\app.exe"), 0u);
    ASSERT_EQ(g.call("RmAddFilter", {s, g.wide("C:\\App\\app.exe"), 0, 0, kRmNoShutdown}), 0u);
    ASSERT_EQ(g.list(s, rows, reasons), 0u);
    EXPECT_EQ(rows[0].status, 0xc1u);  // list_filtered_noshutdown
    EXPECT_EQ(g.call("RmShutdown", {s, 0, 0}), expected_rc(g.bits, "shutdown_filtered"));
    EXPECT_TRUE(g.system.apps[kChild].log.empty());  // shutdown_filtered childlog=(none)
    ASSERT_EQ(g.call("RmEndSession", {s}), 0u);

    ASSERT_EQ(g.start(&s), 0u);
    ASSERT_EQ(g.register_file(s, "C:\\App\\app.exe"), 0u);
    const GuestAddr process = g.next_string;
    ASSERT_TRUE(g.memory.write_u32(process, kChild).is_ok());
    ASSERT_TRUE(g.memory.write_u64(process + 4, 0x01DD000000000000ULL + kChild).is_ok());
    g.next_string += 32;
    ASSERT_EQ(g.call("RmAddFilter", {s, 0, process, 0, kRmNoRestart}), 0u);
    ASSERT_EQ(g.list(s, rows, reasons), 0u);
    EXPECT_EQ(rows[0].status, 0x81u);  // list_filter_norestart
    EXPECT_EQ(g.call("RmShutdown", {s, 0, 0}), expected_rc(g.bits, "shutdown_norestart"));
    ASSERT_EQ(g.list(s, rows, reasons), 0u);
    EXPECT_EQ(rows[0].status, 0x82u);  // after_shutdown_norestart
}

TEST_P(RestartManagerTest, FilterListLayoutMatchesWindows) {
    Guest g(GetParam());
    const int bits = g.bits;
    u32 s = 0;
    ASSERT_EQ(g.start(&s), 0u);
    ASSERT_TRUE(g.memory.write_u32(kOut + 0x20, 0xdead).is_ok());
    EXPECT_EQ(g.call("RmGetFilterList", {s, 0, 0, kOut + 0x20}), 0u);  // filters_empty size rc=0 needed=0
    EXPECT_EQ(g.u32_at(kOut + 0x20), 0u);
    const std::string exe = "C:\\x\\a.exe";
    EXPECT_EQ(g.call("RmAddFilter", {0x12345, g.wide(exe), 0, 0, 1}), expected_rc(bits, "addfilter_invalid"));
    EXPECT_EQ(g.call("RmAddFilter", {s, 0, 0, 0, 1}), expected_rc(bits, "addfilter_none"));
    const GuestAddr process = g.next_string;
    ASSERT_TRUE(g.memory.write_u32(process, 0x1234).is_ok());
    ASSERT_TRUE(g.memory.write_u32(process + 4, 0x89abcdefu).is_ok());
    ASSERT_TRUE(g.memory.write_u32(process + 8, 0x01234567u).is_ok());
    g.next_string += 32;
    EXPECT_EQ(g.call("RmAddFilter", {s, g.wide(exe), process, 0, 1}), expected_rc(bits, "addfilter_two"));
    EXPECT_EQ(g.call("RmAddFilter", {s, g.wide(exe), 0, 0, 0}), expected_rc(bits, "addfilter_action0"));
    EXPECT_EQ(g.call("RmAddFilter", {s, g.wide(exe), 0, 0, 3}), expected_rc(bits, "addfilter_action3"));
    EXPECT_EQ(g.call("RmAddFilter", {s, g.wide(exe), 0, 0, kRmNoRestart}), expected_rc(bits, "addfilter_file"));
    EXPECT_EQ(g.call("RmAddFilter", {s, 0, process, 0, kRmNoShutdown}), expected_rc(bits, "addfilter_proc"));
    EXPECT_EQ(g.call("RmAddFilter", {s, 0, 0, g.wide("RmProbeSvc"), kRmNoRestart}), expected_rc(bits, "addfilter_svc"));

    auto check = [&](const std::string& label) {
        const std::string size_line = expected_line(bits, label + " size");
        const u32 needed = static_cast<u32>(std::stoul(field(size_line, "needed")));
        ASSERT_TRUE(g.memory.write_u32(kOut + 0x20, 0xdead).is_ok());
        EXPECT_EQ(g.call("RmGetFilterList", {s, 0, 0, kOut + 0x20}), std::stoul(field(size_line, "rc")));
        EXPECT_EQ(g.u32_at(kOut + 0x20), needed);
        std::vector<u8> fill(4096, 0xcc);
        ASSERT_TRUE(g.memory.write_bytes(kList, fill.data(), fill.size()).is_ok());
        EXPECT_EQ(g.call("RmGetFilterList", {s, kList, needed - 1, kOut + 0x20}),
                  std::stoul(field(expected_line(bits, label + " short"), "rc")));
        EXPECT_EQ(g.memory.read_u8(kList).value(), 0xccu);  // untouched=1
        EXPECT_EQ(g.call("RmGetFilterList", {s, kList, needed, kOut + 0x20}),
                  std::stoul(field(expected_line(bits, label + " full"), "rc")));
        // The recording blanks each string pointer to aa bytes; it points at
        // the text inside the buffer (str_off).
        std::string want = field(expected_line(bits, label + " bytes"), "bytes");
        std::ifstream in(std::string(VITREO_RM_PROBE_DIR) + "/rstrtmgr_probe" + std::to_string(bits) + ".expected");
        std::string line;
        const usize ptr = static_cast<usize>(bits / 8);
        while (std::getline(in, line)) {
            if (line.rfind(label + " entry", 0) != 0 || field(line, "str_off").empty()) continue;
            const u32 entry = static_cast<u32>(std::stoul(field(line, "off")));
            const u32 text = static_cast<u32>(std::stoul(field(line, "str_off")));
            const u64 address = kList + text;
            std::string hex;
            for (usize i = 0; i < ptr; ++i) {
                char byte[3];
                std::snprintf(byte, sizeof byte, "%02x", static_cast<unsigned>((address >> (8 * i)) & 0xff));
                hex += byte;
            }
            const usize at = (entry + (bits == 64 ? 16u : 12u)) * 2;
            ASSERT_EQ(want.substr(at, ptr * 2), std::string(ptr * 2, 'a'));
            want.replace(at, ptr * 2, hex);
        }
        std::string got;
        for (u32 i = 0; i < needed; ++i) {
            char byte[3];
            std::snprintf(byte, sizeof byte, "%02x", static_cast<unsigned>(g.memory.read_u8(kList + i).value()));
            got += byte;
        }
        EXPECT_EQ(got, want) << label;
    };
    check("filters_three");
    // filters_override: the latest action wins in place, the first spelling stays.
    EXPECT_EQ(g.call("RmAddFilter", {s, g.wide(exe), 0, 0, kRmNoShutdown}), expected_rc(bits, "addfilter_file_override"));
    EXPECT_EQ(g.call("RmAddFilter", {s, g.wide("c:\\X\\A.EXE"), 0, 0, kRmNoShutdown}),
              expected_rc(bits, "addfilter_file_case"));
    check("filters_override");
    EXPECT_EQ(g.call("RmGetFilterList", {s, 0, 0, 0}), expected_rc(bits, "getfilterlist_null_needed"));
    EXPECT_EQ(g.call("RmGetFilterList", {s, kList, 8, 0}), expected_rc(bits, "getfilterlist_buf_null_needed"));
    EXPECT_EQ(g.call("RmGetFilterList", {0x12345, 0, 0, kOut + 0x20}), expected_rc(bits, "getfilterlist_invalid"));
    EXPECT_EQ(g.call("RmRemoveFilter", {s, g.wide("C:\\x\\nope.exe"), 0, 0}), expected_rc(bits, "removefilter_missing"));
    EXPECT_EQ(g.call("RmRemoveFilter", {s, 0, 0, 0}), expected_rc(bits, "removefilter_none"));
    EXPECT_EQ(g.call("RmRemoveFilter", {s, g.wide(exe), process, 0}), expected_rc(bits, "removefilter_two"));
    EXPECT_EQ(g.call("RmRemoveFilter", {0x12345, g.wide(exe), 0, 0}), expected_rc(bits, "removefilter_invalid"));
    EXPECT_EQ(g.call("RmRemoveFilter", {s, g.wide(exe), 0, 0}), expected_rc(bits, "removefilter_file "));
    EXPECT_EQ(g.call("RmRemoveFilter", {s, g.wide(exe), 0, 0}), expected_rc(bits, "removefilter_file_again"));
    check("filters_removed");
    EXPECT_EQ(g.call("RmRemoveFilter", {s, 0, process, 0}), expected_rc(bits, "removefilter_proc"));
    EXPECT_EQ(g.call("RmRemoveFilter", {s, 0, 0, g.wide("RMPROBESVC")}), expected_rc(bits, "removefilter_svc"));
    EXPECT_EQ(g.call("RmGetFilterList", {s, 0, 0, kOut + 0x20}), 0u);  // filters_final needed=0
    EXPECT_EQ(g.u32_at(kOut + 0x20), 0u);
}

INSTANTIATE_TEST_SUITE_P(Bitness, RestartManagerTest, ::testing::Values(false, true),
                         [](const ::testing::TestParamInfo<bool>& info) { return info.param ? "x64" : "x86"; });

}  // namespace
