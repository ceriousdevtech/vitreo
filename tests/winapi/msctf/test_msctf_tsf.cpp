// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_msctf_tsf.cpp
/// @brief The Text Services Framework of msctf.dll, x86 and x64.
///
/// Each test makes the calls of one section of the Windows 11 probe
/// (tools/oracle_probe/msctf_tsf_probe.cpp) and writes the lines the probe
/// writes; they must appear in that order in
/// tests/oracle_data/msctf_tsf_probe{32,64}.expected. The caller's sinks, text
/// store and edit sessions are host fakes behind guest vtables, user32 and
/// oleaut32 are fakes too. The measured machine had no foreground window, so
/// the focus test follows Learn (ITfThreadMgr::AssociateFocus,
/// ITfThreadMgrEventSink::OnSetFocus, ITfThreadFocusSink) and says so.

#include "../ole32/com_test_common.hpp"

#include <winapi/ui/msctf/msctf.hpp>
#include <winapi/ui/msctf/tsf_internal.hpp>

#include <cstdarg>
#include <map>
#include <set>

namespace {

using namespace vitreo::winapi::tsf;

constexpr Guid kThreadMgr{0x529a9e6bu, 0x6587u, 0x4f23u, {0xab, 0x9e, 0x9c, 0x7d, 0x68, 0x3e, 0x3c, 0x50}};
constexpr Guid kProfiles{0x33c53a50u, 0xf456u, 0x4884u, {0xb0, 0x49, 0x85, 0xfd, 0x64, 0x3e, 0xcf, 0xed}};
constexpr Guid kLangBarMgr{0xebb08c45u, 0x6c4au, 0x4fdcu, {0xae, 0x53, 0x4e, 0xb8, 0xc4, 0xc7, 0xdb, 0x8e}};
constexpr Guid kDisplayAttributeMgr{0x3ce74de4u, 0x53d3u, 0x4d74u, {0x8b, 0x83, 0x43, 0x1b, 0x38, 0x28, 0xba, 0x53}};
constexpr Guid kCategoryMgr{0xa4b544a1u, 0x438du, 0x4b41u, {0x93, 0x25, 0x86, 0x95, 0x23, 0xe2, 0xd6, 0xc7}};
constexpr Guid kLangBarItemMgr{0xb9931692u, 0xa2b3u, 0x4fabu, {0xbf, 0x33, 0x9e, 0xc6, 0xf9, 0xfb, 0x96, 0xac}};
constexpr Guid kUnknownGuid{0x12345678u, 0x1111u, 0x2222u, {1, 2, 3, 4, 5, 6, 7, 8}};

std::string text(const char* format, ...) {
    char buffer[512];
    va_list args;
    va_start(args, format);
    std::vsnprintf(buffer, sizeof buffer, format, args);
    va_end(args);
    return buffer;
}

class TsfTest : public ::testing::TestWithParam<bool> {
protected:
    static constexpr GuestAddr DATA = 0x00100000, STACK = 0x00200000, FAKE_FN = 0x00300000, FAKES = 0x00310000,
                               FAKE_VTBL = 0x00318000, COM = ComCoreManager::COM_SCRATCH_BASE;
    static constexpr u32 kSlots = 32, kWindow = 0x00010010u, kOtherWindow = 0x00010020u;
    static constexpr u32 kLayout = 0x04090409u;

    bool is64() const { return GetParam(); }
    GuestAddr ps() const { return is64() ? 8u : 4u; }

    /// A caller's COM object: what it answers and what it was called with.
    struct Fake {
        u32 refs = 1;
        std::set<std::string> accepts;  // empty: every interface
        std::function<u32(u32 slot, const u64* args)> method;
    };

    void SetUp() override {
        for (auto [base, size] : {std::pair{DATA, 0x10000u}, std::pair{STACK, 0x8000u}, std::pair{FAKE_FN, 0x20000u}}) {
            ASSERT_TRUE(memory_.map_region(base, size, MemoryProtection::ReadWrite).is_ok());
        }
        ASSERT_TRUE(memory_.map_region(COM, ComCoreManager::COM_SCRATCH_SIZE, MemoryProtection::ReadWrite).is_ok());
        if (is64()) cpu_.init_long_mode(); else cpu_.init_protected_mode();
        ASSERT_TRUE(registry_.register_dll("ole32.dll", create_com_core_thunks(mgr_)).is_ok());
        ASSERT_TRUE(registry_.register_dll("kernel32.dll", fake_kernel32()).is_ok());
        ASSERT_TRUE(registry_.register_dll("user32.dll", fake_user32()).is_ok());
        ASSERT_TRUE(registry_.register_dll("oleaut32.dll", fake_oleaut32()).is_ok());
        ASSERT_TRUE(registry_.register_dll("msctf.dll", create_msctf_thunks(nullptr, &mgr_)).is_ok());
        mgr_.set_thunk_registry(&registry_);
        for (u32 slot = 0; slot < kSlots; ++slot) wptr(FAKE_VTBL + slot * ps(), FAKE_FN + slot * 0x10u);
        mgr_.set_guest_call([this](GuestAddr fn, const u64* args, usize count, bool) { return guest_call(fn, args, count); });
        tsf_ = tsf_of(mgr_);
        load_rows();
    }

    // ---- the guest side -----------------------------------------------------
    u64 guest_call(GuestAddr fn, const u64* args, usize count) {
        if (fn >= FAKE_FN && fn < FAKE_FN + kSlots * 0x10u) return fake_call(static_cast<u32>((fn - FAKE_FN) / 0x10u), args);
        auto handler = registry_.resolve_handler(fn);
        if (handler.is_err()) { ADD_FAILURE() << "unexpected guest call 0x" << std::hex << fn; return 0; }
        return invoke([&](Marshaler& m) { (*handler.value())(m); }, args, count);
    }
    /// Runs @p body in a nested call frame that holds @p args.
    u64 invoke(const std::function<void(Marshaler&)>& body, const u64* args, usize count) {
        const auto saved = cpu_.gpr;
        const GuestAddr frame = STACK + 0x7800 - depth_ * 0x100;
        ++depth_;
        cpu_.set_sp(frame);
        u64* regs[4] = {&cpu_.gpr.rcx, &cpu_.gpr.rdx, &cpu_.gpr.r8, &cpu_.gpr.r9};
        for (usize i = 0; i < count; ++i) {
            if (!is64()) (void)memory_.write_u32(frame + 4 + i * 4, static_cast<u32>(args[i]));
            else if (i < 4) *regs[i] = args[i];
            else (void)memory_.write_u64(frame + 0x28 + (i - 4) * 8, args[i]);
        }
        Marshaler m(memory_);
        m.attach_cpu(cpu_);
        body(m);
        const u64 result = is64() ? cpu_.gpr.rax : static_cast<u32>(cpu_.gpr.rax);
        --depth_;
        cpu_.gpr = saved;
        return result;
    }
    u32 call(GuestAddr self, u32 slot, std::initializer_list<u64> rest = {}) {
        const GuestAddr table = static_cast<GuestAddr>(rptr(self));
        std::vector<u64> args{self};
        args.insert(args.end(), rest.begin(), rest.end());
        return static_cast<u32>(guest_call(static_cast<GuestAddr>(rptr(table + slot * ps())), args.data(), args.size()));
    }
    u32 exported(const char* name, std::initializer_list<u64> args) {
        const auto fn = registry_.get_thunk_address("msctf.dll", name);
        if (fn.is_err()) { ADD_FAILURE() << "no export " << name; return 0xFFFFFFFFu; }
        return static_cast<u32>(guest_call(fn.value(), args.begin(), args.size()));
    }
    GuestAddr fake(std::function<u32(u32, const u64*)> method = {}, std::set<std::string> accepts = {}) {
        const GuestAddr at = FAKES + static_cast<GuestAddr>(fakes_.size()) * 0x10u;
        wptr(at, FAKE_VTBL);
        fakes_[at] = Fake{1, std::move(accepts), std::move(method)};
        return at;
    }
    u32 fake_call(u32 slot, const u64* args) {
        auto it = fakes_.find(static_cast<GuestAddr>(args[0]));
        if (it == fakes_.end()) { ADD_FAILURE() << "unknown fake object"; return E_UNEXPECTED_; }
        Fake& f = it->second;
        if (slot == 1) return ++f.refs;
        if (slot == 2) return --f.refs;
        if (slot == 0) {
            const auto iid = guid_from(static_cast<GuestAddr>(args[1]));
            const bool yes = f.accepts.empty() || f.accepts.contains(key(iid));
            wptr(static_cast<GuestAddr>(args[2]), yes ? args[0] : 0);
            f.refs += yes;
            return yes ? S_OK_ : E_NOINTERFACE_;
        }
        return f.method ? f.method(slot, args) : S_OK_;
    }
    static std::string key(const Guid& g) { return std::string(reinterpret_cast<const char*>(&g), sizeof g); }
    u32 refs(GuestAddr f) { return fakes_.at(f).refs; }

