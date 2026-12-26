/// @file test_cxx_eh32_personality.cpp
/// @brief The hosted x86 C++ personality (msvcrt!__CxxFrameHandler3) replayed
/// against Windows: the frames, EH tables and funclets of
/// tools/oracle_probe/cxx_eh32_personality_probe.c run as guest code through
/// the run loop, msvcrt's thunks and kernel32's RtlUnwind, and every funclet
/// call, copy, destructor and handler call must match
/// tests/oracle_data/cxx_eh32_personality_probe.expected.

#include <gtest/gtest.h>
#include "runtime/execution/exception_dispatch32.hpp"
#include "runtime/execution/guest_run_loop.hpp"
#include "capsule/vfs/vfs.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/thunk_registry.hpp"
#include "winapi/kernel32/kernel32_ext.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/kernel32/process/vectored_exception.hpp"
#include "winapi/msvcrt/memory/crt_memory.hpp"
#include "winapi/msvcrt/runtime/cxx_eh.hpp"
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <string>
#include <vector>

using namespace vitreo::cli;
using vitreo::i32;
using vitreo::u32;
using vitreo::u64;
using vitreo::u8;
using vitreo::usize;

namespace {

using Addr = u32;

constexpr Addr kCodeBase = 0x00401000;
constexpr Addr kTramp = 0x00401000;
constexpr Addr kEh1 = 0x00401010;
constexpr Addr kEh2 = 0x00401020;
constexpr Addr kEh3 = 0x00401030;
constexpr Addr kMain = 0x00401100;
constexpr Addr kF1 = 0x00401200;
constexpr Addr kF2 = 0x00401300;
constexpr Addr kF3 = 0x00401400;
constexpr Addr kViaRaw = 0x00401500;
constexpr Addr kDoThrow = 0x00401600;
constexpr Addr kUnwind = 0x00401700;  // E1 D1 A2 B3 X3 C3, 0x20 apart
constexpr Addr kCatchA = 0x00401800;
constexpr Addr kCatchB = 0x00401840;
constexpr Addr kCopyT = 0x00401900;
constexpr Addr kCopyTVbase = 0x00401940;
constexpr Addr kCopyB = 0x00401980;
constexpr Addr kDtorObj = 0x004019C0;
// Its own page: the handler leaves through the longjmp to kMain's resume.
constexpr Addr kGuard = 0x00403000;

constexpr Addr kData = 0x00410000;
constexpr Addr kCxxfhSlot = kData + 0x000;
constexpr Addr kFi1 = kData + 0x010;
constexpr Addr kFi2 = kData + 0x040;
constexpr Addr kFi3 = kData + 0x070;
constexpr Addr kMap1 = kData + 0x0A0;
constexpr Addr kMap2 = kData + 0x0D0;
constexpr Addr kMap3 = kData + 0x0E0;
constexpr Addr kTry1 = kData + 0x100;
constexpr Addr kHandlers1 = kData + 0x120;
constexpr Addr kTypeDescs = kData + 0x200;
constexpr Addr kCatchables = kData + 0x400;
constexpr Addr kCatchArrays = kData + 0x500;
constexpr Addr kThrowInfos = kData + 0x580;
constexpr Addr kDObject = kData + 0x600;
constexpr Addr kVbtable = kData + 0x610;
constexpr Addr kEbpSlots = kData + 0x620;
constexpr Addr kSavedEsp = kData + 0x650;
constexpr Addr kSavedHead = kData + 0x654;
constexpr Addr kTypeInfoVft = kData + 0x660;

constexpr Addr kTeb = 0x00420000;
constexpr Addr kStackLimit = 0x00500000;
constexpr Addr kStackBase = 0x00540000;
constexpr Addr kStackTop = 0x0053FF00;

enum TypeId { kTdInt, kTdChar, kTdT, kTdD, kTdB, kTdV, kTdVB, kTdPD, kTdPB };
constexpr const char* kTypeNames[] = {".H", ".D", ".?AUT@@", ".?AUD@@",
                                      ".?AUB@@", ".?AUV@@", ".?AUVB@@",
                                      ".PAUD@@", ".PAUB@@"};
enum CatchableId { kCtInt, kCtT, kCtD, kCtB, kCtV, kCtVB, kCtPD, kCtPB };
enum ThrowId { kTiInt, kTiT, kTiD, kTiV, kTiPD };

Addr type_desc(int id) { return kTypeDescs + static_cast<u32>(id) * 0x20; }
Addr catchable(int id) { return kCatchables + static_cast<u32>(id) * 0x20; }
Addr catch_array(int id) { return kCatchArrays + static_cast<u32>(id) * 0x10; }
Addr throw_info(int id) { return kThrowInfos + static_cast<u32>(id) * 0x10; }
Addr unwind_funclet(int id) { return kUnwind + static_cast<u32>(id) * 0x20; }

enum ThrowKind { kThrowInt = 1, kThrowT, kThrowD, kThrowV, kThrowPD,
                 kThrowNullPD, kThrowAV };

struct HandlerRow {
    u32 adjectives;
    i32 type;  // TypeId, or -1 for catch(...)
    i32 disp;
    Addr funclet;
};

/// tools/oracle_probe/cxx_eh32_personality_probe.c setup(), table for table.
struct ProbeSetup {
    u32 magic1 = 0x19930522u;
    u32 flags1 = 0, flags2 = 0, flags3 = 0;
    i32 state2 = 0, state3 = 2;
    bool use_raw = true;
    int throw_kind = kThrowInt;
    int catch_print = 0;
    int seh_unwind = 0;
    bool catch_high = false;
    u32 ct_t_props = 0, ct_t_copy = 0, ti_t_unwind = 0, ct_b_copy = 0;
    std::vector<HandlerRow> handlers;
};

bool copy_setup(const std::string& name, ProbeSetup& s) {
    s.throw_kind = kThrowT;
    s.ti_t_unwind = kDtorObj;
    s.ct_t_copy = kCopyT;
    s.catch_print = 3;
    if (name == "copy-ctor") {
        s.handlers = {{0, kTdT, -0x30, kCatchA}};
    } else if (name == "copy-memcpy") {
        s.ct_t_copy = 0;
        s.handlers = {{0, kTdT, -0x30, kCatchA}};
    } else if (name == "copy-vbase") {
        s.ct_t_props = 4;
        s.ct_t_copy = kCopyTVbase;
        s.handlers = {{0, kTdT, -0x30, kCatchA}};
    } else if (name == "copy-ref") {
        s.handlers = {{8, kTdT, -0x20, kCatchA}};
        s.catch_print = 2;
    } else if (name == "copy-ellipsis") {
        s.handlers = {{0, -1, 0, kCatchA}};
        s.catch_print = 0;
    } else if (name == "copy-no-dtor") {
        s.ti_t_unwind = 0;
        s.handlers = {{0, kTdT, -0x30, kCatchA}};
    } else if (name == "copy-byref-only-value") {
        s.ct_t_props = 2;
        s.handlers = {{0, kTdT, -0x30, kCatchA}};
    } else if (name == "copy-byref-only-ref") {
        s.ct_t_props = 2;
        s.handlers = {{8, kTdT, -0x20, kCatchA}};
        s.catch_print = 2;
    } else {
        return false;
    }
    return true;
}

bool foreign_setup(const std::string& name, ProbeSetup& s) {
    unsigned magic = 0, flags = 0, adjectives = 0;
    char kind[16] = "";
    const bool av = name[0] == 'a';
    if (std::sscanf(name.c_str() + (av ? 3 : 4), "%x-f%x-adj%x-%15s", &magic,
                    &flags, &adjectives, kind) != 4) {
        return false;
    }
    s.magic1 = 0x19930000u | magic;
    s.flags1 = flags;
    s.throw_kind = av ? kThrowAV : kThrowInt;
    const std::string k = kind;
    if (k == "ellipsis") {
        s.handlers = {{adjectives, -1, 0, kCatchA}};
    } else if (k == "int") {
        s.handlers = {{adjectives, kTdInt, -0x20, kCatchA}};
    } else if (k == "inner-ehs") {
        s.handlers = {{adjectives, -1, 0, kCatchA}};
        s.flags2 = 1;
        s.flags3 = 1;
    } else {
        return false;
    }
    return true;
}

bool make_setup(const std::string& name, ProbeSetup& s) {
    const HandlerRow int_value{0, kTdInt, -0x20, kCatchA};
    const HandlerRow char_value{0, kTdChar, -0x20, kCatchA};
    if (name == "int-value" || name == "no-raw-frame" ||
        name == "state-minus1" || name == "catch-high") {
        s.handlers = {int_value};
        s.catch_print = 1;
        s.use_raw = name != "no-raw-frame";
        if (name == "state-minus1") s.state2 = s.state3 = -1;
        s.catch_high = name == "catch-high";
    } else if (name == "int-ref") {
        s.handlers = {{8, kTdInt, -0x20, kCatchA}};
        s.catch_print = 2;
    } else if (name == "int-ellipsis") {
        s.handlers = {{0, -1, 0, kCatchA}};
    } else if (name == "second-handler") {
        s.handlers = {char_value, {0, kTdInt, -0x20, kCatchB}};
        s.catch_print = 1;
    } else if (name.rfind("copy-", 0) == 0) {
        return copy_setup(name, s);
    } else if (name == "base-ref") {
        s.throw_kind = kThrowD;
        s.handlers = {{8, kTdB, -0x20, kCatchA}};
        s.catch_print = 2;
    } else if (name == "base-value-copy" || name == "base-value-memcpy") {
        s.throw_kind = kThrowD;
        if (name == "base-value-copy") s.ct_b_copy = kCopyB;
        s.handlers = {{0, kTdB, -0x30, kCatchA}};
        s.catch_print = 4;
    } else if (name == "vbase-ref") {
        s.throw_kind = kThrowV;
        s.handlers = {{8, kTdVB, -0x20, kCatchA}};
        s.catch_print = 2;
    } else if (name == "ptr-base" || name == "ptr-null" || name == "ptr-ref") {
        s.throw_kind = name == "ptr-null" ? kThrowNullPD : kThrowPD;
        s.handlers = {{name == "ptr-ref" ? 8u : 0u, kTdPB, -0x20, kCatchA}};
        s.catch_print = 2;
    } else if (name.rfind("seh-unwind", 0) == 0) {
        s.handlers = {char_value};
        s.seh_unwind = name.find("-null") != std::string::npos ? 2 : 1;
        if (name.find("-ehs") != std::string::npos) {
            s.flags1 = s.flags2 = s.flags3 = 1;
        }
    } else if (name == "uncaught") {
        s.handlers = {char_value};
    } else if (name.rfind("av-", 0) == 0 || name.rfind("cxx-", 0) == 0) {
        return foreign_setup(name, s);
    } else {
        return false;
    }
    return true;
}

/// A guest-code builder; every function has its own fixed address.
struct Asm {
    Addr base;
    std::vector<u8> bytes;

