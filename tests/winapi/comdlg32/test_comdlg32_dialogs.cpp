/// @file test_comdlg32_dialogs.cpp
/// @brief comdlg32's guest-HWND dialogs: FindText / ReplaceText (W and A)
///        and the hooked / templated / filtered ChooseFont dialog.
///
/// Expected values come from Learn (FINDREPLACEW, CHOOSEFONTW, the hook and
/// WM_CHOOSEFONT_* pages), commdlg.h / dlgs.h, and the Windows 11 output of
/// tools/oracle_probe/comdlg_dialogs_probe.c in
/// tests/oracle_data/comdlg_dialogs_probe{32,64}.expected (x86 = x64).
///
/// The dialogs run their production path: every user32 / gdi32 / kernel32
/// call comdlg32 makes goes through a ThunkRegistry to fake exports here,
/// which parse the DLGTEMPLATE comdlg32 builds, keep a model of the controls
/// (buttons, edits, combo boxes) and deliver WM_COMMAND notifications to the
/// dialog procedure the way the real controls do. The guest font set the
/// fake EnumFontFamiliesExW reports is synthetic; the rules applied to it
/// (filters, simulations, outputs) are the measured ones.

#include <gtest/gtest.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include <vitreo/common.hpp>
#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/thunk_registry.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/ui/comdlg32/comdlg32.hpp"
#include "winapi/ui/comdlg32/comdlg32_guest_ui.hpp"

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

constexpr GuestAddr kHeap = 0x00200000;
constexpr u32 kHeapSize = 0x00400000;
constexpr GuestAddr kStack = 0x00700000;
constexpr u32 kStackSize = 0x00100000;
constexpr GuestAddr kHook = 0x0BADF00D;
constexpr u64 kOwner = 0x00010010;
constexpr u64 kModule = 0x00400000;
constexpr u32 WM_INITDIALOG = 0x110, WM_COMMAND = 0x111, WM_CLOSE = 0x10, WM_DESTROY = 0x2, WM_NCDESTROY = 0x82;

struct Ctl {
    u16 cls{0};
    u32 id{0};
    u32 style{0};
    bool visible{false}, enabled{true};
    int check{0};
    std::u16string text;
    u32 limit{0x7FFFFFFE};
    std::vector<std::pair<std::u16string, u64>> items;
    int cursel{-1};
};

struct Window {
    u64 hwnd{0};
    GuestAddr proc{0};
    std::u16string title;
    bool visible{false};
    bool alive{true};
    bool ended{false};
    u64 result{0};
    u64 msg_result{0};
    std::vector<Ctl> ctls;
};

struct OwnerMsg {
    u32 msg;
    u64 wp, lp;
    u32 flags;  ///< the FINDREPLACE Flags at delivery
    bool dialog_alive;
};

struct FontFace {
    std::u16string name;
    u32 type;
    u8 pitch_family;
    std::vector<u8> charsets;
    std::vector<std::pair<std::u16string, std::pair<i32, bool>>> styles;  // name, (weight, italic)
};