    static ExportEntry entry(const char* name, std::function<void(Marshaler&)> fn) { return ExportEntry{name, 0, std::move(fn), 0}; }
    DllExports fake_kernel32() {
        DllExports e;
        e.entries.push_back(entry("GetCurrentThreadId", [](Marshaler& m) { m.set_return(77); }));
        e.entries.push_back(entry("GetModuleHandleW", [](Marshaler& m) { m.set_return(0x400000); }));
        return e;
    }
    DllExports fake_user32() {
        DllExports e;
        const auto add = [&](const char* name, std::function<void(Marshaler&)> fn) { e.entries.push_back(entry(name, std::move(fn))); };
        add("GetForegroundWindow", [this](Marshaler& m) { m.set_return(foreground_); });
        add("GetWindowThreadProcessId", [](Marshaler& m) { m.set_return(m.arg32(0) == kWindow || m.arg32(0) == kOtherWindow ? 77 : 5); });
        add("IsWindow", [](Marshaler& m) { m.set_return(m.arg32(0) == kWindow || m.arg32(0) == kOtherWindow); });
        add("GetKeyboardLayout", [](Marshaler& m) { m.set_return(kLayout); });
        add("GetKeyboardLayoutList", [this](Marshaler& m) {
            if (m.arg32(0) != 0) wptr(m.arg_ptr(1), kLayout);
            m.set_return(1);
        });
        add("RegisterClassExW", [this](Marshaler& m) {
            window_proc_ = static_cast<GuestAddr>(rptr(m.arg_ptr(0) + 8));
            EXPECT_EQ(memory_.read_u32(m.arg_ptr(0)).value_or(0), is64() ? 80u : 48u);
            m.set_return(0xC001);
        });
        add("CreateWindowExW", [](Marshaler& m) { m.set_return(0x00020020); });
        add("DestroyWindow", [](Marshaler& m) { m.set_return(1); });
        add("PostMessageW", [this](Marshaler& m) { posted_.push_back({m.arg32(0), m.arg32(1)}); m.set_return(1); });
        add("DefWindowProcW", [](Marshaler& m) { m.set_return(0x1234); });
        return e;
    }
    DllExports fake_oleaut32() {
        DllExports e;
        const auto string = [this](Marshaler& m, bool counted) {
            std::vector<u16> chars;
            for (u32 i = 0; counted ? i < m.arg32(1) : memory_.read_u16(m.arg_ptr(0) + i * 2).value_or(0) != 0; ++i) {
                chars.push_back(memory_.read_u16(m.arg_ptr(0) + i * 2).value_or(0));
            }
            const GuestAddr at = mgr_.co_task_mem_alloc_guest(chars.size() * 2 + 8);
            (void)memory_.write_u32(at, static_cast<u32>(chars.size() * 2));
            for (usize i = 0; i < chars.size(); ++i) (void)memory_.write_u16(at + 4 + i * 2, chars[i]);
            m.set_return(at + 4);
        };
        e.entries.push_back(entry("SysAllocString", [string](Marshaler& m) { string(m, false); }));
        e.entries.push_back(entry("SysAllocStringLen", [string](Marshaler& m) { string(m, true); }));
        e.entries.push_back(entry("VariantClear", [](Marshaler& m) { m.set_return(0); }));
        return e;
    }

    // ---- memory ---------------------------------------------------------------
    void wptr(GuestAddr at, u64 v) {
        if (is64()) (void)memory_.write_u64(at, v); else (void)memory_.write_u32(at, static_cast<u32>(v));
    }
    u64 rptr(GuestAddr at) { return is64() ? memory_.read_u64(at).value_or(0) : memory_.read_u32(at).value_or(0); }
    u32 r32(GuestAddr at) { return memory_.read_u32(at).value_or(0xDEADDEADu); }
    Guid guid_from(GuestAddr at) {
        Guid g{};
        (void)memory_.read_bytes(at, reinterpret_cast<Byte*>(&g), sizeof g);
        return g;
    }
    GuestAddr guid_at(const Guid& g, u32 index = 0) {
        const GuestAddr at = DATA + 0x100 + index * 0x10;
        (void)memory_.write_bytes(at, reinterpret_cast<const Byte*>(&g), sizeof g);
        return at;
    }
    /// An out parameter, filled with a pattern.
    GuestAddr out(u32 index = 0) {
        const GuestAddr at = DATA + 0x400 + index * 0x80;
        for (u32 i = 0; i < 0x80; i += 4) (void)memory_.write_u32(at + i, 0x77777777u);
        return at;
    }
    u32 create(const Guid& clsid, const Guid& iid, GuestAddr& object, GuestAddr outer = 0) {
        u32 hr = 0xFFFFFFFFu;
        const GuestAddr ppv = DATA + 0x80;
        wptr(ppv, 0x77);
        (void)invoke([&](Marshaler& m) { hr = tsf_create_instance(*tsf_, m, clsid, outer, iid, ppv).value_or(0x80040154u); }, nullptr, 0);
        object = static_cast<GuestAddr>(rptr(ppv));
        return hr;
    }
    GuestAddr create(const Guid& clsid, Iface iface) {
        GuestAddr object = 0;
        EXPECT_EQ(create(clsid, iid_of(iface), object), S_OK_);
        return object;
    }
    GuestAddr query(GuestAddr object, Iface iface) {
        const GuestAddr at = DATA + 0x90;
        EXPECT_EQ(call(object, 0, {guid_at(iid_of(iface), 9), at}), S_OK_);
        return static_cast<GuestAddr>(rptr(at));
    }
    u32 release(GuestAddr object) { return call(object, 2); }

    // ---- the measured rows ----------------------------------------------------
    void load_rows() {
        std::ifstream in(std::filesystem::path(VITREO_ORACLE_PROBE_DIR) /
                         (is64() ? "msctf_tsf_probe64.expected" : "msctf_tsf_probe32.expected"));
        std::string section;
        for (std::string line; std::getline(in, line);) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.rfind("== ", 0) == 0) section = line.substr(3);
            else rows_[section].push_back(line);
        }
        ASSERT_FALSE(rows_.empty());
    }
    void at_section(const char* name, const char* after = nullptr) {
        section_ = name;
        next_ = 0;
        if (after != nullptr) say(after);
    }
    /// @p line must follow the previous one in the section.
    void say(const std::string& line) {
        const auto& rows = rows_[section_];
        for (usize i = next_; i < rows.size(); ++i) {
            if (rows[i] == line) { next_ = i + 1; return; }
        }
        ADD_FAILURE() << "Windows has no \"" << line << "\" after row " << next_ << " of \"" << section_ << "\"";
    }
    void hr(const char* what, u32 value) { say(text("%s hr=%08x", what, value)); }

    /// A sink that writes the probe's event lines for a document event.
    GuestAddr event_sink(std::map<GuestAddr, std::string>& names) {
        return fake([this, &names](u32 slot, const u64* args) -> u32 {
            constexpr const char* events[] = {"OnInitDocumentMgr", "OnUninitDocumentMgr", "OnSetFocus", "OnPushContext", "OnPopContext"};
            events_.push_back(slot);
            if (slot != 5) say(text("  [event] %s %s", events[slot - 3], names[static_cast<GuestAddr>(args[1])].c_str()));
            return S_OK_;
        });
    }

    GuestMemory memory_;
    cpu::CpuState cpu_{};
    HandleTable handles_;
    VirtualMemoryManager vmm_{memory_};
    HeapManager heap_{vmm_, memory_, handles_};
    ComTaskMemoryManager task_memory_{heap_};
    ComCoreManager mgr_{task_memory_};
    ThunkRegistry registry_{is64() ? 0x7FFB00000000ull : 0x70000000ull};
    std::shared_ptr<Tsf> tsf_;
    std::map<GuestAddr, Fake> fakes_;
    std::map<std::string, std::vector<std::string>> rows_;
    std::string section_;
    usize next_ = 0;
    u32 depth_ = 0;
    u32 foreground_ = 0;
    GuestAddr window_proc_ = 0;
    std::vector<std::pair<u32, u32>> posted_;
    std::vector<u32> events_;
};