    explicit Asm(Addr at) : base(at) {}
    Addr here() const { return base + static_cast<u32>(bytes.size()); }
    Asm& raw(std::initializer_list<u8> b) {
        bytes.insert(bytes.end(), b);
        return *this;
    }
    Asm& d32(u32 v) {
        for (int i = 0; i < 4; ++i) bytes.push_back(static_cast<u8>(v >> (8 * i)));
        return *this;
    }
    Asm& rel(u8 op, Addr target) {
        raw({op});
        return d32(target - (here() + 4));
    }
    Asm& call(Addr target) { return rel(0xE8, target); }
    Asm& jmp(Addr target) { return rel(0xE9, target); }
};

/// The probe's FRAME_PROLOGUE: an MSVC /EH frame whose registration is at
/// EBP-0xC, with the epilogue ESP at EBP-0x10 and the state at EBP-4.
void frame_prologue(Asm& a, Addr eh, Addr ebp_slot, i32 state) {
    a.raw({0x55, 0x89, 0xE5, 0x6A, 0xFF, 0x68}).d32(eh)
        .raw({0x64, 0xFF, 0x35}).d32(0)
        .raw({0x83, 0xEC, 0x40, 0x53, 0x56, 0x57, 0x89, 0x65, 0xF0, 0x8D, 0x45,
              0xF4, 0x64, 0xA3}).d32(0)
        .raw({0x89, 0x2D}).d32(ebp_slot)
        .raw({0xC7, 0x45, 0xFC}).d32(static_cast<u32>(state));
}

void frame_epilogue(Asm& a) {
    a.raw({0x8B, 0x4D, 0xF4, 0x64, 0x89, 0x0D}).d32(0)
        .raw({0x5F, 0x5E, 0x5B, 0x89, 0xEC, 0x5D, 0xC3});
}

void state_minus1(Asm& a) { a.raw({0xC7, 0x45, 0xFC}).d32(0xFFFFFFFFu); }

std::string strip_catch_head(const std::string& row) {
    if (row.rfind("catch ", 0) != 0) return row;
    const auto at = row.find(" head=");
    if (at == std::string::npos) return row;
    const auto end = row.find(' ', at + 1);
    return row.substr(0, at) + (end == std::string::npos ? "" : row.substr(end));
}

struct Expected {
    std::vector<std::string> rows;
    u32 exit_code = 0xFFFFFFFFu;
};

Expected expected_rows(const std::string& scenario) {
    std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) +
                     "/cxx_eh32_personality_probe.expected");
    EXPECT_TRUE(in.good());
    Expected e;
    std::string line;
    bool in_scenario = false;
    while (std::getline(in, line)) {
        if (!line.empty() && line[0] == '[') {
            in_scenario = line == "[" + scenario + "]";
            continue;
        }
        if (!in_scenario || line.rfind("  ", 0) != 0) continue;
        const std::string row = line.substr(2);
        unsigned code = 0;
        if (std::sscanf(row.c_str(), "exit=%x", &code) == 1) {
            e.exit_code = code;
        } else {
            e.rows.push_back(strip_catch_head(row));
        }
    }
    return e;
}

