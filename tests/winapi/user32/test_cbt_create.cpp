/// @file test_cbt_create.cpp
/// @brief WH_CBT HCBT_CREATEWND for CreateWindowEx, RealChildWindowFromPoint
/// and Set/GetWindowContextHelpId.
///
/// Expected values come from tests/oracle_data/cbt_create_probe{32,64}.expected
/// (tools/oracle_probe/cbt_create_probe.c run on Windows 11): the message
/// orders are read from the file and compared as text.

#include <gtest/gtest.h>

#include <vitreo/common.hpp>
#include <winapi/user32/user32_ext.hpp>
#include <winapi/user32/user32_internal.hpp>
#include <winapi/user32/classes/window_class.hpp>
#include <winapi/user32/windows/window.hpp>
#include <winapi/user32/messages/message_send.hpp>
#include <winapi/system/ntdll/error/error.hpp>
#include <winapi/system/ntdll/thread/thread.hpp>
#include <winapi/core/marshaler.hpp>
#include <core/memory/guest_memory.hpp>
#include <core/cpu/state/cpu_state.hpp>
#include <capsule/vfs/vfs.hpp>

#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::windowing;

namespace {

constexpr u32 kUntouched = 0x1234;  // the probe primes 0x1234 (4660)
constexpr u32 kErrInvalidWindowHandle = 1400;

std::string expected_line(const std::string& prefix) {
    std::string path = __FILE__;
    path = path.substr(0, path.rfind("/winapi/user32/")) +
           "/oracle_data/cbt_create_probe64.expected";
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind(prefix, 0) == 0) return line.substr(prefix.size());
    }
    ADD_FAILURE() << "no line " << prefix << " in " << path;
    return {};
}

const char* message_name(u32 msg) {
    switch (msg) {
    case 0x0024: return "GETMINMAXINFO";
    case 0x0081: return "NCCREATE";
    case 0x0083: return "NCCALCSIZE";
    case 0x0001: return "CREATE";
    case 0x0002: return "DESTROY";
    case 0x0082: return "NCDESTROY";
    case 0x0005: return "SIZE";
    case 0x0003: return "MOVE";
    case 0x0018: return "SHOWWINDOW";
    case 0x0046: return "WPCHANGING";
    case 0x0047: return "WPCHANGED";
    case 0x0210: return "PARENTNOTIFY";
    default: return nullptr;
    }
}

} // namespace

class CbtCreateTest : public ::testing::Test {
protected:
    static constexpr GuestAddr kData = 0x10000;
    static constexpr GuestAddr kStack = 0x80000;
    static constexpr GuestAddr kScratch = 0x100000;
    static constexpr u64 kInstance = 0x140000000ull;
    static constexpr u64 kClassProc = 0x401000;
    static constexpr u64 kSubProc = 0x402000;
    static constexpr u64 kHookProc = 0x403000;