std::string narrow(const std::u16string& s) {
    std::string o;
    for (char16_t c : s) o.push_back(c < 0x80 ? static_cast<char>(c) : '?');
    return o;
}
std::u16string lower(std::u16string s) {
    for (auto& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char16_t>(c + 32);
    return s;
}

class Comdlg32Dialogs : public ::testing::TestWithParam<bool> {
protected:
    bool x64() const { return GetParam(); }

    void SetUp() override {
        ASSERT_TRUE(memory_.map_region(kHeap, kHeapSize, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory_.map_region(kStack, kStackSize, MemoryProtection::ReadWrite).is_ok());
        thunks_ = std::make_unique<ThunkRegistry>(0x70000000);
        heap_next_ = kHeap + 0x1000;
        register_fakes();
        ASSERT_TRUE(thunks_->register_dll("comdlg32.dll", create_comdlg32_thunks()).is_ok());
        set_comdlg32_thunk_registry(thunks_.get());
        set_comdlg32_guest_call([this](GuestAddr fn, const u64* a, usize n, bool) { return guest_call(fn, a, n); });
        hook_ = [](u64, u32, u64, u64) -> u64 { return 0; };
        fonts_ = {
            {u"Arial", 4, 0x22, {0, 161, 204}, {{u"Regular", {400, false}}, {u"Italic", {400, true}},
                                                  {u"Bold", {700, false}}, {u"Bold Italic", {700, true}}}},
            {u"Courier New", 4, 0x31, {0}, {{u"Regular", {400, false}}, {u"Bold", {700, false}}}},
            {u"Tahoma", 4, 0x22, {0}, {{u"Regular", {400, false}}, {u"Bold", {700, false}}}},
            {u"Marlett", 4, 0x02, {2}, {{u"Medium", {500, false}}}},
            {u"Fixedsys", 1, 0x31, {0}, {{u"Regular", {400, false}}}},
            {u"Modern", 0, 0x32, {255}, {{u"Regular", {400, false}}}},
            {u"@MS Gothic", 4, 0x31, {128}, {{u"Regular", {400, false}}}},
        };
    }
    void TearDown() override {
        set_comdlg32_guest_call({});
        set_comdlg32_thunk_registry(nullptr);
    }

    // --- guest calls ---------------------------------------------------------
    u64 guest_call(GuestAddr fn, const u64* args, usize n) {
        if (fn == kHook) return hook_(args[0], static_cast<u32>(args[1]), args[2], args[3]);
        auto handler = thunks_->resolve_handler(fn);
        if (handler.is_err()) {
            ADD_FAILURE() << "guest call to unknown address";
            return 0;
        }
        cpu::CpuState cpu;
        const GuestAddr sp = kStack + kStackSize - 0x8000 - static_cast<GuestAddr>(depth_++) * 0x1000;
        if (x64()) {
            cpu.init_long_mode();
            u64* regs[4] = {&cpu.gpr.rcx, &cpu.gpr.rdx, &cpu.gpr.r8, &cpu.gpr.r9};
            for (usize i = 0; i < n; ++i) {
                if (i < 4) *regs[i] = args[i];
                (void)memory_.write_u64(sp + 8 + i * 8, args[i]);
            }
            cpu.gpr.rsp = sp;
        } else {
            cpu.init_protected_mode();
            for (usize i = 0; i < n; ++i) (void)memory_.write_u32(sp + 4 + i * 4, static_cast<u32>(args[i]));
            cpu.set_sp(sp);
        }
        Marshaler m(memory_);
        m.attach_cpu(cpu);
        (*handler.value())(m);
        --depth_;
        return x64() ? cpu.gpr.rax : (cpu.gpr.rax & 0xFFFFFFFFu);
    }
    u64 comdlg(const char* name, std::vector<u64> args) {
        auto fn = thunks_->get_thunk_address("comdlg32.dll", name);
        EXPECT_TRUE(fn.is_ok()) << name;
        set_last_error(0xDEAD);
        return guest_call(fn.value(), args.data(), args.size());
    }
    u32 cderr() { return static_cast<u32>(comdlg("CommDlgExtendedError", {})); }
    u64 dlgproc(Window& w, u32 msg, u64 wp, u64 lp) {
        const u64 a[4] = {w.hwnd, msg, wp, lp};
        return guest_call(w.proc, a, 4);
    }
    void command(Window& w, u32 id, u32 code = 0) {
        (void)dlgproc(w, WM_COMMAND, (u64{code} << 16) | id, ctl_handle(w, id));
    }

    // --- memory ----------------------------------------------------------------
    GuestAddr alloc(u32 size) {
        const GuestAddr at = heap_next_;
        heap_next_ += (size + 15) & ~15u;
        for (u32 i = 0; i < size; ++i) (void)memory_.write_u8(at + i, 0);
        return at;
    }
    GuestAddr wbuf(const std::u16string& s, u32 units, u16 fill = 'Q') {
        const GuestAddr at = alloc(units * 2 + 2);
        for (u32 i = 0; i < units; ++i) (void)memory_.write_u16(at + i * 2, i < s.size() ? s[i] : (i == s.size() ? 0 : fill));
        return at;
    }
    GuestAddr abuf(const std::string& s, u32 bytes, u8 fill = 'Q') {
        const GuestAddr at = alloc(bytes + 1);
        for (u32 i = 0; i < bytes; ++i) (void)memory_.write_u8(at + i, i < s.size() ? s[i] : (i == s.size() ? 0 : fill));
        return at;
    }
    std::u16string read_w(GuestAddr at, usize max = 512) {
        std::u16string s;
        for (usize i = 0; i < max; ++i) {
            const u16 c = memory_.read_u16(at + i * 2).value_or(0);
            if (c == 0) break;
            s.push_back(c);
        }
        return s;
    }
    std::string read_a(GuestAddr at, usize max = 512) {
        std::string s;
        for (usize i = 0; i < max; ++i) {
            const u8 c = memory_.read_u8(at + i).value_or(0);
            if (c == 0) break;
            s.push_back(static_cast<char>(c));
        }
        return s;
    }
    /// The probe's rendering of a buffer: @p n units, NUL as '|'.
    std::string dump_w(GuestAddr at, usize n) {
        std::string s;
        for (usize i = 0; i < n; ++i) {
            const u16 c = memory_.read_u16(at + i * 2).value_or(0);
            s.push_back(c == 0 ? '|' : static_cast<char>(c));
        }
        return s;
    }
    void put_ptr(GuestAddr at, u64 v) {
        if (x64()) (void)memory_.write_u64(at, v);
        else (void)memory_.write_u32(at, static_cast<u32>(v));
    }

    // --- FINDREPLACE -----------------------------------------------------------
    u32 fr_size() const { return x64() ? 80 : 40; }
    u32 fr_flags_at() const { return x64() ? 24 : 12; }
    GuestAddr make_fr(u32 flags, u16 find_len, const std::u16string& find, GuestAddr hook = 0,
                      const std::u16string& with = u"thread", u16 with_len = 160) {
        const GuestAddr fr = alloc(fr_size());
        (void)memory_.write_u32(fr, fr_size());
        put_ptr(fr + (x64() ? 8 : 4), kOwner);
        (void)memory_.write_u32(fr + fr_flags_at(), flags);
        find_buf_ = wbuf(find, 128);
        repl_buf_ = wbuf(with, 128);
        put_ptr(fr + (x64() ? 32 : 16), find_buf_);
        put_ptr(fr + (x64() ? 40 : 20), repl_buf_);
        (void)memory_.write_u16(fr + (x64() ? 48 : 24), find_len);
        (void)memory_.write_u16(fr + (x64() ? 50 : 26), with_len);
        put_ptr(fr + (x64() ? 56 : 28), 0x5150);
        put_ptr(fr + (x64() ? 64 : 32), hook);
        return fr;
    }
    u32 flags_of(GuestAddr fr) { return memory_.read_u32(fr + fr_flags_at()).value_or(0); }

    // --- window model -----------------------------------------------------------
    Window* win(u64 h) {
        for (auto& w : windows_) if (w->hwnd == h && w->alive) return w.get();
        return nullptr;
    }
    u64 ctl_handle(const Window& w, u32 id) {
        for (usize i = 0; i < w.ctls.size(); ++i) if (w.ctls[i].id == id) return w.hwnd + 0x100 + i;
        return 0;
    }
    std::pair<Window*, Ctl*> ctl_of(u64 h) {
        for (auto& w : windows_) {
            if (!w->alive || h < w->hwnd + 0x100 || h >= w->hwnd + 0x100 + w->ctls.size()) continue;
            return {w.get(), &w->ctls[h - w->hwnd - 0x100]};
        }
        return {nullptr, nullptr};
    }
    Ctl* ctl(Window& w, u32 id) {
        for (auto& c : w.ctls) if (c.id == id) return &c;
        return nullptr;
    }

    /// DLGTEMPLATE (non-EX) parser.
    void parse_template(GuestAddr t, Window& w) {
        auto u16at = [&](GuestAddr a) { return memory_.read_u16(a).value_or(0); };
        GuestAddr p = t;
        const u32 style = memory_.read_u32(p).value_or(0);
        p += 8;
        const u16 cdit = u16at(p);
        p += 2 + 8;
        auto sz = [&](std::u16string* out) {
            if (u16at(p) == 0xFFFF) { p += 4; return; }
            std::u16string s;
            while (u16 c = u16at(p)) { s.push_back(c); p += 2; }
            p += 2;
            if (out) *out = s;
        };
        sz(nullptr);
        sz(nullptr);
        sz(&w.title);
        if (style & 0x40) { p += 2; sz(&font_); }
        template_style_ = style;
        for (u16 i = 0; i < cdit; ++i) {
            p = (p + 3) & ~GuestAddr{3};
            Ctl c;
            c.style = memory_.read_u32(p).value_or(0);
            p += 8 + 8;
            c.id = u16at(p);
            p += 2;
            if (u16at(p) == 0xFFFF) { c.cls = u16at(p + 2); p += 4; } else sz(nullptr);
            sz(&c.text);
            const u16 extra = u16at(p);
            p += 2 + extra;
            c.visible = (c.style & 0x10000000u) != 0;
            c.enabled = (c.style & 0x08000000u) == 0;
            w.ctls.push_back(c);
        }
    }
    Window& create(GuestAddr templ, GuestAddr proc, u64 cookie, bool modal) {
        auto w = std::make_unique<Window>();
        w->hwnd = 0x00020000 + 0x1000 * static_cast<u64>(windows_.size());
        w->proc = proc;
        w->visible = false;
        parse_template(templ, *w);
        windows_.push_back(std::move(w));
        Window& ref = *windows_.back();
        (void)dlgproc(ref, WM_INITDIALOG, 0, cookie);
        if (modal) ref.visible = true;  // DialogBox shows the dialog itself
        return ref;
    }
    void destroy(Window& w) {
        if (!w.alive) return;
        (void)dlgproc(w, WM_DESTROY, 0, 0);
        (void)dlgproc(w, WM_NCDESTROY, 0, 0);
        w.alive = false;
    }

    void add(DllExports& e, const char* name, std::function<u64(Marshaler&)> fn) {
        e.entries.push_back(ExportEntry{name, 0, [fn](Marshaler& m) { m.set_return(fn(m)); }, 0});
    }

    /// The combo box messages the dialogs use.
    u64 combo(Window& w, Ctl& c, u32 msg, u64 wp, GuestAddr lp) {
        const bool sorted = (c.style & 0x100) != 0;
        const u64 err = x64() ? ~u64{0} : 0xFFFFFFFFu;
        switch (msg) {
        case 0x143: {  // CB_ADDSTRING
            const std::u16string s = read_w(lp);
            auto pos = c.items.end();
            if (sorted) pos = std::find_if(c.items.begin(), c.items.end(), [&](auto& it) { return lower(it.first) > lower(s); });
            return static_cast<u64>(c.items.insert(pos, {s, 0}) - c.items.begin());
        }
        case 0x14A: {  // CB_INSERTSTRING (-1: the end)
            const usize at = static_cast<i64>(wp) < 0 || (!x64() && wp == 0xFFFFFFFFu) || wp > c.items.size() ? c.items.size() : wp;
            c.items.insert(c.items.begin() + static_cast<long>(at), {read_w(lp), 0});
            return at;
        }
        case 0x151: if (wp < c.items.size()) c.items[wp].second = lp; return 0;     // CB_SETITEMDATA
        case 0x150: return wp < c.items.size() ? c.items[wp].second : err;         // CB_GETITEMDATA
        case 0x14B: c.items.clear(); c.cursel = -1; c.text.clear(); return 0;      // CB_RESETCONTENT
        case 0x146: return c.items.size();                                         // CB_GETCOUNT
        case 0x147: return c.cursel < 0 ? err : static_cast<u64>(c.cursel);        // CB_GETCURSEL
        case 0x14E:                                                                // CB_SETCURSEL
            if (static_cast<i64>(wp) >= 0 && wp < c.items.size()) {
                c.cursel = static_cast<int>(wp);
                c.text = c.items[wp].first;
                return wp;
            }
            c.cursel = -1;
            return err;
        case 0x149: return wp < c.items.size() ? c.items[wp].first.size() : err;   // CB_GETLBTEXTLEN
        case 0x148: {                                                              // CB_GETLBTEXT
            if (wp >= c.items.size()) return err;
            const auto& s = c.items[wp].first;
            for (usize i = 0; i <= s.size(); ++i) (void)memory_.write_u16(lp + i * 2, i < s.size() ? s[i] : 0);
            return s.size();
        }
        case 0x158: {                                                              // CB_FINDSTRINGEXACT
            const std::u16string s = lower(read_w(lp));
            for (usize i = 0; i < c.items.size(); ++i) if (lower(c.items[i].first) == s) return i;
            return err;
        }
        default: (void)w; return 0;
        }
    }

    void register_fakes() {
        DllExports u;
        auto create_dialog = [this](Marshaler& m) -> u64 {
            dialog_instance_ = m.arg_ptr(0);
            dialog_owner_ = m.arg(2);
            const GuestAddr t = m.arg_ptr(1);
            if (t == 0 || memory_.read_u32(t).is_err()) return 0;
            Window& w = create(t, m.arg_ptr(3), m.arg(4), false);
            return w.hwnd;
        };
        add(u, "CreateDialogIndirectParamW", create_dialog);
        add(u, "DialogBoxIndirectParamW", [this](Marshaler& m) -> u64 {
            dialog_instance_ = m.arg_ptr(0);
            dialog_owner_ = m.arg(2);
            Window& w = create(m.arg_ptr(1), m.arg_ptr(3), m.arg(4), true);
            if (user_) user_(w);
            if (!w.ended) { ADD_FAILURE() << "the Font dialog did not end"; destroy(w); return static_cast<u64>(-1); }
            const u64 r = w.result;
            destroy(w);
            return r;
        });
        add(u, "EndDialog", [this](Marshaler& m) -> u64 {
            if (Window* w = win(m.arg(0))) { w->ended = true; w->result = m.arg(1); }
            return 1;
        });
        add(u, "DestroyWindow", [this](Marshaler& m) -> u64 {
            if (Window* w = win(m.arg(0))) { destroy(*w); return 1; }
            return 0;
        });
        add(u, "IsWindow", [this](Marshaler& m) -> u64 { return m.arg(0) == kOwner || win(m.arg(0)) != nullptr; });
        add(u, "GetDlgItem", [this](Marshaler& m) -> u64 {
            Window* w = win(m.arg(0));
            return w ? ctl_handle(*w, m.arg32(1)) : 0;
        });
        add(u, "ShowWindow", [this](Marshaler& m) -> u64 {
            if (Window* w = win(m.arg(0))) { const bool was = w->visible; w->visible = m.arg32(1) != 0; return was; }
            auto [w, c] = ctl_of(m.arg(0));
            if (!c) return 0;
            const bool was = c->visible;
            c->visible = m.arg32(1) != 0;
            return was;
        });
        add(u, "EnableWindow", [this](Marshaler& m) -> u64 {
            auto [w, c] = ctl_of(m.arg(0));
            if (!c) return 0;
            const bool was = !c->enabled;
            c->enabled = m.arg32(1) != 0;
            return was;
        });
        add(u, "SetWindowTextW", [this](Marshaler& m) -> u64 {
            const std::u16string s = read_w(m.arg_ptr(1));
            if (Window* w = win(m.arg(0))) { w->title = s; return 1; }
            auto [w, c] = ctl_of(m.arg(0));
            if (!c) return 0;
            c->text = s;
            if (c->cls == 0x81) (void)dlgproc(*w, WM_COMMAND, (u64{0x300} << 16) | c->id, m.arg(0));  // EN_CHANGE
            return 1;
        });
        auto text_of = [this](u64 h) -> std::u16string {
            if (Window* w = win(h)) return w->title;
            auto [w, c] = ctl_of(h);
            return c ? c->text : std::u16string();
        };
        add(u, "GetWindowTextLengthW", [text_of](Marshaler& m) -> u64 { return text_of(m.arg(0)).size(); });
        add(u, "GetWindowTextW", [this, text_of](Marshaler& m) -> u64 {
            const std::u16string s = text_of(m.arg(0));
            const u32 cch = m.arg32(2);
            if (cch == 0) return 0;
            const usize n = std::min<usize>(s.size(), cch - 1);
            for (usize i = 0; i < n; ++i) (void)memory_.write_u16(m.arg_ptr(1) + i * 2, s[i]);
            (void)memory_.write_u16(m.arg_ptr(1) + n * 2, 0);
            return n;
        });
        add(u, "RegisterWindowMessageW", [this](Marshaler& m) -> u64 {
            const std::string name = narrow(read_w(m.arg_ptr(0)));
            auto [it, fresh] = messages_.emplace(name, 0xC100u + static_cast<u32>(messages_.size()));
            (void)fresh;
            return it->second;
        });
        add(u, "SendMessageW", [this](Marshaler& m) -> u64 {
            const u64 h = m.arg(0);
            const u32 msg = m.arg32(1);
            const u64 wp = m.arg(2);
            const GuestAddr lp = m.arg_ptr(3);
            if (h == kOwner) {
                u32 flags = 0;
                if (msg == messages_["commdlg_FindReplace"]) flags = memory_.read_u32(lp + fr_flags_at()).value_or(0);
                owner_msgs_.push_back({msg, wp, lp, flags, last_dialog_ != nullptr && last_dialog_->alive});
                if (on_owner_) on_owner_(msg, wp, lp);
                return 0;
            }
            if (Window* w = win(h)) {
                (void)dlgproc(*w, msg, wp, lp);
                return w->msg_result;
            }
            auto [w, c] = ctl_of(h);
            if (!c) return 0;
            switch (msg) {
            case 0x00F0: return static_cast<u64>(c->check);
            case 0x00F1: c->check = static_cast<int>(wp); return 0;
            case 0x00C5: c->limit = wp == 0 ? 0x7FFFFFFE : static_cast<u32>(wp); return 0;  // EM_LIMITTEXT
            default: return c->cls == 0x85 ? combo(*w, *c, msg, wp, lp) : 0;
            }
        });
        add(u, "MessageBoxW", [this](Marshaler& m) -> u64 {
            boxes_.push_back({m.arg(0), narrow(read_w(m.arg_ptr(1))), narrow(read_w(m.arg_ptr(2))), m.arg32(3)});
            return 1;
        });
        add(u, "SetFocus", [this](Marshaler& m) -> u64 { focus_ = m.arg(0); return 0; });
        add(u, "InvalidateRect", [](Marshaler&) -> u64 { return 1; });
        add(u, "GetDC", [](Marshaler&) -> u64 { return 0x0DC0; });
        add(u, "ReleaseDC", [](Marshaler&) -> u64 { return 1; });
        auto set_long = [this](Marshaler& m) -> u64 {
            if (Window* w = win(m.arg(0)); w && m.arg32(1) == 0) { const u64 o = w->msg_result; w->msg_result = m.arg(2); return o; }
            return 0;
        };
        add(u, "SetWindowLongW", set_long);
        add(u, "SetWindowLongPtrW", set_long);
        ASSERT_TRUE(thunks_->register_dll("user32.dll", std::move(u)).is_ok());

        DllExports g;
        add(g, "GetDeviceCaps", [](Marshaler& m) -> u64 { return m.arg32(1) == 90 ? 96 : 0; });
        add(g, "EnumFontFamiliesExW", [this](Marshaler& m) -> u64 { return enum_fonts(m); });
        ASSERT_TRUE(thunks_->register_dll("gdi32.dll", std::move(g)).is_ok());

        DllExports k;
        add(k, "LocalAlloc", [this](Marshaler& m) -> u64 { return alloc(static_cast<u32>(m.arg(1))); });
        add(k, "LocalFree", [](Marshaler&) -> u64 { return 0; });
        add(k, "MulDiv", [](Marshaler& m) -> u64 {
            const i64 a = static_cast<i32>(m.arg32(0)), b = static_cast<i32>(m.arg32(1)), c = static_cast<i32>(m.arg32(2));
            const i64 p = a * b;
            return static_cast<u32>(static_cast<i32>((p + (p >= 0 ? c / 2 : -c / 2)) / c));
        });
        auto find_res = [this](Marshaler& m, bool wide) -> u64 {
            if (m.arg(0) != kModule || m.arg32(2) != 5) return 0;
            const GuestAddr name = m.arg_ptr(1);
            if (name == 0) return 0;
            const std::string key = name <= 0xFFFF ? "#" + std::to_string(name) : (wide ? narrow(read_w(name)) : read_a(name));
            auto it = resources_.find(key);
            return it == resources_.end() ? 0 : it->second;
        };
        add(k, "FindResourceW", [find_res](Marshaler& m) { return find_res(m, true); });
        add(k, "FindResourceA", [find_res](Marshaler& m) { return find_res(m, false); });
        add(k, "LoadResource", [](Marshaler& m) -> u64 { return m.arg(1); });
        add(k, "LockResource", [](Marshaler& m) -> u64 { return m.arg(0); });
        ASSERT_TRUE(thunks_->register_dll("kernel32.dll", std::move(k)).is_ok());
    }

    /// EnumFontFamiliesExW over fonts_: an empty face lists one entry per
    /// family and charset, a face every style per charset (Vitreo's gdi32
    /// order); TRUETYPE / RASTER / vector types from the table.
    u64 enum_fonts(Marshaler& m) {
        const GuestAddr lf = m.arg_ptr(1);
        const GuestAddr proc = m.arg_ptr(2);
        const u64 lparam = m.arg(3);
        const u8 charset = memory_.read_u8(lf + 23).value_or(1);
        const std::u16string face = read_w(lf + 28, 32);
        const GuestAddr elf = alloc(348), ntm = alloc(100);
        const std::map<u8, std::u16string> names = {{0, u"Western"}, {161, u"Greek"}, {204, u"Cyrillic"},
                                                     {2, u"Symbol"},  {255, u"OEM/DOS"}, {128, u"Japanese"}};
        u64 last = 1;
        for (const FontFace& f : fonts_) {
            if (!face.empty() && lower(face) != lower(f.name)) continue;
            for (u8 cs : f.charsets) {
                if (charset != 1 && charset != cs) continue;
                for (const auto& st : f.styles) {
                    for (u32 i = 0; i < 348; ++i) (void)memory_.write_u8(elf + i, 0);
                    (void)memory_.write_u32(elf, static_cast<u32>(-32));
                    (void)memory_.write_u32(elf + 16, static_cast<u32>(st.second.first));
                    (void)memory_.write_u8(elf + 20, st.second.second ? 255 : 0);
                    (void)memory_.write_u8(elf + 23, cs);
                    (void)memory_.write_u8(elf + 24, f.type == 1 ? 1 : 3);
                    (void)memory_.write_u8(elf + 25, 2);
                    (void)memory_.write_u8(elf + 26, 1);
                    (void)memory_.write_u8(elf + 27, f.pitch_family);
                    for (usize i = 0; i < f.name.size(); ++i) (void)memory_.write_u16(elf + 28 + i * 2, f.name[i]);
                    for (usize i = 0; i < st.first.size(); ++i) (void)memory_.write_u16(elf + 92 + 128 + i * 2, st.first[i]);
                    const std::u16string script = names.at(cs);
                    for (usize i = 0; i < script.size(); ++i) (void)memory_.write_u16(elf + 92 + 192 + i * 2, script[i]);
                    const u64 args[4] = {elf, ntm, f.type, lparam};
                    last = guest_call(proc, args, 4);
                    if (face.empty()) break;  // one entry per family (and charset)
                }
            }
        }
        return last;
    }

    // --- CHOOSEFONT --------------------------------------------------------------
    struct CfAt { u32 size, owner, logfont, point_size, flags, colors, cust, hook, templ, instance, style, font_type, smin, smax; };
    CfAt cfl() const {
        return x64() ? CfAt{104, 8, 24, 32, 36, 40, 48, 56, 64, 72, 80, 88, 92, 96}
                     : CfAt{60, 4, 12, 16, 20, 24, 28, 32, 36, 40, 44, 48, 52, 56};
    }
    /// A CHOOSEFONT set up like the probe's cf_run: hook, rgb 0x123456,
    /// iPointSize 77, nFontType 0x1111, sizes 9..30, lpszStyle "Bold".
    GuestAddr make_cf(u32 flags, const std::u16string& face, i32 height, i32 weight, u8 charset = 0,
                      bool wide = true) {
        const CfAt L = cfl();
        logfont_ = alloc(92);
        (void)memory_.write_u32(logfont_, static_cast<u32>(height));
        (void)memory_.write_u32(logfont_ + 16, static_cast<u32>(weight));
        (void)memory_.write_u8(logfont_ + 23, charset);
        for (usize i = 0; i < face.size(); ++i) {
            if (wide) (void)memory_.write_u16(logfont_ + 28 + i * 2, face[i]);
            else (void)memory_.write_u8(logfont_ + 28 + i, static_cast<u8>(face[i]));
        }
        style_ = wide ? wbuf(u"Bold", 32, 0) : abuf("Bold", 32, 0);
        const GuestAddr cf = alloc(L.size);
        (void)memory_.write_u32(cf, L.size);
        put_ptr(cf + L.owner, kOwner);
        put_ptr(cf + L.logfont, logfont_);
        (void)memory_.write_u32(cf + L.point_size, 77);
        (void)memory_.write_u32(cf + L.flags, flags);
        (void)memory_.write_u32(cf + L.colors, 0x123456);
        put_ptr(cf + L.cust, 0x5150);
        put_ptr(cf + L.hook, (flags & 0x8) ? kHook : 0);
        put_ptr(cf + L.style, style_);
        (void)memory_.write_u16(cf + L.font_type, 0x1111);
        (void)memory_.write_u32(cf + L.smin, 9);
        (void)memory_.write_u32(cf + L.smax, 30);
        return cf;
    }
    std::vector<std::string> items(Window& w, u32 id) {
        std::vector<std::string> o;
        if (Ctl* c = ctl(w, id)) for (auto& it : c->items) o.push_back(narrow(it.first));
        return o;
    }
    std::string text(Window& w, u32 id) { Ctl* c = ctl(w, id); return c ? narrow(c->text) : std::string("<absent>"); }
    void select(Window& w, u32 id, const std::u16string& s) {
        Ctl* c = ctl(w, id);
        for (usize i = 0; i < c->items.size(); ++i) if (c->items[i].first == s) { c->cursel = static_cast<int>(i); c->text = s; }
        command(w, id, 1);
    }
    /// The user edits an edit control: its text, then EN_CHANGE.
    void guest_set_text(Window& w, u32 id, const std::u16string& s) {
        ctl(w, id)->text = s;
        command(w, id, 0x300);
    }
    void type(Window& w, u32 id, const std::u16string& s) {
        Ctl* c = ctl(w, id);
        c->text = s;
        command(w, id, 5);
    }

    struct Box { u64 owner; std::string text, caption; u32 type; };

    GuestMemory memory_;
    std::unique_ptr<ThunkRegistry> thunks_;
    GuestAddr heap_next_{0};
    int depth_{0};
    std::vector<std::unique_ptr<Window>> windows_;
    Window* last_dialog_{nullptr};
    std::map<std::string, u32> messages_;
    std::map<std::string, GuestAddr> resources_;
    std::vector<OwnerMsg> owner_msgs_;
    std::function<void(u32, u64, u64)> on_owner_;
    std::function<u64(u64, u32, u64, u64)> hook_;
    std::function<void(Window&)> user_;
    std::vector<Box> boxes_;
    std::vector<FontFace> fonts_;
    u64 focus_{0};
    u64 dialog_owner_{0};
    GuestAddr dialog_instance_{0};
    u32 template_style_{0};
    std::u16string font_;
    GuestAddr find_buf_{0}, repl_buf_{0}, logfont_{0}, style_{0};
};

std::vector<std::string> expected_lines(bool x64) {
    std::ifstream f(std::string(VITREO_ORACLE_PROBE_DIR) + (x64 ? "/comdlg_dialogs_probe64.expected"
                                                                 : "/comdlg_dialogs_probe32.expected"));
    EXPECT_TRUE(f.good());
    std::vector<std::string> out;
    for (std::string l; std::getline(f, l);) {
        if (!l.empty() && l.back() == '\r') l.pop_back();
        out.push_back(l);
    }
    return out;
}
std::string field(const std::string& line, const std::string& key) {
    const auto p = line.find(" " + key + "=");
    if (p == std::string::npos) return {};
    const auto s = p + key.size() + 2;
    return line.substr(s, line.find(' ', s) - s);
}
u32 hex(const std::string& s) { return static_cast<u32>(std::stoul(s, nullptr, 16)); }

// ============================================================== Find / Replace

/// Every "fs" / "rs" line: the controls' visibility, enable and check state
/// after FindText / ReplaceText with those flags, and Flags after Find Next
/// and after Cancel.
TEST_P(Comdlg32Dialogs, FindReplaceStateTableMatchesWindows) {
    usize n = 0;
    for (const std::string& line : expected_lines(x64())) {
        const bool replace = line.rfind("rs ", 0) == 0;
        if (!replace && line.rfind("fs ", 0) != 0) continue;
        const u32 flags = hex(field(line, "flags"));
        const GuestAddr fr = make_fr(flags, 160, u"needle");
        const u64 h = comdlg(replace ? "ReplaceTextW" : "FindTextW", {fr});
        ASSERT_NE(h, 0u) << line;
        Window& w = *win(h);
        last_dialog_ = &w;
        std::string got;
        for (const Ctl& c : w.ctls) {
            char b[8];
            std::snprintf(b, sizeof b, "%03x", c.id & 0xFFF);
            got += std::string(" ") + b + ":" + (c.visible && w.visible ? "v" : "h") + (c.enabled ? "e" : "d");
            if (c.cls == 0x80) got += std::to_string(c.check);
        }
        const auto a = line.find(" fff:");
        const auto b = line.find(" after_ok=");
        EXPECT_EQ(got, line.substr(a, b - a)) << line;
        EXPECT_EQ(narrow(ctl(w, 0x480)->text), "needle");
        command(w, 1);
        EXPECT_EQ(flags_of(fr), hex(field(line, "after_ok"))) << line;
        command(w, 2);
        EXPECT_EQ(flags_of(fr), hex(field(line, "after_cancel"))) << line;
        EXPECT_FALSE(w.alive);
        ++n;
    }
    EXPECT_EQ(n, 24u);
}

TEST_P(Comdlg32Dialogs, FindTemplateIsTheMeasuredOne) {
    const GuestAddr fr = make_fr(0x1, 160, u"needle");
    const u64 h = comdlg("FindTextW", {fr});
    ASSERT_NE(h, 0u);
    EXPECT_EQ(get_last_error(), 0u);  // "fa success_lasterr_ok lasterr=00000000"
    Window& w = *win(h);
    EXPECT_EQ(narrow(w.title), "Find");
    EXPECT_EQ(narrow(font_), "MS Shell Dlg");
    EXPECT_EQ(template_style_ | 0x10000000u, 0x94C800C4u);  // "dlg find style=94c800c4"
    EXPECT_EQ(dialog_owner_, kOwner);
    EXPECT_TRUE(w.visible);
    std::vector<u32> ids;
    for (auto& c : w.ctls) ids.push_back(c.id);
    EXPECT_EQ(ids, (std::vector<u32>{0xFFFF, 0x480, 0x410, 0x411, 0x412, 0x430, 0x420, 0x421, 1, 2, 0x40E, 0x440}));
    EXPECT_EQ(narrow(ctl(w, 1)->text), "&Find Next");
    EXPECT_EQ(ctl(w, 0x480)->limit, 159u);  // "edt1_limit=159"
}

TEST_P(Comdlg32Dialogs, FindNextSendsFindMsgStringToTheOwner) {
    const GuestAddr fr = make_fr(0x1, 160, u"needle");
    Window& w = *win(comdlg("FindTextW", {fr}));
    last_dialog_ = &w;
    command(w, 1);
    command(w, 2);
    // "fa findnext ... log=FIND,00000009,lp=fr,wp=0,...,FIND,00000041,lp=fr,wp=0,dlg_alive"
    ASSERT_EQ(owner_msgs_.size(), 2u);
    EXPECT_EQ(owner_msgs_[0].msg, messages_["commdlg_FindReplace"]);
    EXPECT_EQ(owner_msgs_[0].flags, 0x9u);
    EXPECT_EQ(owner_msgs_[0].lp, fr);
    EXPECT_EQ(owner_msgs_[0].wp, 0u);
    EXPECT_EQ(owner_msgs_[1].flags, 0x41u);
    EXPECT_TRUE(owner_msgs_[1].dialog_alive);
    EXPECT_FALSE(w.alive);
}

TEST_P(Comdlg32Dialogs, FindBufferLimitsAndEmptyText) {
    // "fa buffer8 ... edt1_limit=7 ok_enabled_empty=0 ... buf="abcdefg|QQQQQQQQQQ""
    GuestAddr fr = make_fr(0, 8, u"abc");
    Window& w = *win(comdlg("FindTextW", {fr}));
    EXPECT_EQ(ctl(w, 0x480)->limit, 7u);
    guest_set_text(w, 0x480, u"");
    EXPECT_FALSE(ctl(w, 1)->enabled);
    guest_set_text(w, 0x480, u"abcdefghijklmnop");
    EXPECT_TRUE(ctl(w, 1)->enabled);
    command(w, 1);
    EXPECT_EQ(dump_w(find_buf_, 18), "abcdefg|QQQQQQQQQQ");
    command(w, 2);
    // "fa buffer1 ... edt1_limit=2147483646 ... buf="|QQQ...""
    fr = make_fr(0, 1, u"");
    Window& w1 = *win(comdlg("FindTextW", {fr}));
    EXPECT_EQ(ctl(w1, 0x480)->limit, 0x7FFFFFFEu);
    EXPECT_FALSE(ctl(w1, 1)->enabled);  // "fa empty_initial ok_enabled=0"
    guest_set_text(w1, 0x480, u"abcdefghijklmnop");
    command(w1, 1);
    EXPECT_EQ(dump_w(find_buf_, 4), "|QQQ");
    command(w1, 2);
}

TEST_P(Comdlg32Dialogs, FindReportsControlStatesAndKeepsOtherFlags) {
    // "fa toggle flags_toggled=0000000e flags_down=0000000f flags_end=00000047"
    GuestAddr fr = make_fr(0, 160, u"needle");
    Window& w = *win(comdlg("FindTextW", {fr}));
    for (u32 id : {0x410u, 0x411u}) ctl(w, id)->check = 1;
    command(w, 1);
    EXPECT_EQ(flags_of(fr), 0xEu);
    ctl(w, 0x420)->check = 0;
    ctl(w, 0x421)->check = 1;
    command(w, 1);
    EXPECT_EQ(flags_of(fr), 0xFu);
    command(w, 2);
    EXPECT_EQ(flags_of(fr), 0x47u);
    // "fa app_edits_flags flags_after_edit=00200249 flags_after_zero=00000009"
    fr = make_fr(0x1, 160, u"needle");
    Window& w2 = *win(comdlg("FindTextW", {fr}));
    (void)memory_.write_u32(fr + fr_flags_at(), flags_of(fr) | 0x10 | 0x20 | 0x40 | 0x200000 | 0x200);
    command(w2, 1);
    EXPECT_EQ(flags_of(fr), 0x00200249u);
    (void)memory_.write_u32(fr + fr_flags_at(), 0);
    command(w2, 1);
    EXPECT_EQ(flags_of(fr), 0x9u);
    command(w2, 2);
    // "fa toggle_wrap flags_toggled=0014000e"
    fr = make_fr(0x40000, 160, u"needle");
    Window& w3 = *win(comdlg("FindTextW", {fr}));
    for (u32 id : {0x410u, 0x411u, 0x412u}) ctl(w3, id)->check = 1;
    command(w3, 1);
    EXPECT_EQ(flags_of(fr), 0x0014000Eu);
    command(w3, 2);
}

TEST_P(Comdlg32Dialogs, FindHelpCloseAbortAndDestroy) {
    // "fa help ... log=HELP,wp=dlg,lp=struct" (sent even with the button hidden)
    GuestAddr fr = make_fr(0, 160, u"needle");
    Window& w = *win(comdlg("FindTextW", {fr}));
    command(w, 0x40E);
    ASSERT_EQ(owner_msgs_.size(), 1u);
    EXPECT_EQ(owner_msgs_[0].msg, messages_["commdlg_help"]);
    EXPECT_EQ(owner_msgs_[0].wp, w.hwnd);
    EXPECT_EQ(owner_msgs_[0].lp, fr);
    // "fa wm_close alive_after_close=0 flags_close=00000040"
    (void)dlgproc(w, WM_CLOSE, 0, 0);
    EXPECT_FALSE(w.alive);
    EXPECT_EQ(flags_of(fr), 0x40u);
    // "fa idabort alive_after_abort=0 flags_abort=00000040"
    fr = make_fr(0, 160, u"needle");
    Window& w2 = *win(comdlg("FindTextW", {fr}));
    command(w2, 3);
    EXPECT_FALSE(w2.alive);
    EXPECT_EQ(flags_of(fr), 0x40u);
    // "fa destroy ... flags_destroy=00000000 log=" (no message)
    fr = make_fr(0, 160, u"needle");
    Window& w3 = *win(comdlg("FindTextW", {fr}));
    owner_msgs_.clear();
    destroy(w3);
    EXPECT_TRUE(owner_msgs_.empty());
    EXPECT_EQ(flags_of(fr), 0u);
}

TEST_P(Comdlg32Dialogs, FindHookContract) {
    // "fa findnext_hook hook_lp_ok=1 ... HOOKINIT,hid_at_init ... FIND,00000109"
    u64 init_lp = 0;
    bool visible_at_init = true;
    hook_ = [&](u64 h, u32 msg, u64, u64 lp) -> u64 {
        if (msg == WM_INITDIALOG) { init_lp = lp; visible_at_init = win(h)->visible; return 1; }
        return 0;
    };
    GuestAddr fr = make_fr(0x101, 160, u"needle", kHook);
    Window& w = *win(comdlg("FindTextW", {fr}));
    EXPECT_EQ(init_lp, fr);
    EXPECT_FALSE(visible_at_init);
    EXPECT_TRUE(w.visible);
    command(w, 1);
    EXPECT_EQ(flags_of(fr), 0x109u);
    command(w, 2);
    // "fa hook_init_false visible=0"
    hook_ = [](u64, u32 msg, u64, u64) -> u64 { return msg == WM_INITDIALOG ? 0 : 0; };
    fr = make_fr(0x100, 160, u"needle", kHook);
    Window& w2 = *win(comdlg("FindTextW", {fr}));
    EXPECT_FALSE(w2.visible);
    command(w2, 2);
    // "fa hook_eats_ok flags_eaten=00000100"
    hook_ = [](u64, u32 msg, u64 wp, u64) -> u64 { return msg == WM_INITDIALOG || (msg == WM_COMMAND && wp == 1) ? 1 : 0; };
    fr = make_fr(0x100, 160, u"needle", kHook);
    Window& w3 = *win(comdlg("FindTextW", {fr}));
    owner_msgs_.clear();
    command(w3, 1);
    EXPECT_EQ(flags_of(fr), 0x100u);
    EXPECT_TRUE(owner_msgs_.empty());
    command(w3, 2);
    EXPECT_EQ(flags_of(fr), 0x140u);
}

TEST_P(Comdlg32Dialogs, ReplaceButtonsAndBuffers) {
    // "ra replace flags_replace=00000011 repl="R2|e" flags_replaceall=00000021
    //  flags_findnext=00000009 psh1_enabled_empty_repl=1 flags_replace_empty=00000011
    //  repl_empty="|2|e" repl_long="abcdefghijklmnop|Q" flags_end=00000041"
    const GuestAddr fr = make_fr(0, 160, u"needle");
    Window& w = *win(comdlg("ReplaceTextW", {fr}));
    EXPECT_EQ(narrow(w.title), "Replace");
    EXPECT_EQ(ctl(w, 0x481)->limit, 159u);
    EXPECT_EQ(narrow(ctl(w, 0x481)->text), "thread");
    guest_set_text(w, 0x481, u"R2");
    command(w, 0x400);
    EXPECT_EQ(flags_of(fr), 0x11u);
    EXPECT_EQ(dump_w(repl_buf_, 4), "R2|e");
    command(w, 0x401);
    EXPECT_EQ(flags_of(fr), 0x21u);
    command(w, 1);
    EXPECT_EQ(flags_of(fr), 0x9u);
    guest_set_text(w, 0x481, u"");
    EXPECT_TRUE(ctl(w, 0x400)->enabled);
    command(w, 0x400);
    EXPECT_EQ(dump_w(repl_buf_, 4), "|2|e");
    guest_set_text(w, 0x481, u"abcdefghijklmnop");
    command(w, 0x401);
    EXPECT_EQ(dump_w(repl_buf_, 18), "abcdefghijklmnop|Q");
    guest_set_text(w, 0x480, u"");
    // "ra replace_buffer8 ok_enabled_empty=0 psh1_enabled_empty=0 psh2_enabled_empty=0"
    EXPECT_FALSE(ctl(w, 1)->enabled);
    EXPECT_FALSE(ctl(w, 0x400)->enabled);
    EXPECT_FALSE(ctl(w, 0x401)->enabled);
    command(w, 2);
    EXPECT_EQ(flags_of(fr), 0x41u);
}

TEST_P(Comdlg32Dialogs, FindReplaceValidationAndTemplates) {
    // "ra repllen_zero hwnd=1", "ra repl_null hwnd=0 cderr=00004001 lasterr=00000000"
    GuestAddr fr = make_fr(0, 160, u"needle", 0, u"", 0);
    u64 h = comdlg("ReplaceTextW", {fr});
    EXPECT_NE(h, 0u);
    if (h) command(*win(h), 2);
    put_ptr(fr + (x64() ? 40 : 20), 0);
    EXPECT_EQ(comdlg("ReplaceTextW", {fr}), 0u);
    EXPECT_EQ(get_last_error(), 0u);
    EXPECT_EQ(cderr(), 0x4001u);
    h = comdlg("FindTextW", {fr});  // "fa find_ignores_repl_null hwnd=1"
    EXPECT_NE(h, 0u);
    if (h) command(*win(h), 2);
    // Templates: "fa template ... caption="Custom Find" extra=1 flags_ok=0000020d",
    // "template_missing cderr=6", "templatehandle_null cderr=4", "template_both cderr=6".
    std::vector<u8> t;
    auto u16v = [&](u16 v) { t.push_back(static_cast<u8>(v)); t.push_back(static_cast<u8>(v >> 8)); };
    auto u32v = [&](u32 v) { u16v(static_cast<u16>(v)); u16v(static_cast<u16>(v >> 16)); };
    auto str = [&](const std::u16string& s) { for (auto c : s) u16v(c); u16v(0); };
    auto item = [&](u16 cls, u32 style, u16 id, const std::u16string& text) {
        while (t.size() % 4) t.push_back(0);
        u32v(style); u32v(0); u16v(0); u16v(0); u16v(50); u16v(12); u16v(id); u16v(0xFFFF); u16v(cls); str(text); u16v(0);
    };
    u32v(0x80C80040); u32v(0); u16v(5); u16v(10); u16v(10); u16v(200); u16v(60); u16v(0); u16v(0);
    str(u"Custom Find"); u16v(8); str(u"MS Shell Dlg");
    item(0x81, 0x50010080, 0x480, u"");
    item(0x80, 0x50010001, 1, u"Next");
    item(0x80, 0x50010000, 2, u"Close");
    item(0x80, 0x50010003, 0x411, u"Case");
    item(0x82, 0x50000000, 0x500, u"extra");
    const GuestAddr res = alloc(static_cast<u32>(t.size()));
    (void)memory_.write_bytes(res, t.data(), t.size());
    resources_["#100"] = res;
    fr = make_fr(0x205, 160, u"needle");
    const GuestAddr instance_at = fr + (x64() ? 16 : 8), name_at = fr + (x64() ? 72 : 36);
    put_ptr(instance_at, kModule);
    put_ptr(name_at, 100);
    h = comdlg("FindTextW", {fr});
    ASSERT_NE(h, 0u);
    EXPECT_EQ(dialog_instance_, kModule);
    Window& w = *win(h);
    EXPECT_EQ(narrow(w.title), "Custom Find");
    EXPECT_NE(ctl(w, 0x500), nullptr);
    EXPECT_EQ(ctl(w, 0x411)->check, 1);
    command(w, 1);
    EXPECT_EQ(flags_of(fr), 0x20Du);
    command(w, 2);
    put_ptr(name_at, 555);
    EXPECT_EQ(comdlg("FindTextW", {fr}), 0u);
    EXPECT_EQ(cderr(), 0x6u);
    (void)memory_.write_u32(fr + fr_flags_at(), 0x2000);  // FR_ENABLETEMPLATEHANDLE
    put_ptr(instance_at, res);
    h = comdlg("FindTextW", {fr});
    ASSERT_NE(h, 0u);
    EXPECT_NE(ctl(*win(h), 0x500), nullptr);
    command(*win(h), 2);
    (void)memory_.write_u32(fr + fr_flags_at(), 0x2200);
    put_ptr(name_at, 100);
    EXPECT_EQ(comdlg("FindTextW", {fr}), 0u);  // ENABLETEMPLATE first: FindResource(res, ...) fails
    EXPECT_EQ(cderr(), 0x6u);
    (void)memory_.write_u32(fr + fr_flags_at(), 0x2000);
    put_ptr(instance_at, 0);
    EXPECT_EQ(comdlg("FindTextW", {fr}), 0u);
    EXPECT_EQ(cderr(), 0x4u);
}

TEST_P(Comdlg32Dialogs, ReplaceTextAConvertsThroughTheAnsiPage) {
    // "ansi replace hwnd=1 ... caption="Replace" edt1="needle" edt1_limit=7
    //  fbuf="abcdefg|QQ" rbuf="xy|e" flags=00000011"
    const GuestAddr fr = make_fr(0, 8, u"");
    const GuestAddr fa = abuf("needle", 64), ra = abuf("thread", 64);
    put_ptr(fr + (x64() ? 32 : 16), fa);
    put_ptr(fr + (x64() ? 40 : 20), ra);
    (void)memory_.write_u16(fr + (x64() ? 50 : 26), 64);
    const u64 h = comdlg("ReplaceTextA", {fr});
    ASSERT_NE(h, 0u);
    Window& w = *win(h);
    EXPECT_EQ(narrow(ctl(w, 0x480)->text), "needle");
    EXPECT_EQ(ctl(w, 0x480)->limit, 7u);
    guest_set_text(w, 0x480, u"abcdefghijkl");
    guest_set_text(w, 0x481, u"xy");
    command(w, 0x400);
    std::string fb, rb;
    for (u32 i = 0; i < 10; ++i) { const u8 c = memory_.read_u8(fa + i).value(); fb.push_back(c ? static_cast<char>(c) : '|'); }
    for (u32 i = 0; i < 4; ++i) { const u8 c = memory_.read_u8(ra + i).value(); rb.push_back(c ? static_cast<char>(c) : '|'); }
    EXPECT_EQ(fb, "abcdefg|QQ");
    EXPECT_EQ(rb, "xy|e");
    EXPECT_EQ(flags_of(fr), 0x11u);
    command(w, 2);
}

// ================================================================== Font

TEST_P(Comdlg32Dialogs, HookedFontDialogLayoutAndInitialState) {
    u64 init_lp = 0;
    hook_ = [&](u64, u32 msg, u64, u64 lp) -> u64 { if (msg == WM_INITDIALOG) init_lp = lp; return 0; };
    const GuestAddr cf = make_cf(0x49, u"Arial", -16, 400);
    std::vector<std::string> faces, styles, sizes, scripts, colors;
    user_ = [&](Window& w) {
        EXPECT_EQ(narrow(w.title), "Font");
        EXPECT_EQ(narrow(font_), "MS Shell Dlg");  // the pre-Windows 7 template with a hook
        std::vector<u32> ids;
        for (auto& c : w.ctls) ids.push_back(c.id);
        EXPECT_EQ(ids, (std::vector<u32>{0x440, 0x470, 0x441, 0x471, 0x442, 0x472, 0x430, 0x410, 0x411, 0x443,
                                         0x473, 0x431, 0x444, 0x445, 0x446, 0x474, 1, 2, 0x402, 0x40E}));
        // "dlg font_hook": effects, Apply and Help hidden and disabled.
        for (u32 id : {0x430u, 0x410u, 0x411u, 0x443u, 0x473u, 0x402u, 0x40Eu}) {
            EXPECT_FALSE(ctl(w, id)->visible) << std::hex << id;
            EXPECT_FALSE(ctl(w, id)->enabled) << std::hex << id;
        }
        EXPECT_FALSE(ctl(w, 0x444)->visible);
        faces = items(w, 0x470);
        styles = items(w, 0x471);
        sizes = items(w, 0x472);
        scripts = items(w, 0x474);
        colors = items(w, 0x473);
        EXPECT_EQ(text(w, 0x470), "Arial");
        EXPECT_EQ(text(w, 0x471), "Regular");
        EXPECT_EQ(text(w, 0x472), "12");
        EXPECT_EQ(text(w, 0x474), "Western");
        EXPECT_EQ(text(w, 0x473), "Custom");
        EXPECT_EQ(text(w, 0x444), "AaBbYyZz");
        command(w, 2);
    };
    EXPECT_EQ(comdlg("ChooseFontW", {cf}), 0u);
    EXPECT_EQ(cderr(), 0u);
    EXPECT_EQ(init_lp, cf);
    EXPECT_EQ(faces, (std::vector<std::string>{"@MS Gothic", "Arial", "Courier New", "Fixedsys", "Marlett", "Modern", "Tahoma"}));
    EXPECT_EQ(styles, (std::vector<std::string>{"Regular", "Italic", "Bold", "Bold Italic"}));
    EXPECT_EQ(sizes, (std::vector<std::string>{"8", "9", "10", "11", "12", "14", "16", "18", "20", "22", "24", "26",
                                               "28", "36", "48", "72"}));
    EXPECT_EQ(scripts, (std::vector<std::string>{"Western", "Greek", "Cyrillic"}));
    EXPECT_EQ(colors.size(), 17u);  // 16 named + "Custom" for 0x123456
    EXPECT_EQ(memory_.read_u32(cf + cfl().point_size).value(), 77u);  // Cancel leaves the structure
}

TEST_P(Comdlg32Dialogs, FontSimulatedStylesAndSizes) {
    std::map<std::string, std::vector<std::string>> got;
    auto run = [&](const char* name, u32 flags, const std::u16string& face, i32 weight) {
        const GuestAddr cf = make_cf(flags, face, -16, weight);
        user_ = [&, name](Window& w) {
            got[name] = items(w, 0x471);
            got[std::string(name) + "_sel"] = {text(w, 0x471)};
            got[std::string(name) + "_sizes"] = items(w, 0x472);
            command(w, 2);
        };
        (void)comdlg("ChooseFontW", {cf});
    };
    run("tahoma", 0x49, u"Tahoma", 400);         // "fh select_tahoma styles{Regular Bold Oblique Bold Oblique}"
    run("marlett", 0x49, u"Marlett", 400);       // "single_style_marlett styles{Medium,Medium Oblique,Bold,Bold Oblique}"
    run("marlett_nosim", 0x1049, u"Marlett", 400);
    run("limit", 0x2049, u"Arial", 400);         // "limitsize sizes{n=12 9..28}"
    EXPECT_EQ(got["tahoma"], (std::vector<std::string>{"Regular", "Bold", "Oblique", "Bold Oblique"}));
    EXPECT_EQ(got["marlett"], (std::vector<std::string>{"Medium", "Medium Oblique", "Bold", "Bold Oblique"}));
    EXPECT_EQ(got["marlett_sel"], (std::vector<std::string>{"Medium"}));
    EXPECT_EQ(got["marlett_nosim"], (std::vector<std::string>{"Medium"}));
    EXPECT_EQ(got["limit_sizes"], (std::vector<std::string>{"9", "10", "11", "12", "14", "16", "18", "20", "22", "24", "26", "28"}));
}

TEST_P(Comdlg32Dialogs, FontListFilters) {
    auto faces = [&](u32 flags, u8 charset = 0) {
        std::vector<std::string> out;
        const GuestAddr cf = make_cf(0x49 | flags, u"Arial", -16, 400, charset);
        user_ = [&](Window& w) { out = items(w, 0x470); command(w, 2); };
        (void)comdlg("ChooseFontW", {cf});
        return out;
    };
    using V = std::vector<std::string>;
    EXPECT_EQ(faces(0x4000), (V{"@MS Gothic", "Courier New", "Fixedsys"}));                     // FIXEDPITCHONLY
    EXPECT_EQ(faces(0x40000), (V{"@MS Gothic", "Arial", "Courier New", "Marlett", "Tahoma"}));  // TTONLY
    EXPECT_EQ(faces(0x20000), (V{"@MS Gothic", "Arial", "Courier New", "Marlett", "Modern", "Tahoma"}));  // SCALABLEONLY
    EXPECT_EQ(faces(0x800), (V{"@MS Gothic", "Arial", "Courier New", "Fixedsys", "Marlett", "Tahoma"}));  // NOVECTORFONTS
    EXPECT_EQ(faces(0x400), (V{"@MS Gothic", "Arial", "Courier New", "Fixedsys", "Tahoma"}));   // SCRIPTSONLY
    EXPECT_EQ(faces(0x1000000), (V{"Arial", "Courier New", "Fixedsys", "Marlett", "Modern", "Tahoma"}));  // NOVERTFONTS
    EXPECT_EQ(faces(0x400000, 2), (V{"Marlett"}));                                              // SELECTSCRIPT symbol
}

TEST_P(Comdlg32Dialogs, FontOkWritesTheMeasuredResult) {
    // "fr hook_messages ... pointsize=130 fonttype=0000e304 rgb=00800000
    //  lf{h=-17 wt=700 it=255 ul=1 so=1 cs=0 op=3 cp=2 q=1 pf=34 face="Tahoma"}"
    const GuestAddr cf = make_cf(0x149, u"Arial", -16, 400);
    user_ = [&](Window& w) {
        select(w, 0x470, u"Tahoma");
        select(w, 0x471, u"Bold Oblique");
        type(w, 0x472, u"13");
        ctl(w, 0x410)->check = 1;
        ctl(w, 0x411)->check = 1;
        select(w, 0x473, u"Navy");
        command(w, 1);
    };
    ASSERT_EQ(comdlg("ChooseFontW", {cf}), 1u);
    const CfAt L = cfl();
    EXPECT_EQ(memory_.read_u32(cf + L.point_size).value(), 130u);
    EXPECT_EQ(memory_.read_u16(cf + L.font_type).value(), 0xE304u);
    EXPECT_EQ(memory_.read_u32(cf + L.colors).value(), 0x800000u);
    EXPECT_EQ(memory_.read_u32(cf + L.flags).value(), 0x149u);
    EXPECT_EQ(static_cast<i32>(memory_.read_u32(logfont_).value()), -17);
    EXPECT_EQ(memory_.read_u32(logfont_ + 16).value(), 700u);
    const u8 want[8] = {255, 1, 1, 0, 3, 2, 1, 0x22};
    for (u32 i = 0; i < 8; ++i) EXPECT_EQ(memory_.read_u8(logfont_ + 20 + i).value(), want[i]) << i;
    EXPECT_EQ(narrow(read_w(logfont_ + 28)), "Tahoma");
    // "fr init_arial_w400 ... pointsize=120 fonttype=00006104" -- with a Regular face: REGULAR.
    const GuestAddr cf2 = make_cf(0xC9, u"Arial", -16, 700);
    user_ = [&](Window& w) { command(w, 1); };
    ASSERT_EQ(comdlg("ChooseFontW", {cf2}), 1u);
    EXPECT_EQ(memory_.read_u16(cf2 + L.font_type).value(), 0x6104u);
    EXPECT_EQ(narrow(read_w(style_)), "Bold");
    // Symbol-charset faces report no font-type bits ("single_style_marlett fonttype=00006400").
    const GuestAddr cf3 = make_cf(0x49, u"Marlett", -16, 400);
    ASSERT_EQ(comdlg("ChooseFontW", {cf3}), 1u);
    EXPECT_EQ(memory_.read_u16(cf3 + L.font_type).value(), 0x6400u);
    EXPECT_EQ(memory_.read_u8(logfont_ + 23).value(), 2u);
}

TEST_P(Comdlg32Dialogs, FontNoSelectionFlags) {
    const CfAt L = cfl();
    user_ = [&](Window& w) { command(w, 1); };
    // "fr noinit ... flags_out=00080009 pointsize=100 fonttype=00000400 lf{h=-13 wt=400 face=""}"
    GuestAddr cf = make_cf(0x9, u"Arial", -16, 400);
    ASSERT_EQ(comdlg("ChooseFontW", {cf}), 1u);
    EXPECT_EQ(memory_.read_u32(cf + L.flags).value(), 0x80009u);
    EXPECT_EQ(memory_.read_u32(cf + L.point_size).value(), 100u);
    EXPECT_EQ(memory_.read_u16(cf + L.font_type).value(), 0x400u);
    EXPECT_EQ(static_cast<i32>(memory_.read_u32(logfont_).value()), -13);
    EXPECT_EQ(read_w(logfont_ + 28), u"");
    // "fr init_arial_h0 flags_out=00200049 pointsize=100"
    cf = make_cf(0x49, u"Arial", 0, 400);
    ASSERT_EQ(comdlg("ChooseFontW", {cf}), 1u);
    EXPECT_EQ(memory_.read_u32(cf + L.flags).value(), 0x200049u);
    EXPECT_EQ(memory_.read_u32(cf + L.point_size).value(), 100u);
    // "fr bad_style_noforce flags_out=00100049 fonttype=00006204 lf{wt=400 it=255}"
    cf = make_cf(0x49, u"Arial", -16, 400);
    user_ = [&](Window& w) { type(w, 0x471, u"NoSuchStyle"); command(w, 1); };
    ASSERT_EQ(comdlg("ChooseFontW", {cf}), 1u);
    EXPECT_EQ(memory_.read_u32(cf + L.flags).value(), 0x100049u);
    EXPECT_EQ(memory_.read_u16(cf + L.font_type).value(), 0x6204u);
    EXPECT_EQ(memory_.read_u32(logfont_ + 16).value(), 400u);
    EXPECT_EQ(memory_.read_u8(logfont_ + 20).value(), 255u);
    // "fr size_0 flags_out=00200049 pointsize=0 lf{h=-13}"
    cf = make_cf(0x49, u"Arial", -16, 400);
    user_ = [&](Window& w) { type(w, 0x472, u"0"); command(w, 1); };
    ASSERT_EQ(comdlg("ChooseFontW", {cf}), 1u);
    EXPECT_EQ(memory_.read_u32(cf + L.flags).value(), 0x200049u);
    EXPECT_EQ(memory_.read_u32(cf + L.point_size).value(), 0u);
    EXPECT_EQ(static_cast<i32>(memory_.read_u32(logfont_).value()), -13);
    // "fr bad_face_noforce ret=1 flags_out=00080049 fonttype=00006104 face="Arial""
    cf = make_cf(0x49, u"Arial", -16, 700);
    user_ = [&](Window& w) { ctl(w, 0x470)->text = u"NoSuchFaceXyz"; command(w, 1); };
    ASSERT_EQ(comdlg("ChooseFontW", {cf}), 1u);
    EXPECT_EQ(memory_.read_u32(cf + L.flags).value(), 0x80049u);
    EXPECT_EQ(narrow(read_w(logfont_ + 28)), "Arial");
}

TEST_P(Comdlg32Dialogs, FontValidationBoxes) {
    struct Case { u32 flags; u32 id; std::u16string text; const char* box; };
    const Case cases[] = {
        {0x49, 0x472, u"abc", "Size must be a number."},          // "fr size_abc"
        {0x49, 0x472, u" 14 ", "Size must be a number."},         // "fr size_spaces"
        {0x49, 0x472, u"10.5", "Size must be a number."},         // "fr effects_color_10_5"
        {0x2049, 0x472, u"200", "Size must be between 9 and 30 points."},
        {0x10049, 0x470, u"NoSuchFaceXyz", "There is no font with that name.\nChoose a font from the list of fonts."},
        {0x10049, 0x471, u"NoSuchStyle", "This font is not available in that style.\nChoose a style from the list of styles."},
    };
    for (const Case& c : cases) {
        boxes_.clear();
        const GuestAddr cf = make_cf(c.flags, u"Arial", -16, 400);
        bool alive_after = false;
        user_ = [&](Window& w) {
            ctl(w, c.id)->text = c.text;
            command(w, 1);
            alive_after = !w.ended;
            EXPECT_EQ(focus_, ctl_handle(w, c.id));
            command(w, 2);
        };
        EXPECT_EQ(comdlg("ChooseFontW", {cf}), 0u);
        EXPECT_EQ(cderr(), 0u);
        EXPECT_TRUE(alive_after);
        ASSERT_EQ(boxes_.size(), 1u) << c.box;
        EXPECT_EQ(boxes_[0].text, c.box);
        EXPECT_EQ(boxes_[0].caption, "Font");
        EXPECT_EQ(boxes_[0].type, 0x40u);  // MB_OK | MB_ICONINFORMATION ("icon=asterisk")
        EXPECT_EQ(memory_.read_u32(cf + cfl().point_size).value(), 77u);
    }
    // Without CF_LIMITSIZE 200 is fine: "fr size_200 ret=1 pointsize=2000 lf{h=-267}".
    const GuestAddr cf = make_cf(0x49, u"Arial", -16, 400);
    user_ = [&](Window& w) { type(w, 0x472, u"200"); command(w, 1); };
    ASSERT_EQ(comdlg("ChooseFontW", {cf}), 1u);
    EXPECT_EQ(memory_.read_u32(cf + cfl().point_size).value(), 2000u);
    EXPECT_EQ(static_cast<i32>(memory_.read_u32(logfont_).value()), -267);
}

TEST_P(Comdlg32Dialogs, FontHookMessages) {
    const CfAt L = cfl();
    const GuestAddr cf = make_cf(0x14D, u"Arial", -16, 400);
    std::vector<u32> hook_cmds;
    hook_ = [&](u64, u32 msg, u64 wp, u64) -> u64 { if (msg == WM_COMMAND && (wp == 0x402 || wp == 0x40E || wp == 3)) hook_cmds.push_back(static_cast<u32>(wp)); return 0; };
    user_ = [&](Window& w) {
        // GETLOGFONT ("fh getlogfont_init lf{h=-16 wt=400 ... op=3 cp=2 q=1 pf=34 face="Arial"}").
        const GuestAddr lf = alloc(92);
        (void)dlgproc(w, 0x401, 0, lf);
        EXPECT_EQ(static_cast<i32>(memory_.read_u32(lf).value()), -16);
        EXPECT_EQ(narrow(read_w(lf + 28)), "Arial");
        EXPECT_EQ(memory_.read_u8(lf + 24).value(), 3u);
        // SETLOGFONT selects the style only ("fh setlogfont face_text="Arial" style_text="Bold Italic" size_text="12"").
        const GuestAddr in = alloc(92);
        (void)memory_.write_u32(in, static_cast<u32>(-27));
        (void)memory_.write_u32(in + 16, 700);
        (void)memory_.write_u8(in + 20, 1);
        (void)memory_.write_u8(in + 21, 1);
        for (usize i = 0; i < 11; ++i) (void)memory_.write_u16(in + 28 + i * 2, u"Courier New"[i]);
        (void)dlgproc(w, 0x465, 0, in);
        EXPECT_EQ(text(w, 0x470), "Arial");
        EXPECT_EQ(text(w, 0x471), "Bold Italic");
        EXPECT_EQ(text(w, 0x472), "12");
        EXPECT_EQ(ctl(w, 0x411)->check, 0);
        // GETLOGFONT keeps the caller's CF_NO*SEL bits current ("fh size10_5 cf_flags=00200149").
        type(w, 0x472, u"10.5");
        (void)dlgproc(w, 0x401, 0, lf);
        EXPECT_EQ(memory_.read_u32(cf + L.flags).value(), 0x20014Du);
        EXPECT_EQ(static_cast<i32>(memory_.read_u32(lf).value()), -13);
        type(w, 0x472, u"13");
        (void)dlgproc(w, 0x401, 0, lf);
        EXPECT_EQ(memory_.read_u32(cf + L.flags).value(), 0x14Du);
        // SETFLAGS: lParam is the value; answers the previous Flags
        // ("fh setflags_value before=00200149 ret=00200149 cf_flags_now=00a00149").
        w.msg_result = 0;
        (void)dlgproc(w, 0x466, 0, 0x14D | 0x800000);
        EXPECT_EQ(w.msg_result, 0x14Du);
        EXPECT_EQ(memory_.read_u32(cf + L.flags).value(), 0x80014Du);
        // Apply reaches only the hook; Help sends HELPMSGSTRING ("fh apply_help log=HOOKCMD,402,HOOKCMD,40e,HELP,wp=dlg,lp=struct").
        command(w, 0x402);
        EXPECT_FALSE(w.ended);
        command(w, 0x40E);
        ASSERT_FALSE(owner_msgs_.empty());
        EXPECT_EQ(owner_msgs_.back().msg, messages_["commdlg_help"]);
        EXPECT_EQ(owner_msgs_.back().wp, w.hwnd);
        EXPECT_EQ(owner_msgs_.back().lp, cf);
        command(w, 3);  // IDABORT
    };
    EXPECT_EQ(comdlg("ChooseFontW", {cf}), 0u);
    EXPECT_EQ(cderr(), 0xFFFFu);  // "fr apply_help ret=0 cderr=0000ffff"
    EXPECT_EQ(hook_cmds, (std::vector<u32>{0x402, 0x40E, 3}));
}

TEST_P(Comdlg32Dialogs, FontAnsiAndScriptsAndStockTemplate) {
    // "fh getlogfont_ansi bytes=f0ffffff ... bc020000 ... 03020122 417269616c00 cccc..."
    const GuestAddr cf = make_cf(0xC9, u"Arial", -16, 700, 0, false);
    user_ = [&](Window& w) {
        const GuestAddr lf = alloc(100);
        for (u32 i = 0; i < 100; ++i) (void)memory_.write_u8(lf + i, 0xCC);
        (void)dlgproc(w, 0x401, 0, lf);
        EXPECT_EQ(memory_.read_u32(lf).value(), 0xFFFFFFF0u);
        EXPECT_EQ(memory_.read_u32(lf + 16).value(), 700u);
        EXPECT_EQ(read_a(lf + 28), "Arial");
        EXPECT_EQ(memory_.read_u8(lf + 34).value(), 0xCCu);
        // Script samples ("fh sample script="Greek" hex=0041.0061.0042.0062.0391.03b1.0392.03b2.").
        select(w, 0x474, u"Greek");
        EXPECT_EQ(ctl(w, 0x444)->text, u"AaBbΑαΒβ");
        command(w, 1);
    };
    ASSERT_EQ(comdlg("ChooseFontA", {cf}), 1u);
    EXPECT_EQ(read_a(style_), "Bold");  // "fr ansi ... style=Bold face=Arial"
    EXPECT_EQ(read_a(logfont_ + 28), "Arial");
    EXPECT_EQ(memory_.read_u8(logfont_ + 23).value(), 161u);
    // No hook: the Windows 7 template ("dlg font_stock" Segoe UI, "S&how more fonts" 0x638);
    // CF_NOSCRIPTSEL: one disabled "(none)" script, DEFAULT_CHARSET out.
    const GuestAddr cf2 = make_cf(0x804041, u"Courier New", -16, 400);
    user_ = [&](Window& w) {
        EXPECT_EQ(narrow(font_), "Segoe UI");
        EXPECT_NE(ctl(w, 0x638), nullptr);
        EXPECT_EQ(items(w, 0x474), (std::vector<std::string>{"(none)"}));
        EXPECT_FALSE(ctl(w, 0x474)->enabled);
        EXPECT_EQ(ctl(w, 0x474)->cursel, -1);
        command(w, 1);
    };
    ASSERT_EQ(comdlg("ChooseFontW", {cf2}), 1u);
    EXPECT_EQ(memory_.read_u8(logfont_ + 23).value(), 1u);  // "fr noscriptsel ... cs=1"
}

INSTANTIATE_TEST_SUITE_P(Bitness, Comdlg32Dialogs, ::testing::Values(false, true),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

}  // namespace