struct Replay {
    vitreo::GuestMemory memory;
    vitreo::cpu::CpuState cpu;
    vitreo::winapi::ProcessManager process_mgr;
    vitreo::winapi::ThunkRegistry registry{0x70000000};
    vitreo::capsule::Vfs vfs;
    vitreo::winapi::Kernel32ExtManager k32{memory, vfs};
    vitreo::winapi::CrtMemoryManager crt{memory};
    ProbeSetup setup;
    std::vector<std::string> rows;
    u32 obj = 0;
    u32 eobj = 0;
    Addr resume = 0;

    explicit Replay(const ProbeSetup& s) : setup(s) {
        EXPECT_TRUE(memory.map_region(kCodeBase, 0x4000,
                        vitreo::MemoryProtection::ReadWriteExecute).is_ok());
        EXPECT_TRUE(memory.map_region(kData, 0x1000,
                        vitreo::MemoryProtection::ReadWrite).is_ok());
        EXPECT_TRUE(memory.map_region(kTeb, 0x1000,
                        vitreo::MemoryProtection::ReadWrite).is_ok());
        EXPECT_TRUE(memory.map_region(kStackLimit, kStackBase - kStackLimit,
                        vitreo::MemoryProtection::ReadWrite).is_ok());
        register_thunks();
        write_tables();
        write_code();
        EXPECT_TRUE(memory.write_u32(kTeb + 0x0, 0xFFFFFFFFu).is_ok());
        EXPECT_TRUE(memory.write_u32(kTeb + 0x4, kStackBase).is_ok());
        EXPECT_TRUE(memory.write_u32(kTeb + 0x8, kStackLimit).is_ok());
        cpu.init_protected_mode();
        cpu.seg.fs_desc.base = kTeb;
        cpu.set_sp(kStackTop);
        k32.set_guest_call([this](vitreo::GuestAddr fn, const u64* args, usize count,
                                  bool) {
            return run_guest_callback(cpu, memory, registry, process_mgr, fn,
                                      args, count, false);
        });
        vitreo::winapi::set_cxx_guest_calls_provider([this]() {
            return cxx_guest_calls_32(cpu, memory, registry, process_mgr, 0);
        });
    }
    ~Replay() { vitreo::winapi::set_cxx_guest_calls_provider({}); }
    Replay(const Replay&) = delete;
    Replay& operator=(const Replay&) = delete;