    void SetUp() override {
        ASSERT_TRUE(memory_.map_region(kData, 0x20000, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory_.map_region(kStack, 0x10000, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory_.map_region(kScratch, 0x60000, MemoryProtection::ReadWrite).is_ok());
        previous_tid_ = ThreadManager::get_current_thread_id_static();
        ThreadManager::set_current_thread_id(7);
        class_mgr_.set_executable_instance_provider([] { return kInstance; });
        mgr_ = std::make_unique<User32ExtManager>(memory_, vfs_, hwnd_mgr_, class_mgr_,
                                                  bridge_, queue_);
        mgr_->set_is_64bit(true);
        mgr_->set_windowpos_scratch(kScratch + 0x2000);
        mgr_->set_thread_scratch(kScratch + 0x10000, 0x40000);
        wm_ = std::make_unique<WindowManager>(hwnd_mgr_, class_mgr_, bridge_, queue_);
        wm_->set_createstruct_scratch(kScratch);
        wm_->set_cbt_create_callback([this](HWND h, GuestAddr cs) {
            return mgr_->dispatch_cbt_create_hook_cs(h, cs);
        });
        send_ = std::make_unique<MessageSendManager>(hwnd_mgr_, queue_, bridge_);
        auto proc = [this](HWND, u32 msg, u64, u64, u64 wndproc) -> u64 {
            if (const char* n = message_name(msg); n != nullptr && recording_) {
                log(std::string(wndproc == kSubProc ? "s:" : "c:") + n);
                if (wndproc == kSubProc) log(std::string("c:") + n);  // CallWindowProc
            }
            return msg == 0x0081 ? 1u : 0u;
        };
        send_->set_wndproc_callback(proc);
        wm_->set_wndproc_callback(proc);
        mgr_->set_message_send_manager(send_.get());
        WindowOps ops;
        ops.show = [this](HWND h, int cmd) { return mgr_->show_window_cmd(h, cmd); };
        ops.set_pos = [this](HWND h, i32 x, i32 y, i32 cx, i32 cy, u32 flags) {
            (void)mgr_->apply_set_window_pos(h, HWND_TOP, x, y, cx, cy, flags, true);
        };
        ops.initial_state = [this](HWND h, bool minimize) {
            mgr_->apply_initial_state(h, minimize);
        };
        wm_->set_window_ops(std::move(ops));
        mgr_->set_guest_call([this](GuestAddr proc, const u64* args, usize, bool) -> u64 {
            if (proc != kHookProc || args[0] != 3 /* HCBT_CREATEWND */ || !recording_) return 0;
            return hook(static_cast<HWND>(args[1]), args[2]);
        });
        class_exports_ = make_window_class_exports(class_mgr_);
        window_exports_ = make_window_exports(*wm_);
        ext_exports_ = create_user32_ext_thunks(*mgr_);
        for (auto* table : {&class_exports_, &window_exports_, &ext_exports_}) {
            for (auto& e : table->entries) exports_[e.name] = &e;
        }
        cpu_.mode = cpu::CpuMode::Long;
        cpu_.gpr.rsp = kStack + 0x800;
        m_ = std::make_unique<Marshaler>(memory_);
        m_->attach_cpu(cpu_);

        // RegisterClassExW(CbtProbe) and the thread's WH_CBT hook.
        const GuestAddr wc = buffer(80);
        (void)memory_.write_u32(wc + 0, 80);
        (void)memory_.write_u64(wc + 8, kClassProc);
        (void)memory_.write_u64(wc + 24, kInstance);
        (void)memory_.write_u64(wc + 64, wstr(L"CbtProbe"));
        ASSERT_NE(call("RegisterClassExW", {wc}), 0u);
        ASSERT_NE(call("SetWindowsHookExW", {5 /* WH_CBT */, kHookProc, 0, 7}), 0u);
    }

    void TearDown() override { ThreadManager::set_current_thread_id(previous_tid_); }

    /// Test bodies run on the fixture thread (guest thread id 7).
    void on_guest_thread(const std::function<void()>& body) { body(); }

    void log(const std::string& s) {
        if (!order_.empty()) order_ += ",";
        order_ += s;
    }

    /// The probe's hook modes: 0 observe, 1 subclass, 2 edit the
    /// CREATESTRUCT, 3 return 1, 4 return 7.
    u64 hook(HWND hwnd, GuestAddr cbt) {
        log("HOOK");
        hook_hwnd_ = hwnd;
        const GuestAddr cs = memory_.read_u64(cbt).value_or(0);
        insert_after_ = memory_.read_u64(cbt + 8).value_or(0xFFFF);
        cs_x_ = static_cast<i32>(memory_.read_u32(cs + 44).value_or(0));
        cs_cx_ = static_cast<i32>(memory_.read_u32(cs + 36).value_or(0));
        cs_style_ = memory_.read_u32(cs + 48).value_or(0);
        cs_param_ = memory_.read_u64(cs + 0).value_or(0);
        cs_name_ = memory_.read_u64(cs + 56).value_or(0);
        if (mode_ == 1) {
            cpu::CpuState saved = cpu_;
            (void)call("SetWindowLongPtrW", {hwnd, static_cast<u64>(-4), kSubProc});
            cpu_ = saved;
        } else if (mode_ == 2) {
            (void)memory_.write_u32(cs + 44, 33);
            (void)memory_.write_u32(cs + 40, 44);
            (void)memory_.write_u32(cs + 36, 210);
            (void)memory_.write_u32(cs + 32, 120);
            (void)memory_.write_u32(cs + 48, memory_.read_u32(cs + 48).value_or(0) | WS::DISABLED);
        } else if (mode_ == 3) {
            return 1;
        } else if (mode_ == 4) {
            return 7;
        }
        return 0;
    }

    HWND run(int mode, u32 style, i32 x, i32 y, i32 cx, i32 cy, HWND parent = 0,
             u64 menu = 0, u64 param = 0) {
        mode_ = mode;
        order_.clear();
        hook_hwnd_ = 0;
        recording_ = true;
        name_ = wstr(L"cbt window");
        const HWND h = static_cast<HWND>(call("CreateWindowExW",
            {0, wstr(L"CbtProbe"), name_, style, static_cast<u32>(x), static_cast<u32>(y),
             static_cast<u32>(cx), static_cast<u32>(cy), parent, menu, kInstance, param}));
        recording_ = false;
        return h;
    }

    u64 call(const std::string& name, std::vector<u64> args, u32 prime = kUntouched) {
        auto it = exports_.find(name);
        EXPECT_NE(it, exports_.end()) << name;
        if (it == exports_.end()) return 0;
        set_last_error(prime);
        u64* regs[4] = {&cpu_.gpr.rcx, &cpu_.gpr.rdx, &cpu_.gpr.r8, &cpu_.gpr.r9};
        for (usize i = 0; i < args.size(); ++i) {
            if (i < 4) *regs[i] = args[i];
            else (void)memory_.write_u64(cpu_.gpr.rsp + 0x28 + (i - 4) * 8, args[i]);
        }
        it->second->handler(*m_);
        return cpu_.gpr.rax;
    }

    GuestAddr wstr(const std::wstring& s) {
        const GuestAddr at = kData + next_;
        for (usize i = 0; i < s.size(); ++i) {
            (void)memory_.write_u16(at + i * 2, static_cast<u16>(s[i]));
        }
        (void)memory_.write_u16(at + s.size() * 2, 0);
        next_ += static_cast<u32>((s.size() + 1) * 2 + 15) & ~15u;
        return at;
    }

    GuestAddr buffer(u32 size) {
        const GuestAddr at = kData + next_;
        std::vector<u8> bytes(size, 0);
        (void)memory_.write_bytes(at, bytes.data(), bytes.size());
        next_ += (size + 15) & ~15u;
        return at;
    }

    HWND popup_parent() {
        return static_cast<HWND>(call("CreateWindowExW",
            {0, wstr(L"STATIC"), wstr(L""), WS::POPUP | WS::VISIBLE, 50, 60, 300, 200, 0, 0,
             kInstance, 0}));
    }

    GuestMemory memory_;
    capsule::Vfs vfs_;
    HwndManager hwnd_mgr_;
    WindowClassManager class_mgr_;
    CocoaBridge bridge_;
    MessageQueue queue_;
    std::unique_ptr<User32ExtManager> mgr_;
    std::unique_ptr<WindowManager> wm_;
    std::unique_ptr<MessageSendManager> send_;
    DllExports class_exports_, window_exports_, ext_exports_;
    std::map<std::string, ExportEntry*> exports_;
    cpu::CpuState cpu_;
    std::unique_ptr<Marshaler> m_;
    u32 previous_tid_ = 0;
    u32 next_ = 0;
    int mode_ = 0;
    bool recording_ = false;
    std::string order_;
    HWND hook_hwnd_ = 0;
    GuestAddr name_ = 0;
    u64 insert_after_ = 0, cs_param_ = 0, cs_name_ = 0;
    i32 cs_x_ = 0, cs_cx_ = 0;
    u32 cs_style_ = 0;
};

TEST_F(CbtCreateTest, HookRunsBeforeEveryCreationMessage) {
    on_guest_thread([&] {
        const HWND parent = popup_parent();
        HWND h = run(0, WS::POPUP | WS::CAPTION, 10, 20, 300, 200);
        EXPECT_NE(h, 0u);
        EXPECT_EQ(h, hook_hwnd_);                                  // popup result: same_as_hook=1
        EXPECT_EQ(get_last_error(), kUntouched);                    // err=4660
        EXPECT_EQ(order_, expected_line("popup order: "));
        EXPECT_EQ(insert_after_, 0u);                               // insert_after=0
        EXPECT_EQ(cs_name_, name_);                                 // name_same_ptr=1

        h = run(0, WS::CHILD | WS::VISIBLE, 5, 6, 70, 80, parent, 42);
        EXPECT_NE(h, 0u);
        EXPECT_EQ(order_, expected_line("child order: "));
        EXPECT_EQ(cs_style_, 0x50000000u);                          // child cs: style=0x50000000

        // The CREATESTRUCT carries CW_USEDEFAULT unresolved and lpCreateParams
        // (overlapped_default cs: x=cx=-2147483648 param=0x77).
        h = run(0, 0x00CF0000u /* WS_OVERLAPPEDWINDOW */, static_cast<i32>(0x80000000u),
                static_cast<i32>(0x80000000u), static_cast<i32>(0x80000000u),
                static_cast<i32>(0x80000000u), 0, 0, 0x77);
        EXPECT_NE(h, 0u);
        EXPECT_EQ(cs_x_, static_cast<i32>(0x80000000u));
        EXPECT_EQ(cs_cx_, static_cast<i32>(0x80000000u));
        EXPECT_EQ(cs_param_, 0x77u);
        EXPECT_EQ(order_.rfind("HOOK,c:GETMINMAXINFO,c:NCCREATE", 0), 0u)
            << order_;  // overlapped_default order: HOOK,c:GETMINMAXINFO,...
    });
}

TEST_F(CbtCreateTest, ProcedureInstalledByTheHookGetsTheCreationMessages) {
    on_guest_thread([&] {
        const HWND parent = popup_parent();
        const HWND h = run(1, WS::CHILD | WS::VISIBLE, 5, 6, 70, 80, parent, 43);
        EXPECT_NE(h, 0u);
        EXPECT_EQ(order_, expected_line("subclass_child order: "));
    });
}

TEST_F(CbtCreateTest, HookEditsToPositionAndSizeTakeEffect) {
    on_guest_thread([&] {
        // modify_popup final: rect=33,44,243,164 style=0x84000000 (the
        // WS_DISABLED edit to dwStyle is ignored).
        const HWND h = run(2, WS::POPUP, 10, 20, 300, 200);
        EXPECT_NE(h, 0u);
        const WindowData* w = hwnd_mgr_.find(h);
        if (w == nullptr) { ADD_FAILURE(); return; }
        EXPECT_EQ(w->rect.left, 33);
        EXPECT_EQ(w->rect.top, 44);
        EXPECT_EQ(w->rect.right, 243);
        EXPECT_EQ(w->rect.bottom, 164);
        EXPECT_EQ(w->style & WS::DISABLED, 0u);
        EXPECT_EQ(expected_line("modify_popup final: ").rfind("rect=33,44,243,164", 0), 0u);
    });
}

TEST_F(CbtCreateTest, NonzeroResultVetoesWithNcDestroyOnly) {
    on_guest_thread([&] {
        const HWND parent = popup_parent();
        for (int mode : {3, 4}) {
            const HWND h = run(mode, WS::POPUP, 10, 20, 300, 200);
            EXPECT_EQ(h, 0u);                                       // veto_popup null=1
            EXPECT_EQ(get_last_error(), kUntouched);                // err=4660
            EXPECT_EQ(order_, expected_line(mode == 3 ? "veto_popup order: "
                                                      : "veto7_popup order: "));
            EXPECT_EQ(hwnd_mgr_.find(hook_hwnd_), nullptr);         // iswindow_hook_hwnd=0
        }
        const HWND h = run(3, WS::CHILD | WS::VISIBLE, 5, 6, 70, 80, parent, 45);
        EXPECT_EQ(h, 0u);
        EXPECT_EQ(order_, expected_line("veto_child order: "));
        EXPECT_EQ(hwnd_mgr_.find(hook_hwnd_), nullptr);
    });
}

TEST_F(CbtCreateTest, RealChildWindowFromPointPassesOverGroupBoxes) {
    on_guest_thread([&] {
        // realchild_* (probe lines): the parent is a 400x300 pop-up.
        const HWND p = static_cast<HWND>(call("CreateWindowExW",
            {0, wstr(L"CbtProbe"), wstr(L""), WS::POPUP | WS::VISIBLE, 100, 100, 400, 300, 0, 0,
             kInstance, 0}));
        EXPECT_NE(p, 0u);
        auto child = [&](const wchar_t* cls, u32 style, i32 x, i32 y, i32 cx, i32 cy, u32 id) {
            return static_cast<HWND>(call("CreateWindowExW",
                {0, wstr(cls), wstr(L""), WS::CHILD | style, static_cast<u32>(x), static_cast<u32>(y),
                 static_cast<u32>(cx), static_cast<u32>(cy), p, id, kInstance, 0}));
        };
        constexpr u32 kGroup = 0x7;
        const HWND grp = child(L"BUTTON", WS::VISIBLE | kGroup, 10, 10, 200, 100, 1);
        const HWND btn = child(L"BUTTON", WS::VISIBLE, 20, 20, 50, 30, 2);
        const HWND hidden = child(L"BUTTON", 0, 100, 150, 50, 30, 6);
        const HWND disabled = child(L"BUTTON", WS::VISIBLE | WS::DISABLED, 200, 150, 50, 30, 7);
        (void)hidden;
        auto real = [&](HWND parent, i32 x, i32 y) {
            const u64 packed = static_cast<u32>(x) | (static_cast<u64>(static_cast<u32>(y)) << 32);
            return static_cast<HWND>(call("RealChildWindowFromPoint", {parent, packed}));
        };
        auto plain = [&](i32 x, i32 y) {
            const u64 packed = static_cast<u32>(x) | (static_cast<u64>(static_cast<u32>(y)) << 32);
            return static_cast<HWND>(call("ChildWindowFromPoint", {p, packed}));
        };
        EXPECT_EQ(expected_line("realchild grp_over_btn: "), "real=btn plain=grp");
        EXPECT_EQ(real(p, 30, 30), btn);
        EXPECT_EQ(plain(30, 30), grp);
        EXPECT_EQ(expected_line("realchild grp_only: "), "real=grp plain=grp");
        EXPECT_EQ(real(p, 150, 80), grp);
        EXPECT_EQ(expected_line("realchild hidden: "), "real=parent plain=hidden");
        EXPECT_EQ(real(p, 110, 160), p);
        EXPECT_EQ(expected_line("realchild disabled: "), "real=disabled plain=disabled");
        EXPECT_EQ(real(p, 210, 160), disabled);
        EXPECT_EQ(expected_line("realchild empty: "), "real=parent plain=parent");
        EXPECT_EQ(real(p, 380, 280), p);
        EXPECT_EQ(expected_line("realchild outside: "), "real=NULL plain=NULL");
        EXPECT_EQ(real(p, 500, 500), 0u);
        EXPECT_EQ(real(p, -5, -5), 0u);
        EXPECT_EQ(expected_line("realchild invalid: "), "null=1 err=1400");
        EXPECT_EQ(real(0x1234567, 1, 1), 0u);
        EXPECT_EQ(get_last_error(), kErrInvalidWindowHandle);
        EXPECT_EQ(real(0, 1, 1), 0u);
        EXPECT_EQ(get_last_error(), kErrInvalidWindowHandle);
    });
}

TEST_F(CbtCreateTest, ContextHelpIdIsPerWindowAndNotInherited) {
    on_guest_thread([&] {
        const HWND p = popup_parent();
        const HWND c = static_cast<HWND>(call("CreateWindowExW",
            {0, wstr(L"BUTTON"), wstr(L""), WS::CHILD | WS::VISIBLE, 0, 0, 10, 10, p, 1,
             kInstance, 0}));
        EXPECT_NE(c, 0u);
        EXPECT_EQ(call("GetWindowContextHelpId", {p}), 0u);         // get_unset parent=0 child=0
        EXPECT_EQ(call("SetWindowContextHelpId", {p, 0x5150}), 1u); // set parent ok=1 err=4660
        EXPECT_EQ(get_last_error(), kUntouched);
        EXPECT_EQ(call("GetWindowContextHelpId", {p}), 20816u);     // parent=20816 child=0
        EXPECT_EQ(call("GetWindowContextHelpId", {c}), 0u);
        EXPECT_EQ(call("SetWindowContextHelpId", {c, 77}), 1u);
        EXPECT_EQ(call("GetWindowContextHelpId", {c}), 77u);
        EXPECT_EQ(call("SetWindowContextHelpId", {c, 0}), 1u);      // clear child ok=1 child=0
        EXPECT_EQ(call("GetWindowContextHelpId", {c}), 0u);
        EXPECT_EQ(call("SetWindowContextHelpId", {0x1234567, 5}), 0u);  // set invalid err=1400
        EXPECT_EQ(get_last_error(), kErrInvalidWindowHandle);
        EXPECT_EQ(call("GetWindowContextHelpId", {0x1234567}), 0u);     // get invalid err=1400
        EXPECT_EQ(get_last_error(), kErrInvalidWindowHandle);
        EXPECT_EQ(call("SetWindowContextHelpId", {0, 5}), 0u);          // set null err=1400
        EXPECT_EQ(get_last_error(), kErrInvalidWindowHandle);
        EXPECT_EQ(expected_line("helpid after parent set: "), "parent=20816 child=0 grandchild=0");
    });
}

// dialog_create_messages_probe{32,64}.expected: a procedure a WH_CBT hook
// installs on a dialog at HCBT_CREATEWND sees WM_NCCREATE, WM_NCCALCSIZE,
// WM_CREATE, WM_SIZE and WM_MOVE before WM_SETFONT / WM_INITDIALOG; the
// DLGPROC sees none of them. With the dialog procedure as the window
// procedure nothing is sent; NCCREATE 0 or CREATE -1 refuse the dialog.
TEST_F(CbtCreateTest, DialogCreationMessagesReachTheHookInstalledProcedure) {
    on_guest_thread([&] {
        const HWND parent = popup_parent();
        const HWND h = run(0, WS::CHILD, 20, 20, 200, 100, parent, 0);
        ASSERT_NE(h, 0u);
        constexpr u64 kDlgProc = 0x404000;
        (void)hwnd_mgr_.update_geometry(h, [](WindowData& w) {
            w.wndproc = kSubProc;
            w.dlgproc = kDlgProc;
        });

        // The probe's "child order" line, the procedure's messages up to the
        // first one the dialog manager itself sends (WM_SETFONT/INITDIALOG).
        std::string want;
        {
            std::string path = __FILE__;
            path = path.substr(0, path.rfind("/winapi/user32/")) +
                   "/oracle_data/dialog_create_messages_probe64.expected";
            std::ifstream in(path);
            std::string line;
            while (std::getline(in, line)) {
                if (line.rfind("child order: ", 0) != 0) continue;
                std::string rest = line.substr(13);
                usize start = 0;
                while (start < rest.size()) {
                    const usize comma = rest.find(',', start);
                    const std::string tok = rest.substr(start, comma - start);
                    start = comma == std::string::npos ? rest.size() : comma + 1;
                    if (tok == "HOOK") continue;
                    if (tok == "w:SETFONT" || tok == "w:INITDIALOG") break;
                    if (!want.empty()) want += ",";
                    want += tok.substr(2);
                }
            }
        }
        ASSERT_EQ(want, "NCCREATE,NCCALCSIZE,CREATE,SIZE,MOVE");

        std::string got;
        u64 nccreate_result = 1;
        u64 create_result = 0;
        bool creating_seen = false;
        mgr_->set_guest_call([&](GuestAddr proc, const u64* args, usize, bool) -> u64 {
            EXPECT_EQ(proc, kSubProc);  // never the DLGPROC
            const char* n = message_name(static_cast<u32>(args[1]));
            if (n == nullptr) return 0;
            if (!got.empty()) got += ",";
            got += n;
            if (const WindowData* w = hwnd_mgr_.find(h); w != nullptr && w->dialog_creating) {
                creating_seen = true;
            }
            if (args[1] == 0x0081) return nccreate_result;
            if (args[1] == 0x0001) return create_result;
            return 0;
        });
        EXPECT_TRUE(mgr_->send_dialog_creation_messages(h));
        EXPECT_EQ(got, want);
        EXPECT_TRUE(creating_seen);
        EXPECT_FALSE(hwnd_mgr_.find(h)->dialog_creating);

        got.clear();
        nccreate_result = 0;
        EXPECT_FALSE(mgr_->send_dialog_creation_messages(h));
        EXPECT_EQ(got, "NCCREATE");

        got.clear();
        nccreate_result = 1;
        create_result = static_cast<u64>(-1);
        EXPECT_FALSE(mgr_->send_dialog_creation_messages(h));
        EXPECT_EQ(got, "NCCREATE,NCCALCSIZE,CREATE");

        got.clear();
        (void)hwnd_mgr_.update_geometry(h, [](WindowData& w) { w.wndproc = kDlgProc; });
        EXPECT_TRUE(mgr_->send_dialog_creation_messages(h));
        EXPECT_EQ(got, "");
    });
}