INSTANTIATE_TEST_SUITE_P(Bitness, TsfTest, ::testing::Bool(),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

TEST_P(TsfTest, CreatesItsClasses) {
    struct Class { const char* name; const Guid* clsid; Iface iface; const char* creator; };
    const Class classes[] = {
        {"ThreadMgr", &kThreadMgr, Iface::ITfThreadMgr, "TF_CreateThreadMgr"},
        {"InputProcessorProfiles", &kProfiles, Iface::ITfInputProcessorProfiles, "TF_CreateInputProcessorProfiles"},
        {"LangBarMgr", &kLangBarMgr, Iface::ITfLangBarMgr, "TF_CreateLangBarMgr"},
        {"DisplayAttributeMgr", &kDisplayAttributeMgr, Iface::ITfDisplayAttributeMgr, "TF_CreateDisplayAttributeMgr"},
        {"CategoryMgr", &kCategoryMgr, Iface::ITfCategoryMgr, "TF_CreateCategoryMgr"},
        {"LangBarItemMgr", &kLangBarItemMgr, Iface::ITfLangBarItemMgr, "TF_CreateLangBarItemMgr"},
    };
    at_section("create");
    GuestAddr p = 0;
    u32 got = exported("TF_GetThreadMgr", {out()});
    say(text("TF_GetThreadMgr before any hr=%08x %s", got, rptr(out(1) - 0x80) == 0 ? "NULL" : "set"));
    hr("TF_GetThreadMgr(NULL)", exported("TF_GetThreadMgr", {0}));
    hr("TF_CreateThreadMgr(NULL)", exported("TF_CreateThreadMgr", {0}));
    for (const Class& c : classes) {
        GuestAddr a = 0, b = 0;
        const u32 first = create(*c.clsid, iid_of(c.iface), a), second = create(*c.clsid, iid_of(c.iface), b);
        say(text("create %s %08x %08x second is %s", c.name, first, second, a == b ? "the same object" : "a new object"));
        got = create(*c.clsid, kUnknownGuid, p);
        say(text("create %s wrong iid %08x %s", c.name, got, p == 0 ? "NULL" : "set"));
        got = create(*c.clsid, iid_of(Iface::IUnknown), p, a);
        say(text("create %s aggregated %08x %s", c.name, got, p == 0 ? "NULL" : "set"));
        (void)invoke([&](Marshaler& m) {
            got = tsf_get_class_object(*tsf_, m, *c.clsid, iid_of(Iface::IClassFactory), DATA + 0x80).value_or(0x80040154u);
        }, nullptr, 0);
        say(text("class object %s %08x", c.name, got));
        const GuestAddr factory = static_cast<GuestAddr>(rptr(DATA + 0x80));
        EXPECT_EQ(call(factory, slot::IClassFactory_CreateInstance, {0, guid_at(iid_of(c.iface)), out()}), S_OK_);
        EXPECT_EQ(release(static_cast<GuestAddr>(rptr(DATA + 0x400))), a == b ? 2u : 0u);
        EXPECT_EQ(release(factory), 0u);
        say(text("release second %u", release(b)));
        say(text("release first %u", release(a)));
    }
    for (const Class& c : {classes[0], classes[1], classes[3], classes[2], classes[5], classes[4]}) {
        got = exported(c.creator, {out()});
        p = static_cast<GuestAddr>(rptr(DATA + 0x400));
        say(text("%s hr=%08x %s release %u", c.creator, got, p != 0 ? "set" : "NULL", release(p)));
    }
}

TEST_P(TsfTest, EveryListedInterfaceIsTheSameObject) {
    // "<object>: I1= I2 ...": the interfaces; '=' marks the created pointer.
    const std::pair<const char*, const Guid*> objects[] = {
        {"ThreadMgr", &kThreadMgr}, {"InputProcessorProfiles", &kProfiles}, {"LangBarMgr", &kLangBarMgr},
        {"DisplayAttributeMgr", &kDisplayAttributeMgr}, {"CategoryMgr", &kCategoryMgr}, {"LangBarItemMgr", &kLangBarItemMgr}};
    std::map<std::string, Iface> by_name{
#define TSF_INTERFACE(name, base, ...) {#name, Iface::name},
#include "winapi/ui/msctf/tsf_interfaces.inc"
#undef TSF_INTERFACE
    };
    for (const auto& [name, clsid] : objects) {
        std::string row;
        for (const auto& r : rows_["create"]) if (r.rfind(std::string(name) + ": ", 0) == 0) row = r.substr(std::strlen(name) + 2);
        ASSERT_FALSE(row.empty()) << name;
        std::set<std::string> listed;
        std::istringstream words(row.substr(0, row.find(" |")));
        for (std::string w; words >> w;) listed.insert(w.back() == '=' ? w.substr(0, w.size() - 1) : w);
        const GuestAddr object = create(*clsid, Iface::IUnknown);
        for (const auto& [iface_name, iface] : by_name) {
            const GuestAddr at = DATA + 0x90;
            const u32 got = call(object, 0, {guid_at(iid_of(iface)), at});
            EXPECT_EQ(got == S_OK_, listed.contains(iface_name)) << name << " " << iface_name;
            if (got != S_OK_) { EXPECT_EQ(got, E_NOINTERFACE_); EXPECT_EQ(rptr(at), 0u); continue; }
            const GuestAddr other = static_cast<GuestAddr>(rptr(at));
            EXPECT_EQ(query(other, Iface::IUnknown), object) << name << " " << iface_name;
            (void)release(object);
            (void)release(other);
        }
        EXPECT_EQ(release(object), 0u);
    }
}

TEST_P(TsfTest, ActivatesPerThreadAndCounts) {
    at_section("thread manager");
    const GuestAddr tm = create(kThreadMgr, Iface::ITfThreadMgr), ex = query(tm, Iface::ITfThreadMgrEx);
    const auto flags = [&] {
        hr("GetActiveFlags", call(ex, slot::ITfThreadMgrEx_GetActiveFlags, {out()}));
        say(text("flags %x", r32(DATA + 0x400)));
    };
    hr("GetActiveFlags inactive", call(ex, slot::ITfThreadMgrEx_GetActiveFlags, {out()}));
    say(text("flags %x", r32(DATA + 0x400)));
    hr("GetActiveFlags NULL", call(ex, slot::ITfThreadMgrEx_GetActiveFlags, {0}));
    hr("Deactivate inactive", call(tm, slot::ITfThreadMgr_Deactivate));
    hr("Activate(NULL)", call(tm, slot::ITfThreadMgr_Activate, {0}));
    hr("Activate", call(tm, slot::ITfThreadMgr_Activate, {out(0)}));
    hr("Activate again", call(tm, slot::ITfThreadMgr_Activate, {out(1)}));
    const u32 id = r32(DATA + 0x400);
    say(text("client id nonzero %d same %d", id != 0, id == r32(DATA + 0x480)));
    flags();
    hr("Deactivate", call(tm, slot::ITfThreadMgr_Deactivate));
    flags();
    hr("Deactivate", call(tm, slot::ITfThreadMgr_Deactivate));
    flags();
    hr("Deactivate extra", call(tm, slot::ITfThreadMgr_Deactivate));
    for (const u32 wanted : {0u, 1u, 2u, 4u, 8u, 0x10u, 0x20u, 0x40u, 0x80u, 0x7Fu, 0x80000000u}) {
        const u32 got = call(ex, slot::ITfThreadMgrEx_ActivateEx, {out(), wanted});
        const u32 given = r32(DATA + 0x400);
        (void)call(ex, slot::ITfThreadMgrEx_GetActiveFlags, {out()});
        std::string line = text("ActivateEx %x hr=%08x id %s flags %x", wanted, got, given != 0 ? "set" : "0", r32(DATA + 0x400));
        if (got == S_OK_) line += text(" deactivate %08x", call(tm, slot::ITfThreadMgr_Deactivate));
        say(line);
    }
    hr("ActivateEx 4", call(ex, slot::ITfThreadMgrEx_ActivateEx, {out(), 4}));
    hr("ActivateEx 0 on top", call(ex, slot::ITfThreadMgrEx_ActivateEx, {out(), 0}));
    (void)call(ex, slot::ITfThreadMgrEx_GetActiveFlags, {out()});
    say(text("flags %x", r32(DATA + 0x400)));
    hr("IsThreadFocus", call(tm, slot::ITfThreadMgr_IsThreadFocus, {out()}));
    say(text("thread focus %u", r32(DATA + 0x400)));
    hr("IsThreadFocus NULL", call(tm, slot::ITfThreadMgr_IsThreadFocus, {0}));
    const GuestAddr feed = query(tm, Iface::ITfConfigureSystemKeystrokeFeed);
    const auto enable = [&](const char* what) { hr(what, call(feed, slot::ITfConfigureSystemKeystrokeFeed_EnableSystemKeystrokeFeed)); };
    const auto disable = [&] { hr("Disable feed", call(feed, slot::ITfConfigureSystemKeystrokeFeed_DisableSystemKeystrokeFeed)); };
    enable("Enable feed first"); disable(); disable(); enable("Enable feed"); enable("Enable feed"); enable("Enable feed");
    const GuestAddr two = query(tm, Iface::ITfThreadMgr2);
    for (int i = 0; i < 2; ++i) hr("Suspend keys", call(two, slot::ITfThreadMgr2_SuspendKeystrokeHandling));
    for (int i = 0; i < 3; ++i) hr("Resume keys", call(two, slot::ITfThreadMgr2_ResumeKeystrokeHandling));
    for (const GuestAddr p : {ex, feed, two}) (void)release(p);
    say(text("final release %u", release(tm)));
}

TEST_P(TsfTest, TakesTheMeasuredSinks) {
    at_section("sinks");
    const GuestAddr tm = create(kThreadMgr, Iface::ITfThreadMgr), source = query(tm, Iface::ITfSource);
    const std::pair<const char*, Called> sinks[] = {
#define TSF_CALLED(name, ...) {#name, Called::name},
#include "winapi/ui/msctf/tsf_interfaces.inc"
#undef TSF_CALLED
    };
    std::set<std::string> taken, measured;
    for (const auto& row : rows_["sinks"]) {
        if (row.rfind("threadmgr AdviseSink ", 0) == 0) measured.insert(row.substr(21, row.find(' ', 21) - 21));
    }
    for (const auto& [name, kind] : sinks) {
        const GuestAddr sink = fake();
        const u32 got = call(source, slot::ITfSource_AdviseSink, {guid_at(iid_of(kind)), sink, out()});
        const u32 cookie = r32(DATA + 0x400), held = refs(sink);
        if (got == CONNECT_E_CANNOTCONNECT_) { EXPECT_EQ(cookie, 0xFFFFFFFFu); continue; }
        taken.insert(name);
        const u32 off = call(source, slot::ITfSource_UnadviseSink, {cookie}), left = refs(sink);
        at_section("sinks");
        say(text("threadmgr AdviseSink %s %08x cookie set refs %u unadvise %08x refs %u again %08x", name, got, held, off,
                 left, call(source, slot::ITfSource_UnadviseSink, {cookie})));
    }
    EXPECT_EQ(taken, measured);
    at_section("sinks");
    const GuestAddr plain = fake({}, {key(iid_of(Iface::IUnknown))});
    const u32 got = call(source, slot::ITfSource_AdviseSink, {guid_at(iid_of(Called::ITfUIElementSink)), plain, out()});
    say(text("sink without the interface %08x cookie %d refs %u", got, static_cast<i32>(r32(DATA + 0x400)), refs(plain)));
    hr("AdviseSink NULL sink", call(source, slot::ITfSource_AdviseSink, {guid_at(iid_of(Called::ITfUIElementSink)), 0, out()}));
    hr("AdviseSink NULL cookie", call(source, slot::ITfSource_AdviseSink, {guid_at(iid_of(Called::ITfUIElementSink)), plain, 0}));
    hr("UnadviseSink 0", call(source, slot::ITfSource_UnadviseSink, {0}));
    hr("UnadviseSink -1", call(source, slot::ITfSource_UnadviseSink, {0xFFFFFFFFu}));
    hr("UnadviseSink random", call(source, slot::ITfSource_UnadviseSink, {0x5555}));
}

TEST_P(TsfTest, StacksContextsAndReportsThem) {
    at_section("documents");
    std::map<GuestAddr, std::string> names;
    const GuestAddr tm = create(kThreadMgr, Iface::ITfThreadMgr), source = query(tm, Iface::ITfSource);
    ASSERT_EQ(call(tm, slot::ITfThreadMgr_Activate, {out()}), S_OK_);
    const u32 id = r32(DATA + 0x400);
    ASSERT_EQ(call(source, slot::ITfSource_AdviseSink, {guid_at(iid_of(Called::ITfThreadMgrEventSink)), event_sink(names), out()}), S_OK_);
    const auto document = [&](const char* name) {
        hr("CreateDocumentMgr", call(tm, slot::ITfThreadMgr_CreateDocumentMgr, {out()}));
        const GuestAddr d = static_cast<GuestAddr>(rptr(DATA + 0x400));
        names[d] = name;
        return d;
    };
    hr("CreateDocumentMgr NULL", call(tm, slot::ITfThreadMgr_CreateDocumentMgr, {0}));
    const GuestAddr d1 = document("D1"), d2 = document("D2");
    hr("GetTop NULL", call(d1, slot::ITfDocumentMgr_GetTop, {0}));
    hr("Pop empty", call(d1, slot::ITfDocumentMgr_Pop, {0}));
    hr("Pop all empty", call(d1, slot::ITfDocumentMgr_Pop, {1}));
    hr("Pop bad flags", call(d1, slot::ITfDocumentMgr_Pop, {2}));
    const auto focus = [&](const char* what) {
        const u32 got = call(tm, slot::ITfThreadMgr_GetFocus, {out()});
        const GuestAddr p = static_cast<GuestAddr>(rptr(DATA + 0x400));
        say(text("%s %08x %s", what, got, p == 0 ? "NULL" : names[p].c_str()));
        if (p != 0) (void)release(p);
    };
    focus("GetFocus none");
    hr("GetFocus NULL", call(tm, slot::ITfThreadMgr_GetFocus, {0}));
    hr("SetFocus D1 (empty)", call(tm, slot::ITfThreadMgr_SetFocus, {d1}));
    focus("GetFocus");
    hr("SetFocus D1 again", call(tm, slot::ITfThreadMgr_SetFocus, {d1}));
    hr("SetFocus NULL", call(tm, slot::ITfThreadMgr_SetFocus, {0}));
    const auto context = [&](u64 client, u64 flags, GuestAddr punk, u64 ppic, u64 cookie) {
        return call(d1, slot::ITfDocumentMgr_CreateContext, {client, flags, punk, ppic, cookie});
    };
    hr("CreateContext NULL ppic", context(id, 0, 0, 0, out(1)));
    hr("CreateContext NULL cookie", context(id, 0, 0, out(), 0));
    u32 got = context(id, 0, 0, out(), out(1));
    say(text("CreateContext %08x cookie %u", got, r32(DATA + 0x480)));
    const GuestAddr c1 = static_cast<GuestAddr>(rptr(DATA + 0x400));
    names[c1] = "C1";
    ASSERT_EQ(context(id, 0, 0, out(), out(1)), S_OK_);
    const GuestAddr c2 = static_cast<GuestAddr>(rptr(DATA + 0x400));
    hr("CreateContext bad client", context(id + 1000, 0, 0, out(), out(1)));
    hr("Push NULL", call(d1, slot::ITfDocumentMgr_Push, {0}));
    hr("Push C1", call(d1, slot::ITfDocumentMgr_Push, {c1}));
    hr("Push C1 again", call(d1, slot::ITfDocumentMgr_Push, {c1}));
    hr("Push C1 on D2", call(d2, slot::ITfDocumentMgr_Push, {c1}));
    hr("Push C2", call(d1, slot::ITfDocumentMgr_Push, {c2}));
    const auto owner = [&](const char* what) {
        const u32 result = call(c1, slot::ITfContext_GetDocumentMgr, {out()});
        const GuestAddr p = static_cast<GuestAddr>(rptr(DATA + 0x400));
        say(text("%s %08x %s", what, result, p == 0 ? "NULL" : names[p].c_str()));
        if (p != 0) (void)release(p);
    };
    owner("C1 GetDocumentMgr");
    hr("EnumContexts", call(d1, slot::ITfDocumentMgr_EnumContexts, {out()}));
    const GuestAddr list = static_cast<GuestAddr>(rptr(DATA + 0x400));
    got = call(list, slot::IEnumTfContexts_Next, {4, out(), out(1)});
    say(text("Next 4 %08x fetched %u: %s %s", got, r32(DATA + 0x480), names[static_cast<GuestAddr>(rptr(DATA + 0x400))].c_str(),
             names[static_cast<GuestAddr>(rptr(DATA + 0x400 + ps()))].c_str()));
    hr("Next after end", call(list, slot::IEnumTfContexts_Next, {1, out(), out(1)}));
    say(text("fetched %u", r32(DATA + 0x480)));
    hr("Reset", call(list, slot::IEnumTfContexts_Reset));
    hr("Skip 1", call(list, slot::IEnumTfContexts_Skip, {1}));
    hr("Skip 9", call(list, slot::IEnumTfContexts_Skip, {9}));
    hr("EnumContexts NULL", call(d1, slot::ITfDocumentMgr_EnumContexts, {0}));
    hr("Pop", call(d1, slot::ITfDocumentMgr_Pop, {0}));
    hr("Pop all", call(d1, slot::ITfDocumentMgr_Pop, {1}));
    owner("popped C1 GetDocumentMgr");
    const auto associate = [&](u64 hwnd, u64 doc) { return call(tm, slot::ITfThreadMgr_AssociateFocus, {hwnd, doc, out()}); };
    const auto associated = [&](const char* what, u32 result) {
        const GuestAddr p = static_cast<GuestAddr>(rptr(DATA + 0x400));
        say(text("%s %08x prev %s", what, result, p == 0 ? "NULL" : names[p].c_str()));
    };
    associated("AssociateFocus D1", associate(kWindow, d1));
    associated("AssociateFocus D2", associate(kWindow, d2));
    associated("AssociateFocus NULL", associate(kWindow, 0));
    hr("AssociateFocus no window", associate(0, d1));
    hr("AssociateFocus bad window", associate(0x5555, d1));
    hr("AssociateFocus NULL prev", call(tm, slot::ITfThreadMgr_AssociateFocus, {kWindow, d1, 0}));
}

// Learn: AssociateFocus sets the focus to the document "when the window
// receives the focus"; OnSetFocus follows when the thread has the input focus.
TEST_P(TsfTest, FollowsTheWindowFocus) {
    const GuestAddr tm = create(kThreadMgr, Iface::ITfThreadMgr), source = query(tm, Iface::ITfSource);
    ASSERT_EQ(call(tm, slot::ITfThreadMgr_Activate, {out()}), S_OK_);
    ASSERT_EQ(call(tm, slot::ITfThreadMgr_CreateDocumentMgr, {out()}), S_OK_);
    const GuestAddr d = static_cast<GuestAddr>(rptr(DATA + 0x400));
    std::vector<std::pair<GuestAddr, GuestAddr>> changes;
    const GuestAddr events = fake([&](u32 slot, const u64* args) -> u32 {
        if (slot == 5) changes.emplace_back(static_cast<GuestAddr>(args[1]), static_cast<GuestAddr>(args[2]));
        return S_OK_;
    });
    std::vector<u32> thread_events;
    const GuestAddr thread = fake([&](u32 slot, const u64*) -> u32 { thread_events.push_back(slot); return S_OK_; });
    ASSERT_EQ(call(source, slot::ITfSource_AdviseSink, {guid_at(iid_of(Called::ITfThreadMgrEventSink)), events, out()}), S_OK_);
    ASSERT_EQ(call(source, slot::ITfSource_AdviseSink, {guid_at(iid_of(Called::ITfThreadFocusSink)), thread, out()}), S_OK_);
    ASSERT_EQ(call(tm, slot::ITfThreadMgr_AssociateFocus, {kWindow, d, out()}), S_OK_);
    const auto focus = [&](u32 hwnd, bool gained, u32 other) {
        (void)invoke([&](Marshaler& m) { tsf_window_focus_changed(*tsf_, m, hwnd, gained, other); }, nullptr, 0);
    };
    const auto current = [&] {
        const u32 got = call(tm, slot::ITfThreadMgr_GetFocus, {out()});
        const GuestAddr p = static_cast<GuestAddr>(rptr(DATA + 0x400));
        EXPECT_EQ(got, p == 0 ? S_FALSE_ : S_OK_);
        if (p != 0) (void)release(p);
        return p;
    };
    foreground_ = kWindow;
    focus(kWindow, true, 0);
    EXPECT_EQ(current(), d);
    EXPECT_EQ(changes, (std::vector<std::pair<GuestAddr, GuestAddr>>{{d, 0}}));
    focus(kWindow, false, kOtherWindow);  // to a window of the same thread
    focus(kOtherWindow, true, kWindow);
    EXPECT_EQ(current(), 0u);
    EXPECT_EQ(changes.size(), 2u);
    EXPECT_EQ(thread_events, (std::vector<u32>{3}));
    foreground_ = 0x9999;
    focus(kOtherWindow, false, 0);
    EXPECT_EQ(thread_events, (std::vector<u32>{3, 4}));
    // The app's own choice survives a window without a document.
    ASSERT_EQ(call(tm, slot::ITfThreadMgr_SetFocus, {d}), S_OK_);
    focus(kOtherWindow, true, 0);
    EXPECT_EQ(current(), d);
}

/// The probe's text store: "abcdef", a selection 1+1, a lock at once.
class TsfStoreTest : public TsfTest {
protected:
    void open(const char* store_text) {
        content_ = store_text;
        tm_ = create(kThreadMgr, Iface::ITfThreadMgr);
        ASSERT_EQ(call(tm_, slot::ITfThreadMgr_Activate, {out()}), S_OK_);
        client_ = r32(DATA + 0x400);
        ASSERT_EQ(call(tm_, slot::ITfThreadMgr_CreateDocumentMgr, {out()}), S_OK_);
        document_ = static_cast<GuestAddr>(rptr(DATA + 0x400));
        store_ = fake([this](u32 slot, const u64* args) { return store_method(slot, args); },
                      {key(iid_of(Iface::IUnknown)), key(iid_of(Called::ITextStoreACP))});
        ASSERT_EQ(call(document_, slot::ITfDocumentMgr_CreateContext, {client_, 0, store_, out(), out(1)}), S_OK_);
        context_ = static_cast<GuestAddr>(rptr(DATA + 0x400));
        EXPECT_NE(r32(DATA + 0x480), 0u);
        EXPECT_EQ(refs(store_), 2u);
        ASSERT_EQ(call(document_, slot::ITfDocumentMgr_Push, {context_}), S_OK_);
        EXPECT_NE(sink_, 0u);
        EXPECT_EQ(mask_, 0x1Fu);
    }
    u32 store_method(u32 slot, const u64* a) {
        const auto at = [&](usize i) { return static_cast<GuestAddr>(a[i]); };
        const auto put = [&](usize i, u32 v) { (void)memory_.write_u32(at(i), v); };
        calls_.push_back(slot);
        switch (slot) {
        case 3: sink_ = at(2); mask_ = static_cast<u32>(a[3]); (void)call(sink_, 1); return S_OK_;
        case 4: (void)release(sink_); sink_ = 0; return S_OK_;
        case 5: {
            const u32 wanted = static_cast<u32>(a[1]);
            if (holds_) { put(2, TF_S_ASYNC_); return S_OK_; }
            put(2, call(sink_, slot::ITextStoreACPSink_OnLockGranted, {wanted & 6u}));
            return S_OK_;
        }
        case 6: put(1, status_); (void)memory_.write_u32(at(1) + 4, 8); return S_OK_;
        case 7: put(4, static_cast<u32>(a[1])); put(5, static_cast<u32>(a[2])); return S_OK_;
        case 8:
            (void)memory_.write_u32(at(3), 1); (void)memory_.write_u32(at(3) + 4, 2);
            (void)memory_.write_u32(at(3) + 8, 2); (void)memory_.write_u32(at(3) + 12, 0);
            put(4, 1);
            return S_OK_;
        case 10: {
            const u32 start = static_cast<u32>(a[1]), length = static_cast<u32>(content_.size());
            const u32 end = static_cast<i32>(a[2]) < 0 ? length : std::min(static_cast<u32>(a[2]), length);
            const u32 n = start < end ? std::min(end - start, static_cast<u32>(a[4])) : 0;
            for (u32 i = 0; i < n; ++i) (void)memory_.write_u16(at(3) + i * 2, static_cast<u16>(content_[start + i]));
            put(5, n);
            (void)memory_.write_u32(at(6), n); (void)memory_.write_u32(at(6) + 4, 0);
            put(8, n != 0 ? 1 : 0);
            put(9, start + n);
            return S_OK_;
        }
        case 23: put(1, static_cast<u32>(content_.size())); return S_OK_;
        case 24: put(1, 9); return S_OK_;
        default: return E_NOTIMPL_;
        }
    }
    /// ITfContext::RequestEditSession; @p body runs as DoEditSession.
    u32 session(u32 flags, std::function<u32(u32 ec)> body) {
        last_ = fake([body = std::move(body)](u32 slot, const u64* args) -> u32 {
            EXPECT_EQ(slot, 3u);
            return body(static_cast<u32>(args[1]));
        });
        const u32 got = call(context_, slot::ITfContext_RequestEditSession, {client_, last_, flags, out(8)});
        session_hr_ = r32(DATA + 0x400 + 8 * 0x80);
        return got;
    }

    std::string content_;
    GuestAddr tm_ = 0, document_ = 0, store_ = 0, context_ = 0, sink_ = 0, last_ = 0;
    u32 client_ = 0, mask_ = 0, status_ = 0, session_hr_ = 0;
    bool holds_ = false;
    std::vector<u32> calls_;
};
INSTANTIATE_TEST_SUITE_P(Bitness, TsfStoreTest, ::testing::Bool(),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

TEST_P(TsfStoreTest, RunsEditSessionsUnderTheStoresLock) {
    open("");
    at_section("text store", "- context with a store");
    const auto row = [&](u32 flags, u32 result = S_OK_) {
        const u32 got = session(flags, [this, result](u32 ec) -> u32 {
            EXPECT_NE(ec, 0u);
            say("  [edit] DoEditSession ec=nonzero");
            return result;
        });
        say(text("RequestEditSession %x %08x session %08x refs %u", flags, got, session_hr_, refs(last_)));
    };
    say("-- edit sessions");
    row(3); row(7); row(2);
    EXPECT_EQ(posted_.size(), 0u);
    row(0xA);
    const GuestAddr queued = last_;
    for (const u32 bad : {0u, 1u, 0xBu}) {
        const u32 got = session(bad, [](u32) -> u32 { ADD_FAILURE(); return 0; });
        EXPECT_EQ(refs(last_), 1u);
        say(text("RequestEditSession %x %08x session %08x refs 2", bad, got, session_hr_));  // the probe's one object
    }
    say("  (store) RequestLock 3");
    u32 got = session(3, [](u32) -> u32 { return 0x80004004u; });
    say("  [edit] DoEditSession ec=nonzero");
    say(text("failing session %08x %08x", got, session_hr_));
    hr("RequestEditSession NULL", call(context_, slot::ITfContext_RequestEditSession, {client_, 0, 3, out()}));
    hr("RequestEditSession NULL result", call(context_, slot::ITfContext_RequestEditSession, {client_, last_, 3, 0}));
    // The asynchronous one runs when the thread dispatches msctf's message.
    ASSERT_EQ(posted_.size(), 1u);
    ASSERT_NE(window_proc_, 0u);
    const u64 args[4] = {posted_[0].first, posted_[0].second, 0, 0};
    say("  (store) RequestLock 2");
    EXPECT_EQ(guest_call(window_proc_, args, 4), 0u);
    EXPECT_EQ(refs(queued), 1u);
    const u64 other[4] = {posted_[0].first, 0x400, 0, 0};
    EXPECT_EQ(guest_call(window_proc_, other, 4), 0x1234u);  // DefWindowProcW
    // A store that only reads: TS_E_READONLY, and the session never runs.
    status_ = 1;
    EXPECT_EQ(session(7, [](u32) -> u32 { ADD_FAILURE(); return 0; }), S_OK_);
    EXPECT_EQ(session_hr_, TF_E_READONLY_);
    // A store that grants the lock later.
    holds_ = true;
    bool ran = false;
    EXPECT_EQ(session(2, [&](u32) -> u32 { ran = true; return 0; }), S_OK_);
    EXPECT_EQ(session_hr_, TF_S_ASYNC_);
    EXPECT_FALSE(ran);
    EXPECT_EQ(call(sink_, slot::ITextStoreACPSink_OnLockGranted, {2}), S_OK_);
    EXPECT_TRUE(ran);
    EXPECT_EQ(refs(last_), 1u);
}

TEST_P(TsfStoreTest, MovesRangesOverTheText) {
    open("abcdef");
    at_section("ranges");
    const GuestAddr no_cookie = 0x9999;
    const u32 result = session(3, [&](u32 ec) -> u32 {
        const auto extent = [&](const char* name, GuestAddr r) {
            const GuestAddr acp = query(r, Iface::ITfRangeACP);
            EXPECT_EQ(call(acp, slot::ITfRangeACP_GetExtent, {out(), out(1)}), S_OK_);
            say(text("%s = %d+%d", name, static_cast<i32>(r32(DATA + 0x400)), static_cast<i32>(r32(DATA + 0x480))));
            (void)release(acp);
        };
        const auto range = [&](u32 slot) {
            EXPECT_EQ(call(context_, slot, {ec, out()}), S_OK_);
            return static_cast<GuestAddr>(rptr(DATA + 0x400));
        };
        const GuestAddr a = range(slot::ITfContext_GetStart), b = range(slot::ITfContext_GetEnd);
        extent("start", a);
        extent("end", b);
        const auto shift = [&](const char* what, u32 slot, i32 by, bool show = true) {
            hr(what, call(a, slot, {ec, static_cast<u64>(static_cast<i64>(by)), out(), 0}));
            say(text("moved %d", static_cast<i32>(r32(DATA + 0x400))));
            if (show) extent("a", a);
        };
        hr("GetGravity", call(a, slot::ITfRange_GetGravity, {out(), out(1)}));
        say(text("gravity %u %u", r32(DATA + 0x400), r32(DATA + 0x480)));
        shift("ShiftEnd 2", slot::ITfRange_ShiftEnd, 2);
        shift("ShiftStart 1", slot::ITfRange_ShiftStart, 1);
        shift("ShiftEnd 100", slot::ITfRange_ShiftEnd, 100);
        shift("ShiftStart 100", slot::ITfRange_ShiftStart, 100);
        shift("ShiftEnd -100", slot::ITfRange_ShiftEnd, -100);
        shift("ShiftEnd 0", slot::ITfRange_ShiftEnd, 0, false);
        hr("ShiftEnd 2", call(a, slot::ITfRange_ShiftEnd, {ec, 2, out(), 0}));
        hr("ShiftStart NULL", call(a, slot::ITfRange_ShiftStart, {ec, 1, 0, 0}));
        hr("ShiftStart bad cookie", call(a, slot::ITfRange_ShiftStart, {no_cookie, 1, out(), 0}));
        say(text("moved %d", static_cast<i32>(r32(DATA + 0x400))));
        hr("Clone", call(a, slot::ITfRange_Clone, {out()}));
        const GuestAddr clone = static_cast<GuestAddr>(rptr(DATA + 0x400));
        extent("clone", clone);
        const auto compare = [&](const char* what, const char* word, u32 slot, GuestAddr other, u32 anchor) {
            hr(what, call(a, slot, {ec, other, anchor, out()}));
            say(text("%s %d", word, static_cast<i32>(r32(DATA + 0x400))));
        };
        compare("IsEqualStart b start", "equal", slot::ITfRange_IsEqualStart, b, 0);
        compare("IsEqualStart clone start", "equal", slot::ITfRange_IsEqualStart, clone, 0);
        compare("IsEqualEnd clone end", "equal", slot::ITfRange_IsEqualEnd, clone, 1);
        compare("CompareStart b start", "compare", slot::ITfRange_CompareStart, b, 0);
        compare("CompareEnd a start", "compare", slot::ITfRange_CompareEnd, a, 0);
        compare("CompareEnd a end", "compare", slot::ITfRange_CompareEnd, a, 1);
        compare("IsEqualStart NULL", "equal", slot::ITfRange_IsEqualStart, 0, 0);
        hr("ShiftStartToRange b start", call(clone, slot::ITfRange_ShiftStartToRange, {ec, b, 0}));
        extent("clone", clone);
        hr("ShiftEndToRange a start", call(clone, slot::ITfRange_ShiftEndToRange, {ec, a, 0}));
        extent("clone", clone);
        hr("SetText read cookie", call(a, slot::ITfRange_SetText, {ec, 0, out(), 1}));
        hr("GetSelection index 0 count 2", call(context_, slot::ITfContext_GetSelection, {ec, 0, 2, out(), out(1)}));
        say(text("fetched %u", r32(DATA + 0x480)));
        const GuestAddr selected = static_cast<GuestAddr>(rptr(DATA + 0x400));
        extent("selection", selected);
        // A second session inside this one: reading runs at once, writing not.
        const u32 outer_hr = session_hr_;
        const u32 nested = session(3, [this](u32) -> u32 { say("  [nested] DoEditSession ec=nonzero"); return 0; });
        hr("nested sync read", nested);
        say(text("session %08x", session_hr_));
        hr("nested sync write", session(7, [](u32) -> u32 { ADD_FAILURE(); return 0; }));
        say(text("session %08x", session_hr_));
        session_hr_ = outer_hr;
        for (const GuestAddr r : {a, b, clone, selected}) EXPECT_EQ(release(r), 0u);
        return S_OK_;
    });
    hr("read session", result);
    // The text comes back without a terminator; the store is gone after Pop.
    EXPECT_EQ(session(3, [&](u32 ec) -> u32 {
        EXPECT_EQ(call(context_, slot::ITfContext_GetStart, {ec, out()}), S_OK_);
        const GuestAddr r = static_cast<GuestAddr>(rptr(DATA + 0x400));
        EXPECT_EQ(call(r, slot::ITfRange_GetText, {ec, 3 /* MOVESTART | IGNOREEND */, out(2), 4, out(3)}), S_OK_);
        EXPECT_EQ(r32(DATA + 0x580), 4u);
        EXPECT_EQ(memory_.read_u16(DATA + 0x500 + 6).value_or(0), 'd');
        EXPECT_EQ(memory_.read_u16(DATA + 0x500 + 8).value_or(0), 0x7777u);
        (void)release(r);
        return S_OK_;
    }), S_OK_);
    ASSERT_EQ(call(document_, slot::ITfDocumentMgr_Pop, {1}), S_OK_);
    EXPECT_EQ(sink_, 0u);
    EXPECT_EQ(refs(store_), 1u);  // the store goes with Pop, though the context is still held
    hr("session after pop", session(3, [](u32) -> u32 { ADD_FAILURE(); return 0; }));
    say(text("session %08x", session_hr_));
    say(text("context release %u", release(context_)));
    say(text("store refs %u", refs(store_)));
}

TEST_P(TsfTest, KeepsCompartmentValues) {
    const GuestAddr tm = create(kThreadMgr, Iface::ITfThreadMgr);
    const GuestAddr guid = guid_at(Guid{0x5B1D7C10u, 0x1111u, 0x4222u, {0x83, 0x33, 1, 2, 3, 4, 5, 6}}, 5);
    ASSERT_EQ(call(tm, slot::ITfThreadMgr_GetGlobalCompartment, {out()}), S_OK_);
    const GuestAddr managers[] = {query(tm, Iface::ITfCompartmentMgr), static_cast<GuestAddr>(rptr(DATA + 0x400))};
    const char* titles[] = {"- thread manager", "- global"};
    for (int i = 0; i < 2; ++i) {
        at_section("compartments", titles[i]);
        hr("GetCompartment", call(managers[i], slot::ITfCompartmentMgr_GetCompartment, {guid, out()}));
        const GuestAddr c = static_cast<GuestAddr>(rptr(DATA + 0x400)), source = query(c, Iface::ITfSource);
        const auto value = [&](const char* what) {
            const u32 got = call(c, slot::ITfCompartment_GetValue, {out()});
            const u16 vt = memory_.read_u16(DATA + 0x400).value_or(0);
            say(text("%s %08x vt %u%s", what, got, vt, vt == 3 ? text(" %d", static_cast<i32>(r32(DATA + 0x408))).c_str() : ""));
        };
        value("GetValue unset");
        const GuestAddr sink = fake([this](u32 slot, const u64* args) -> u32 {
            EXPECT_EQ(slot, 3u);
            EXPECT_EQ(memory_.read_u32(static_cast<GuestAddr>(args[1])).value_or(0), 0x5B1D7C10u);
            say("  [compartment] OnChange {5B1D7C10-1111-4222-8333-010203040506}");
            return S_OK_;
        });
        hr("advise", call(source, slot::ITfSource_AdviseSink, {guid_at(iid_of(Called::ITfCompartmentEventSink)), sink, out()}));
        const auto set = [&](u16 vt, u64 payload) {
            const GuestAddr v = out(4);
            (void)memory_.write_u16(v, vt);
            wptr(v + 8, payload);
            return call(c, slot::ITfCompartment_SetValue, {1, v});
        };
        hr("SetValue 5", set(3, 5));
        hr("SetValue 5 again", set(3, 5));
        value("GetValue");
        const GuestAddr object = fake();
        hr("SetValue IUnknown", set(13, object));
        say(text("refs +%u", refs(object) - 1));
        for (const u16 vt : std::initializer_list<u16>{0, 1, 2, 11, 5, 19, 9}) say(text("SetValue vt %u %08x", vt, set(vt, 0)));
        hr("EnumCompartments", call(managers[i], slot::ITfCompartmentMgr_EnumCompartments, {out()}));
        const GuestAddr list = static_cast<GuestAddr>(rptr(DATA + 0x400)), ids = out(2);
        u32 listed = 0;
        while (call(list, slot::IEnumGUID_Next, {1, ids, 0}) == S_OK_) listed += same(guid_from(ids), guid_from(guid)) ? 1 : 0;
        say(text("mine listed %u", listed));  // the global one was emptied above
        EXPECT_EQ(release(list), 0u);
        hr("ClearCompartment bad client", call(managers[i], slot::ITfCompartmentMgr_ClearCompartment, {0x999, guid}));
        hr("ClearCompartment", call(managers[i], slot::ITfCompartmentMgr_ClearCompartment, {1, guid}));
        hr("SetValue on the cleared object", set(3, 1));
        EXPECT_EQ(refs(object), 1u);
    }
}

TEST_P(TsfTest, ListsTheKeyboardLayouts) {
    at_section("profiles");
    const GuestAddr p = create(kProfiles, Iface::ITfInputProcessorProfiles);
    hr("GetCurrentLanguage", call(p, slot::ITfInputProcessorProfiles_GetCurrentLanguage, {out()}));
    say(text("language %04x", memory_.read_u16(DATA + 0x400).value_or(0)));
    hr("GetLanguageList", call(p, slot::ITfInputProcessorProfiles_GetLanguageList, {out(), out(1)}));
    say(text("languages %u: %04x", r32(DATA + 0x480), memory_.read_u16(static_cast<GuestAddr>(rptr(DATA + 0x400))).value_or(0)));
    hr("GetLanguageList NULL list", call(p, slot::ITfInputProcessorProfiles_GetLanguageList, {0, out(1)}));
    hr("ChangeCurrentLanguage same", call(p, slot::ITfInputProcessorProfiles_ChangeCurrentLanguage, {0x409}));
    hr("ChangeCurrentLanguage absent 0x0439", call(p, slot::ITfInputProcessorProfiles_ChangeCurrentLanguage, {0x439}));
    hr("Unregister unknown", call(p, slot::ITfInputProcessorProfiles_Unregister, {guid_at(kUnknownGuid)}));
    const GuestAddr mgr = query(p, Iface::ITfInputProcessorProfileMgr);
    const u32 bytes = is64() ? 88 : 72;
    say(text("sizeof profile %u", bytes));
    const auto profile = [&](const char* what, u32 got) {
        const GuestAddr at = DATA + 0x400;
        const auto category = guid_from(at + 40);
        EXPECT_TRUE(same(category, kTipKeyboard));
        EXPECT_EQ(rptr(at + 8), 0u);
        say(text("%s %08x type %u lang %04x clsid GUID_NULL prof GUID_NULL cat TIP_KEYBOARD sub %08x caps %x hkl %08x flags %x", what, got,
                 r32(at), memory_.read_u16(at + 4).value_or(0), r32(at + 56), r32(at + (is64() ? 64 : 60)),
                 r32(at + (is64() ? 72 : 64)), r32(at + (is64() ? 80 : 68))));
        EXPECT_EQ(r32(at + bytes - (is64() ? 4 : 0)), is64() ? 0u : 0x77777777u);  // nothing past the structure
    };
    const GuestAddr null_guid = guid_at(kGuidNull, 1), keyboard = guid_at(kTipKeyboard, 2);
    profile("GetActiveProfile keyboard", call(mgr, slot::ITfInputProcessorProfileMgr_GetActiveProfile, {keyboard, out()}));
    hr("GetActiveProfile NULL out", call(mgr, slot::ITfInputProcessorProfileMgr_GetActiveProfile, {keyboard, 0}));
    profile("GetProfile layout", call(mgr, slot::ITfInputProcessorProfileMgr_GetProfile, {2, 0x409, null_guid, null_guid, kLayout, out()}));
    hr("GetProfile type 3", call(mgr, slot::ITfInputProcessorProfileMgr_GetProfile, {3, 0x409, null_guid, null_guid, 0, out()}));
    const u32 got = call(mgr, slot::ITfInputProcessorProfileMgr_EnumProfiles, {0x409, out()});
    say(text("EnumProfiles current %08x", got));
    const GuestAddr list = static_cast<GuestAddr>(rptr(DATA + 0x400));
    profile(" layout", call(list, slot::IEnumTfInputProcessorProfiles_Next, {1, out(), out(3)}));
    hr(" Next at end", call(list, slot::IEnumTfInputProcessorProfiles_Next, {1, out(), out(3)}));
    say(text(" fetched %u", r32(DATA + 0x580)));
    hr("ActivateProfile current layout, process",
       call(mgr, slot::ITfInputProcessorProfileMgr_ActivateProfile, {2, 0x409, null_guid, null_guid, kLayout, 0x10000000u}));
    hr("ActivateProfile absent layout",
       call(mgr, slot::ITfInputProcessorProfileMgr_ActivateProfile, {2, 0x439, null_guid, null_guid, 0x04390439u, 0x10000000u}));
    hr("ActivateProfile unknown tip",
       call(mgr, slot::ITfInputProcessorProfileMgr_ActivateProfile, {1, 0x409, null_guid, null_guid, 0, 0x10000000u}));
}

TEST_P(TsfTest, AsksTheUiElementSink) {
    at_section("ui elements");
    const GuestAddr tm = create(kThreadMgr, Iface::ITfThreadMgr), ui = query(tm, Iface::ITfUIElementMgr);
    const GuestAddr element = fake();
    const auto begin = [&] {
        (void)out(0);
        (void)out(1);
        (void)memory_.write_u32(DATA + 0x400, 1);
        return call(ui, slot::ITfUIElementMgr_BeginUIElement, {element, DATA + 0x400, DATA + 0x480});
    };
    hr("Begin without sink", begin());
    say(text("show %u id set", r32(DATA + 0x400)));
    hr("End", call(ui, slot::ITfUIElementMgr_EndUIElement, {r32(DATA + 0x480)}));
    const GuestAddr sink = fake([this](u32 slot, const u64* args) -> u32 {
        const char* id = static_cast<u32>(args[1]) != 0 ? "nonzero" : "0";
        if (slot == 3) say(text("  [ui] BeginUIElement id=%s show=%u", id, r32(static_cast<GuestAddr>(args[2]))));
        else say(slot == 4 ? "  [ui] UpdateUIElement" : "  [ui] EndUIElement");
        return S_OK_;
    });
    ASSERT_EQ(call(query(tm, Iface::ITfSource), slot::ITfSource_AdviseSink, {guid_at(iid_of(Called::ITfUIElementSink)), sink, out(2)}), S_OK_);
    hr("Begin", begin());
    const u32 first = r32(DATA + 0x480);
    say(text("show %u refs %u", r32(DATA + 0x400), refs(element)));
    hr("Begin same", begin());
    const u32 second = r32(DATA + 0x480);
    say(text("ids equal %d", first == second));
    hr("Update", call(ui, slot::ITfUIElementMgr_UpdateUIElement, {first}));
    hr("End", call(ui, slot::ITfUIElementMgr_EndUIElement, {first}));
    hr("End again", call(ui, slot::ITfUIElementMgr_EndUIElement, {first}));
    hr("End second", call(ui, slot::ITfUIElementMgr_EndUIElement, {second}));
    say(text("refs %u", refs(element)));
    hr("Begin NULL", call(ui, slot::ITfUIElementMgr_BeginUIElement, {0, out(), out(1)}));
}

} // namespace