    u32 rd(Addr a) const { return memory.read_u32(a).value_or(0); }
    void w32(Addr a, u32 v) { EXPECT_TRUE(memory.write_u32(a, v).is_ok()); }
    u32 frame_ebp(int id) const { return rd(kEbpSlots + 4u * (id - 1)); }

    void out(const char* fmt, ...) {
        char line[256];
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(line, sizeof line, fmt, ap);
        va_end(ap);
        rows.emplace_back(line);
    }

    std::string rel(u32 a) const {
        char b[32];
        if (a == 0) return "0";
        if (obj != 0 && a >= obj && a < obj + 64) {
            if (a == obj) return "obj";
            std::snprintf(b, sizeof b, "obj+%u", a - obj);
            return b;
        }
        if (eobj != 0 && a >= eobj && a < eobj + 64) {
            if (a == eobj) return "eobj";
            std::snprintf(b, sizeof b, "eobj+%u", a - eobj);
            return b;
        }
        const u32 ebp1 = frame_ebp(1);
        if (ebp1 != 0 && a < ebp1 && a + 0x100 > ebp1) {
            std::snprintf(b, sizeof b, "f1ebp-0x%x", ebp1 - a);
            return b;
        }
        return "other";
    }

    const char* which_ebp(u32 ebp) const {
        if (ebp == frame_ebp(1)) return "f1";
        if (ebp == frame_ebp(2)) return "f2";
        if (ebp == frame_ebp(3)) return "f3";
        return "other";
    }

    const char* which_head() const {
        const u32 head = rd(kTeb);
        for (int id = 1; id <= 3; ++id) {
            if (head == frame_ebp(id) - 0xC) return id == 1 ? "f1" : id == 2 ? "f2" : "f3";
        }
        if (rd(head) == frame_ebp(1) - 0xC) return "other>f1";
        return "other";
    }

    Addr thunk(const char* dll, const char* name) const {
        const auto addr = registry.get_thunk_address(dll, name);
        EXPECT_TRUE(addr.is_ok()) << dll << "!" << name;
        return addr.value_or(0);
    }

    void register_thunks();
    void on_catch(vitreo::winapi::Marshaler& m);
    void on_guard(vitreo::winapi::Marshaler& m);
    void write_tables();
    void write_code();
    void write_frames();
    void write_do_throw();
    void write_members();
    void write_main_and_guard();

    /// Run the probe's run_guarded(f1); the guest exit code.
    u32 run() {
        cpu.rip = kMain;
        w32(static_cast<Addr>(cpu.sp()),
            static_cast<u32>(PROCESS_RETURN_SENTINEL));
        RunConfig config;
        config.max_instructions = 200000;
        const RunResult last =
            run_execution_loop(cpu, memory, registry, process_mgr, config);
        if (process_mgr.has_exited()) return process_mgr.exit_code();
        return last.success ? static_cast<u32>(last.exit_code) : 0xFFFFFFFFu;
    }
};

void Replay::on_catch(vitreo::winapi::Marshaler& m) {
    const int id = static_cast<int>(m.arg32(0));
    const u32 ebp = m.arg32(1);
    const i32 state = static_cast<i32>(m.arg32(2));
    char slot[96] = "";
    switch (setup.catch_print) {
    case 1:
        std::snprintf(slot, sizeof slot, " slot=%d",
                      static_cast<i32>(rd(ebp - 0x20)));
        break;
    case 2:
        std::snprintf(slot, sizeof slot, " slot=%s", rel(rd(ebp - 0x20)).c_str());
        break;
    case 3:
        std::snprintf(slot, sizeof slot, " slot=%x,%x,%x", rd(ebp - 0x30),
                      rd(ebp - 0x2C), rd(ebp - 0x28));
        break;
    case 4:
        std::snprintf(slot, sizeof slot, " slot=%x,%x", rd(ebp - 0x30),
                      rd(ebp - 0x2C));
        break;
    }
    out("catch %c ebp=%s state=%d head=%s%s", id, which_ebp(ebp), state,
        which_head(), slot);
}

// The probe's guard_handler: 1 = return ExceptionContinueSearch, 2/3 =
// RtlUnwind to this frame with the record / with NULL, then longjmp.
void Replay::on_guard(vitreo::winapi::Marshaler& m) {
    const u32 erec = m.arg32(0);
    const u32 code = rd(erec);
    const u32 flags = rd(erec + 4);
    if ((flags & 6) != 0) {
        out("G unwind code=%08x flags=%02x", code, flags);
        m.set_return(1);
        return;
    }
    out("G code=%08x", code);
    if (setup.seh_unwind != 0) {
        m.set_return(setup.seh_unwind == 2 ? 3 : 2);
        return;
    }
    process_mgr.exit_process(0x77);
    m.set_return(1);
}

void Replay::register_thunks() {
    using vitreo::winapi::Marshaler;
    vitreo::winapi::DllExports probe;
    u32 ordinal = 1;
    auto add = [&](const char* name, std::function<void(Marshaler&)> fn) {
        probe.entries.push_back(vitreo::winapi::ExportEntry{
            name, static_cast<vitreo::u16>(ordinal++), std::move(fn), 0});
    };
    add("on_unwind", [this](Marshaler& m) {
        static const char* names[] = {"E1", "D1", "A2", "B3", "X3", "C3"};
        out("unwind %s ebp=%s state=%d", names[m.arg32(0) % 6],
            which_ebp(m.arg32(2)), static_cast<i32>(m.arg32(1)));
    });
    add("on_catch", [this](Marshaler& m) { on_catch(m); });
    add("on_cont", [this](Marshaler& m) {
        out("cont ebp=%s state=%d esp=%s head=%s", which_ebp(m.arg32(2)),
            static_cast<i32>(m.arg32(1)),
            m.arg32(0) == rd(frame_ebp(1) - 0x10) ? "saved" : "other",
            which_head());
    });
    add("on_return", [this](Marshaler&) { out("f1 returned"); });
    add("on_copy", [this](Marshaler& m) {
        const u32 self = m.arg32(0), src = m.arg32(1), size = m.arg32(2);
        std::string tail;
        if (m.arg32(4) != 0) tail = " extra=" + std::to_string(m.arg32(3));
        out("copy this=%s src=%s%s", rel(self).c_str(), rel(src).c_str(),
            tail.c_str());
        std::vector<u8> bytes(size);
        EXPECT_TRUE(memory.read_bytes(src, bytes.data(), size).is_ok());
        EXPECT_TRUE(memory.write_bytes(self, bytes.data(), size).is_ok());
        w32(self, rd(self) | 0x100);
    });
    add("on_dtor_obj", [this](Marshaler& m) {
        out("dtor this=%s", rel(m.arg32(0)).c_str());
    });
    add("raw_logger", [this](Marshaler& m) {
        const u32 erec = m.arg32(0);
        out("R code=%08x flags=%02x", rd(erec), rd(erec + 4));
        m.set_return(1);
    });
    add("on_guard", [this](Marshaler& m) { on_guard(m); });
    add("on_rtl_returned", [this](Marshaler&) { out("G RtlUnwind returned"); });
    add("on_resumed", [this](Marshaler&) { out("resumed after RtlUnwind"); });
    add("on_done", [this](Marshaler&) { out("done"); });
    add("on_note", [this](Marshaler& m) {
        obj = m.arg32(0);
        eobj = m.arg32(1);
    });
    EXPECT_TRUE(registry.register_dll("probe.dll", std::move(probe)).is_ok());
    EXPECT_TRUE(registry.register_dll(
        "msvcrt.dll", vitreo::winapi::create_crt_memory_thunks(crt)).is_ok());
    vitreo::winapi::DllExports kernel32;
    kernel32.entries.push_back(vitreo::winapi::ExportEntry{
        "RtlUnwind", 1, [this](Marshaler& m) { k32.impl_RtlUnwind(m); }, 16});
    EXPECT_TRUE(registry.register_dll("kernel32.dll", std::move(kernel32)).is_ok());

    // Every slot gets the unmodified 8-byte NOP entry stub the runtime
    // publishes there.
    const usize size = 0x10000;
    EXPECT_TRUE(memory.map_region(registry.thunk_base(), size,
                    vitreo::MemoryProtection::ReadWrite).is_ok());
    std::vector<u8> slab(size, 0);
    for (usize slot = 0; slot + vitreo::winapi::ThunkRegistry::STUB_SIZE <= size;
         slot += 16) {
        std::memset(slab.data() + slot, 0x90,
                    vitreo::winapi::ThunkRegistry::STUB_SIZE);
    }
    EXPECT_TRUE(memory.write_bytes(registry.thunk_base(), slab.data(),
                                   slab.size()).is_ok());
}

void Replay::write_tables() {
    const ProbeSetup& s = setup;
    w32(kCxxfhSlot, thunk("msvcrt.dll", "__CxxFrameHandler3"));
    for (int id = kTdInt; id <= kTdPB; ++id) {
        w32(type_desc(id), kTypeInfoVft);
        const std::string name = kTypeNames[id];
        EXPECT_TRUE(memory.write_bytes(
            type_desc(id) + 8, reinterpret_cast<const u8*>(name.c_str()),
            name.size() + 1).is_ok());
    }
    // CatchableType {properties, pType, mdisp, pdisp, vdisp, size, copyFunction}
    struct Ct { int id; u32 props; int type; i32 mdisp, pdisp, vdisp; u32 size, copy; };
    const Ct cts[] = {
        {kCtInt, 1, kTdInt, 0, -1, 0, 4, 0},
        {kCtT, s.ct_t_props, kTdT, 0, -1, 0, 12, s.ct_t_copy},
        {kCtD, 0, kTdD, 0, -1, 0, 16, 0},
        {kCtB, 0, kTdB, 8, -1, 0, 8, s.ct_b_copy},
        {kCtV, 0, kTdV, 0, -1, 0, 20, 0},
        {kCtVB, 0, kTdVB, 0, 0, 4, 8, 0},
        {kCtPD, 1, kTdPD, 0, -1, 0, 4, 0},
        {kCtPB, 1, kTdPB, 8, -1, 0, 4, 0},
    };
    for (const Ct& c : cts) {
        const Addr at = catchable(c.id);
        const u32 words[] = {c.props, type_desc(c.type), static_cast<u32>(c.mdisp),
                             static_cast<u32>(c.pdisp), static_cast<u32>(c.vdisp),
                             c.size, c.copy};
        for (u32 i = 0; i < 7; ++i) w32(at + 4 * i, words[i]);
    }
    struct Cta { int id; std::vector<int> types; u32 unwind; };
    const Cta ctas[] = {
        {kTiInt, {kCtInt}, 0}, {kTiT, {kCtT}, s.ti_t_unwind},
        {kTiD, {kCtD, kCtB}, 0}, {kTiV, {kCtV, kCtVB}, 0},
        {kTiPD, {kCtPD, kCtPB}, 0},
    };
    for (const Cta& c : ctas) {
        w32(catch_array(c.id), static_cast<u32>(c.types.size()));
        for (usize i = 0; i < c.types.size(); ++i) {
            w32(catch_array(c.id) + 4 + 4 * static_cast<u32>(i),
                catchable(c.types[i]));
        }
        // ThrowInfo {attributes, pmfnUnwind, pForwardCompat, pCatchableTypeArray}
        w32(throw_info(c.id) + 0, 0);
        w32(throw_info(c.id) + 4, c.unwind);
        w32(throw_info(c.id) + 8, 0);
        w32(throw_info(c.id) + 12, catch_array(c.id));
    }
    for (u32 i = 0; i < 4; ++i) w32(kDObject + 4 * i, 0);
    w32(kVbtable, 0);
    w32(kVbtable + 4, 12);

    // UnwindMapEntry {toState, action}
    const std::pair<i32, Addr> map1[] = {
        {-1, unwind_funclet(0)}, {0, 0}, {1, unwind_funclet(1)}, {0, 0}, {3, 0}};
    for (u32 i = 0; i < 5; ++i) {
        w32(kMap1 + 8 * i, static_cast<u32>(map1[i].first));
        w32(kMap1 + 8 * i + 4, map1[i].second);
    }
    w32(kMap2, 0xFFFFFFFFu);
    w32(kMap2 + 4, unwind_funclet(2));
    const std::pair<i32, Addr> map3[] = {
        {-1, unwind_funclet(3)}, {0, unwind_funclet(4)}, {0, unwind_funclet(5)}};
    for (u32 i = 0; i < 3; ++i) {
        w32(kMap3 + 8 * i, static_cast<u32>(map3[i].first));
        w32(kMap3 + 8 * i + 4, map3[i].second);
    }
    // TryBlockMapEntry {tryLow, tryHigh, catchHigh, nCatches, pHandlerArray}
    w32(kTry1 + 0, 1);
    w32(kTry1 + 4, 2);
    w32(kTry1 + 8, s.catch_high ? 4 : 3);
    w32(kTry1 + 12, static_cast<u32>(s.handlers.size()));
    w32(kTry1 + 16, kHandlers1);
    // HandlerType {adjectives, pType, dispCatchObj, addressOfHandler}
    for (usize i = 0; i < s.handlers.size(); ++i) {
        const HandlerRow& h = s.handlers[i];
        const Addr at = kHandlers1 + 16 * static_cast<u32>(i);
        w32(at + 0, h.adjectives);
        w32(at + 4, h.type < 0 ? 0 : type_desc(h.type));
        w32(at + 8, static_cast<u32>(h.disp));
        w32(at + 12, h.funclet);
    }
    // FuncInfo {magic, maxState, pUnwindMap, nTryBlocks, pTryBlockMap,
    //           nIPMapEntries, pIPToStateMap, pESTypeList, EHFlags}
    auto func_info = [&](Addr at, u32 magic, u32 max_state, Addr map,
                         u32 n_try, Addr tries, u32 flags) {
        const u32 words[] = {magic, max_state, map, n_try, tries, 0, 0, 0, flags};
        for (u32 i = 0; i < 9; ++i) w32(at + 4 * i, words[i]);
    };
    func_info(kFi1, s.magic1, s.catch_high ? 5 : 4, kMap1, 1, kTry1, s.flags1);
    func_info(kFi2, 0x19930522u, 1, kMap2, 0, 0, s.flags2);
    func_info(kFi3, 0x19930522u, 3, kMap3, 0, 0, s.flags3);
}

void Replay::write_frames() {
    const Addr on_return = thunk("probe.dll", "on_return");
    const Addr on_cont = thunk("probe.dll", "on_cont");

    Asm f1(kF1);
    frame_prologue(f1, kEh1, kEbpSlots + 0, 2);
    f1.call(kF2);
    state_minus1(f1);
    f1.call(on_return);
    // f1_cont: mov eax,esp; push ebp; push [ebp-4]; push eax; call on_cont;
    // add esp,12 -- 15 bytes, then f1_out.
    const Addr cont = f1.here() + 5;
    f1.jmp(cont + 15);
    f1.raw({0x89, 0xE0, 0x55, 0xFF, 0x75, 0xFC, 0x50}).call(on_cont)
        .raw({0x83, 0xC4, 0x0C});
    frame_epilogue(f1);

    Asm f2(kF2);
    frame_prologue(f2, kEh2, kEbpSlots + 4, setup.state2);
    if (setup.use_raw) {
        f2.raw({0x68}).d32(kF3).call(kViaRaw).raw({0x83, 0xC4, 0x04});
    } else {
        f2.call(kF3);
    }
    state_minus1(f2);
    frame_epilogue(f2);

    Asm f3(kF3);
    frame_prologue(f3, kEh3, kEbpSlots + 8, setup.state3);
    f3.call(kDoThrow);
    state_minus1(f3);
    frame_epilogue(f3);

    Asm raw(kViaRaw);
    raw.raw({0x55, 0x89, 0xE5, 0x68}).d32(thunk("probe.dll", "raw_logger"))
        .raw({0x64, 0xFF, 0x35}).d32(0)
        .raw({0x64, 0x89, 0x25}).d32(0)
        .raw({0xFF, 0x55, 0x08, 0x8B, 0x04, 0x24, 0x64, 0xA3}).d32(0)
        .raw({0x89, 0xEC, 0x5D, 0xC3});

    Asm tramp(kTramp);
    tramp.raw({0xFF, 0x25}).d32(kCxxfhSlot);
    Asm eh1(kEh1), eh2(kEh2), eh3(kEh3);
    eh1.raw({0xB8}).d32(kFi1).jmp(kTramp);
    eh2.raw({0xB8}).d32(kFi2).jmp(kTramp);
    eh3.raw({0xB8}).d32(kFi3).jmp(kTramp);

    for (const Asm* a : {&f1, &f2, &f3, &raw, &tramp, &eh1, &eh2, &eh3}) {
        EXPECT_TRUE(memory.write_bytes(a->base, a->bytes.data(),
                                       a->bytes.size()).is_ok());
    }

    const Addr on_catch = thunk("probe.dll", "on_catch");
    const std::pair<Addr, u8> catches[] = {{kCatchA, 'A'}, {kCatchB, 'B'}};
    for (const auto& [at, id] : catches) {
        Asm c(at);
        c.raw({0xFF, 0x75, 0xFC, 0x55, 0x6A, id}).call(on_catch)
            .raw({0x83, 0xC4, 0x0C, 0xB8}).d32(cont).raw({0xC3});
        EXPECT_TRUE(memory.write_bytes(c.base, c.bytes.data(), c.bytes.size()).is_ok());
    }
    const Addr on_unwind = thunk("probe.dll", "on_unwind");
    for (int id = 0; id < 6; ++id) {
        Asm u(unwind_funclet(id));
        u.raw({0x55, 0xFF, 0x75, 0xFC, 0x6A, static_cast<u8>(id)}).call(on_unwind)
            .raw({0x83, 0xC4, 0x0C, 0xC3});
        EXPECT_TRUE(memory.write_bytes(u.base, u.bytes.data(), u.bytes.size()).is_ok());
    }
}

void Replay::write_do_throw() {
    Asm a(kDoThrow);
    a.raw({0x55, 0x89, 0xE5, 0x83, 0xEC, 0x30});
    auto local = [&](i32 disp, u32 value) {
        a.raw({0xC7, 0x45, static_cast<u8>(disp)}).d32(value);
    };
    auto note_and_throw = [&](int ti, u8 object_disp, bool pointer) {
        const Addr note = thunk("probe.dll", "on_note");
        if (pointer) {
            // on_note(obj = the pointee, eobj = the pointer's slot)
            a.raw({0x8D, 0x45, object_disp, 0x50, 0x68})
                .d32(setup.throw_kind == kThrowPD ? kDObject : 0);
        } else {
            a.raw({0x6A, 0x00, 0x8D, 0x45, object_disp, 0x50});
        }
        a.call(note).raw({0x83, 0xC4, 0x08, 0x68}).d32(throw_info(ti))
            .raw({0x8D, 0x45, object_disp, 0x50})
            .call(thunk("msvcrt.dll", "_CxxThrowException"));
    };
    switch (setup.throw_kind) {
    case kThrowInt:
        local(-0x20, 42);
        note_and_throw(kTiInt, 0xE0, false);
        break;
    case kThrowT:
        local(-0x20, 0x7); local(-0x1C, 0x11); local(-0x18, 0x22);
        note_and_throw(kTiT, 0xE0, false);
        break;
    case kThrowD:
        local(-0x20, 0xd0); local(-0x1C, 0xd1); local(-0x18, 0xb0);
        local(-0x14, 0xb1);
        note_and_throw(kTiD, 0xE0, false);
        break;
    case kThrowV:
        local(-0x20, kVbtable); local(-0x1C, 0x55); local(-0x18, 0x66);
        local(-0x14, 0x70); local(-0x10, 0x71);
        note_and_throw(kTiV, 0xE0, false);
        break;
    case kThrowPD:
        local(-0x24, kDObject);
        note_and_throw(kTiPD, 0xDC, true);
        break;
    case kThrowNullPD:
        local(-0x24, 0);
        note_and_throw(kTiPD, 0xDC, true);
        break;
    case kThrowAV:
        a.raw({0x31, 0xC0, 0xC7, 0x00}).d32(1);
        break;
    }
    a.raw({0x89, 0xEC, 0x5D, 0xC3});
    EXPECT_TRUE(memory.write_bytes(a.base, a.bytes.data(), a.bytes.size()).is_ok());
}

void Replay::write_members() {
    // __thiscall T::T(const T&): the probe's COPY_CTOR, on_copy(this, src,
    // size, extra, has_extra).
    const Addr on_copy = thunk("probe.dll", "on_copy");
    struct Copy { Addr at; u8 size, has_extra; vitreo::u16 pop; };
    const Copy copies[] = {{kCopyT, 12, 0, 4}, {kCopyTVbase, 12, 1, 8},
                           {kCopyB, 8, 0, 4}};
    for (const Copy& c : copies) {
        Asm a(c.at);
        a.raw({0x56, 0x89, 0xCE, 0x6A, c.has_extra, 0xFF, 0x74, 0x24, 0x10, 0x6A,
               c.size, 0xFF, 0x74, 0x24, 0x14, 0x56})
            .call(on_copy)
            .raw({0x83, 0xC4, 0x14, 0x89, 0xF0, 0x5E, 0xC2,
                  static_cast<u8>(c.pop), static_cast<u8>(c.pop >> 8)});
        EXPECT_TRUE(memory.write_bytes(a.base, a.bytes.data(), a.bytes.size()).is_ok());
    }
    Asm d(kDtorObj);
    d.raw({0x51}).call(thunk("probe.dll", "on_dtor_obj")).raw({0x83, 0xC4, 0x04, 0xC3});
    EXPECT_TRUE(memory.write_bytes(d.base, d.bytes.data(), d.bytes.size()).is_ok());
}

// main = the probe's child(): save FS:[0] (setjmp), run_guarded(f1) under the
// guard registration, "done". The guard handler longjmps to `resume`.
void Replay::write_main_and_guard() {
    Asm a(kMain);
    a.raw({0x53, 0x56, 0x57, 0x55, 0x64, 0xA1}).d32(0)
        .raw({0xA3}).d32(kSavedHead)
        .raw({0x89, 0x25}).d32(kSavedEsp)
        .raw({0x68}).d32(kGuard)
        .raw({0x64, 0xFF, 0x35}).d32(0)
        .raw({0x64, 0x89, 0x25}).d32(0)
        .call(kF1)
        .raw({0x8B, 0x04, 0x24, 0x64, 0xA3}).d32(0)
        .raw({0x83, 0xC4, 0x08});
    // resume: mov esp,[saved_esp]; mov eax,[saved_head]; mov fs:[0],eax;
    // call on_resumed -- 22 bytes, then done.
    resume = a.here() + 5;
    a.jmp(resume + 22);
    a.raw({0x8B, 0x25}).d32(kSavedEsp)
        .raw({0xA1}).d32(kSavedHead)
        .raw({0x64, 0xA3}).d32(0)
        .call(thunk("probe.dll", "on_resumed"));
    a.call(thunk("probe.dll", "on_done"))
        .raw({0x5D, 0x5F, 0x5E, 0x5B, 0x31, 0xC0, 0xC3});
    EXPECT_TRUE(memory.write_bytes(a.base, a.bytes.data(), a.bytes.size()).is_ok());

    // int __cdecl guard(EXCEPTION_RECORD*, void* frame, CONTEXT*, void*)
    Asm g(kGuard);
    g.raw({0x8B, 0x44, 0x24, 0x04, 0x50}).call(thunk("probe.dll", "on_guard"))
        .raw({0x83, 0xC4, 0x04,
              0x83, 0xF8, 0x02, 0x73, 0x01, 0xC3,       // < 2: return it
              0x31, 0xC9, 0x83, 0xF8, 0x03, 0x74, 0x04, // 3: NULL record
              0x8B, 0x4C, 0x24, 0x04,
              0x6A, 0x00, 0x51, 0x6A, 0x00, 0xFF, 0x74, 0x24, 0x14})
        .call(thunk("kernel32.dll", "RtlUnwind"))
        .call(thunk("probe.dll", "on_rtl_returned"))
        .jmp(resume);
    EXPECT_TRUE(memory.write_bytes(g.base, g.bytes.data(), g.bytes.size()).is_ok());
}

void Replay::write_code() {
    write_frames();
    write_do_throw();
    write_members();
    write_main_and_guard();
}

const char* const kScenarios[] = {
    "int-value", "int-ref", "int-ellipsis", "second-handler", "no-raw-frame",
    "state-minus1", "catch-high",
    "copy-ctor", "copy-memcpy", "copy-vbase", "copy-ref", "copy-ellipsis",
    "copy-no-dtor", "copy-byref-only-value", "copy-byref-only-ref",
    "base-ref", "base-value-copy", "base-value-memcpy", "vbase-ref",
    "ptr-base", "ptr-null", "ptr-ref",
    "seh-unwind", "seh-unwind-ehs", "seh-unwind-null", "seh-unwind-null-ehs",
    "uncaught",
    "av-520-f0-adj0-ellipsis", "av-520-f1-adj0-ellipsis",
    "av-520-f0-adj40-ellipsis",
    "av-521-f0-adj0-ellipsis", "av-521-f1-adj0-ellipsis",
    "av-522-f0-adj0-ellipsis", "av-522-f1-adj0-ellipsis",
    "av-522-f2-adj0-ellipsis", "av-522-f4-adj0-ellipsis",
    "av-522-f0-adj40-ellipsis", "av-522-f1-adj40-ellipsis",
    "av-522-f0-adj8-ellipsis", "av-522-f0-adj1-ellipsis",
    "av-522-f0-adj0-int", "av-522-f0-adj0-inner-ehs",
    "cxx-522-f1-adj0-ellipsis", "cxx-522-f1-adj40-ellipsis",
};

}  // namespace

// Windows runs the catch funclet under the personality's own registration
// (head=other); Vitreo's catch entry links the catching frame instead, so
// the catch rows are compared without head= (plan-compensating-logic 8.2).
TEST(CxxEh32PersonalityTest, FuncletsCopiesAndHandlersMatchWindows) {
    vitreo::winapi::clear_vectored_exception_handlers_for_test();
    const u64 previous_filter =
        vitreo::winapi::set_unhandled_exception_filter_guest(0);
    for (const char* name : kScenarios) {
        SCOPED_TRACE(name);
        const Expected expected = expected_rows(name);
        ASSERT_FALSE(expected.rows.empty());
        ProbeSetup setup;
        ASSERT_TRUE(make_setup(name, setup));
        Replay replay(setup);
        const u32 exit_code = replay.run();
        std::vector<std::string> rows;
        for (const std::string& row : replay.rows) {
            rows.push_back(strip_catch_head(row));
        }
        EXPECT_EQ(rows, expected.rows);
        EXPECT_EQ(exit_code, expected.exit_code);
    }
    (void)vitreo::winapi::set_unhandled_exception_filter_guest(previous_filter);
}
