// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_com_drag_drop_helper.cpp
/// @brief CLSID_DragDropHelper (IDragSourceHelper2 / IDropTargetHelper /
/// IInitializeWithWindow), x86 and x64. Every expected HRESULT, layout and
/// pixel is read from the Windows 11 captures
/// tests/oracle_data/drag_drop_helper_probe{32,64}.expected
/// (tools/oracle_probe/drag_drop_helper_probe.c), never from Vitreo.
///
/// The guest side (the caller's IDataObject, user32, gdi32, kernel32's
/// Global* on a real GlobalLocalManager) is played by host fakes reached
/// through ComCoreManager's guest-call hook, so the object's calls into the
/// guest are observed exactly as a data object on Windows observes them.

#include "com_test_common.hpp"

#include <winapi/com/ole32/drag_drop_helper.hpp>

#include <map>
#include <sstream>

namespace {

using vitreo::winapi::DragDropHelperInterface;

std::vector<std::string> probe_lines(bool is64) {
    std::ifstream in(std::filesystem::path(VITREO_ORACLE_PROBE_DIR) /
                     (is64 ? "drag_drop_helper_probe64.expected" : "drag_drop_helper_probe32.expected"));
    std::vector<std::string> lines;
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(line);
    }
    return lines;
}

/// The lines of one "label:" section (up to the next unindented line).
std::vector<std::string> section(const std::vector<std::string>& lines, const std::string& label) {
    std::vector<std::string> out;
    bool on = false;
    for (const auto& l : lines) {
        if (l == label + ":") { on = true; continue; }
        if (on && !l.empty() && l[0] != ' ') break;
        if (on) out.push_back(l);
    }
    return out;
}

/// "  hr=0x........" of a section, or "label: hr=0x..." on one line.
u32 hr_of(const std::vector<std::string>& lines, const std::string& label) {
    for (const auto& l : section(lines, label)) {
        if (l.rfind("  hr=0x", 0) == 0) return static_cast<u32>(std::stoul(l.substr(7, 8), nullptr, 16));
    }
    const std::string prefix = label + ": hr=0x";
    for (const auto& l : lines) {
        if (l.rfind(prefix, 0) == 0) return static_cast<u32>(std::stoul(l.substr(prefix.size(), 8), nullptr, 16));
    }
    ADD_FAILURE() << "no hr for " << label;
    return 0xFFFFFFFFu;
}

/// The "px[...]" dump of a section, in stored order.
std::vector<u32> pixels_of(const std::vector<std::string>& lines, const std::string& label) {
    std::vector<u32> out;
    for (const auto& l : section(lines, label)) {
        if (l.rfind("  px[", 0) != 0) continue;
        std::istringstream in(l.substr(l.find(']') + 1));
        for (std::string w; in >> w;) out.push_back(static_cast<u32>(std::stoul(w, nullptr, 16)));
    }
    return out;
}

/// A section's "SetData <format> tymed=a/b ... release=r" lines, in order.
std::vector<std::string> set_data_calls(const std::vector<std::string>& lines, const std::string& label) {
    std::vector<std::string> out;
    for (const auto& l : section(lines, label)) {
        const auto at = l.find(" SetData ");
        if (at == std::string::npos || l.find(" -> forced") != std::string::npos) continue;
        const auto name_start = at + 9;
        const auto name_end = l.find(" tymed=", name_start);
        const auto tymed = l.substr(name_end + 7, l.find(' ', name_end + 7) - name_end - 7);
        const auto rel = l.find("release=");
        out.push_back(l.substr(name_start, name_end - name_start) + " " + tymed + " r" + l.substr(rel + 8, 1));
    }
    return out;
}

/// A section's "GetData <format> tymed=t" lines, in order.
std::vector<std::string> get_data_calls(const std::vector<std::string>& lines, const std::string& label) {
    std::vector<std::string> out;
    for (const auto& l : section(lines, label)) {
        const auto at = l.find(" GetData ");
        if (at == std::string::npos || l.find(" GetData stream") != std::string::npos) continue;
        const auto name_start = at + 9;
        const auto name_end = l.find(" tymed=", name_start);
        const auto tymed = l.substr(name_end + 7, l.find(' ', name_end + 7) - name_end - 7);
        out.push_back(l.substr(name_start, name_end - name_start) + " " + tymed);
    }
    return out;
}

/// "bits DragImageBits size=WxH off=X,Y hbmp_nonzero=N key=0x.. payload=P".
struct BitsHeader { int cx, cy, x, y, hbmp_nonzero; u32 key; u32 payload; };
BitsHeader bits_of(const std::vector<std::string>& lines, const std::string& label) {
    for (const auto& l : section(lines, label)) {
        if (l.rfind("  bits DragImageBits size=", 0) != 0) continue;
        BitsHeader h{};
        unsigned long key = 0;
        std::sscanf(l.c_str(), "  bits DragImageBits size=%dx%d off=%d,%d hbmp_nonzero=%d key=0x%lx payload=%u",
                    &h.cx, &h.cy, &h.x, &h.y, &h.hbmp_nonzero, &key, &h.payload);
        h.key = static_cast<u32>(key);
        return h;
    }
    ADD_FAILURE() << "no bits for " << label;
    return {};
}

/// "stream DragContext ... bytes=<hex>" of a section.
std::string context_of(const std::vector<std::string>& lines, const std::string& label) {
    for (const auto& l : section(lines, label)) {
        const auto at = l.find(" stream DragContext ");
        if (at != std::string::npos) return l.substr(l.find("bytes=") + 6);
    }
    return {};
}

// The probe's source images (drag_drop_helper_probe.c make_dib / make_px /
// make_alpha_ramp), top-down rows.
std::vector<u32> probe_gradient(int w, int h) {
    std::vector<u32> px(static_cast<usize>(w * h));
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            px[static_cast<usize>(y * w + x)] = 0x80000000u | (static_cast<u32>(x * 8) << 16) |
                                                 (static_cast<u32>(y * 8) << 8) | 0x40u;
    return px;
}
std::vector<u32> probe_ramp() {
    std::vector<u32> px(256);
    for (u32 i = 0; i < 256; ++i) px[i] = (i << 24) | (0xFFu << 16) | (((i * 37u) & 0xFF) << 8) | (0xFFu - i);
    return px;
}
std::vector<u32> probe_px(int mode) {
    std::vector<u32> px(256);
    for (u32 i = 0; i < 256; ++i) {
        u32 rgb = ((i * 97u) & 0xFF) << 16 | ((i * 31u + 7) & 0xFF) << 8 | ((i * 53u + 3) & 0xFF);
        if (i % 16 == 0) rgb = 0x00FF00FF;
        if (i % 16 == 1) rgb = 0;
        if (i % 16 == 2) rgb = 0x00FFFFFF;
        u32 a = 0;
        if (mode == 0) a = (i % 5 == 0) ? (i & 0xFF) : 0;
        if (mode == 2) a = 0xFF;
        px[i] = (a << 24) | rgb;
    }
    return px;
}
/// Top-down source -> the stored bottom-up order.
std::vector<u32> flip(const std::vector<u32>& top_down, int w, int h) {
    std::vector<u32> out(top_down.size());
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            out[static_cast<usize>(y * w + x)] = top_down[static_cast<usize>((h - 1 - y) * w + x)];
    return out;
}

constexpr Guid kClsid{0x4657278Au, 0x411Bu, 0x11D2u, {0x83, 0x9A, 0x00, 0xC0, 0x4F, 0xD9, 0x18, 0xD0}};
constexpr Guid kIidUnknown{0, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr Guid kIidDsh{0xDE5BF786u, 0x477Au, 0x11D2u, {0x83, 0x9D, 0x00, 0xC0, 0x4F, 0xD9, 0x18, 0xD0}};
constexpr Guid kIidDsh2{0x83E07D0Du, 0x0C5Fu, 0x4163u, {0xBF, 0x1A, 0x60, 0xB2, 0x74, 0x05, 0x1E, 0x40}};
constexpr Guid kIidDth{0x4657278Bu, 0x411Bu, 0x11D2u, {0x83, 0x9A, 0x00, 0xC0, 0x4F, 0xD9, 0x18, 0xD0}};
constexpr Guid kIidIww{0x3E68D4BDu, 0x7135u, 0x4D10u, {0x80, 0x18, 0x9F, 0xB6, 0xD9, 0xF3, 0x3F, 0xA1}};
constexpr Guid kIidDropTarget{0x00000122u, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr Guid kIidMarshal{0x00000003u, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr Guid kIidDataObject{0x0000010Eu, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};

constexpr u32 kDvEFormatEtc = 0x80040064u;
constexpr u32 kTestHwnd = 0x00010010u;

class DragDropHelperTest : public ::testing::TestWithParam<bool> {
protected:
    static constexpr GuestAddr DATA = 0x00100000;
    static constexpr GuestAddr STACK = 0x00200000;
    static constexpr GuestAddr FAKE_FN = 0x00300000;     // data object methods
    static constexpr GuestAddr DOBJ = 0x00310000;        // fake data objects
    static constexpr GuestAddr DOBJ_VTBL = 0x0031F000;
    static constexpr GuestAddr COM = ComCoreManager::COM_SCRATCH_BASE;

    bool is64() const { return GetParam(); }
    GuestAddr ps() const { return is64() ? 8u : 4u; }

    struct Call { std::string what; std::string format; u32 tymed; u32 release; };
    struct Medium { u32 tymed; std::vector<u8> bytes; GuestAddr stream; };
    struct FakeData {
        u32 refs = 1;
        std::string fail_format;
        std::map<std::string, Medium> stored;
        std::vector<Call> calls;
    };
    struct FakeBitmap { int w, h; std::vector<u32> px; u64 selected_in = 0; };

    void SetUp() override {
        lines_ = probe_lines(is64());
        ASSERT_FALSE(lines_.empty());
        for (auto [base, size] : {std::pair{DATA, 0x10000u}, std::pair{STACK, 0x2000u},
                                  std::pair{FAKE_FN, 0x20000u}}) {
            ASSERT_TRUE(memory_.map_region(base, size, MemoryProtection::ReadWrite).is_ok());
        }
        ASSERT_TRUE(memory_.map_region(COM, ComCoreManager::COM_SCRATCH_SIZE, MemoryProtection::ReadWrite).is_ok());
        if (is64()) cpu_.init_long_mode(); else cpu_.init_protected_mode();
        globals_.set_guest_64bit(is64());
        ASSERT_TRUE(registry_.register_dll("ole32.dll", create_com_core_thunks(mgr_)).is_ok());
        ASSERT_TRUE(registry_.register_dll("kernel32.dll", fake_kernel32()).is_ok());
        ASSERT_TRUE(registry_.register_dll("user32.dll", fake_user32()).is_ok());
        ASSERT_TRUE(registry_.register_dll("gdi32.dll", fake_gdi32()).is_ok());
        mgr_.set_thunk_registry(&registry_);
        mgr_.set_global_local_manager(&globals_);
        for (u32 slot = 0; slot < 12; ++slot) wptr(DOBJ_VTBL + slot * ps(), FAKE_FN + slot * 0x10u);
        mgr_.set_guest_call([this](GuestAddr fn, const u64* args, usize count, bool) -> u64 {
            return guest_call(fn, args, count);
        });
    }

    // ---- guest-call dispatch --------------------------------------------------
    u64 guest_call(GuestAddr fn, const u64* args, usize count) {
        if (fn >= FAKE_FN && fn < FAKE_FN + 12 * 0x10u) {
            return data_object_call((fn - FAKE_FN) / 0x10u, args, count);
        }
        auto handler = registry_.resolve_handler(fn);
        if (handler.is_err()) {
            ADD_FAILURE() << "unexpected guest call 0x" << std::hex << fn;
            return 0;
        }
        return invoke(*handler.value(), args, count);
    }
    /// Run a thunk handler with @p args in a nested frame, restoring the
    /// caller's registers and stack pointer.
    u64 invoke(const HostCall& h, const u64* args, usize count) {
        const auto saved = cpu_.gpr;
        const GuestAddr frame = STACK + 0x1800 - depth_ * 0x100;
        ++depth_;
        cpu_.set_sp(frame);
        u64* regs[4] = {&cpu_.gpr.rcx, &cpu_.gpr.rdx, &cpu_.gpr.r8, &cpu_.gpr.r9};
        for (usize i = 0; i < count; ++i) {
            if (is64()) {
                if (i < 4) *regs[i] = args[i];
                else (void)memory_.write_u64(frame + 0x28 + (i - 4) * 8, args[i]);
            } else {
                (void)memory_.write_u32(frame + 4 + i * 4, static_cast<u32>(args[i]));
            }
        }
        Marshaler m(memory_);
        m.attach_cpu(cpu_);
        h(m);
        const u64 result = is64() ? cpu_.gpr.rax : static_cast<u32>(cpu_.gpr.rax);
        --depth_;
        cpu_.gpr = saved;
        return result;
    }
    /// A method of the object under test (its thunk, as a guest call would).
    u32 method(GuestAddr iface, u32 slot, std::initializer_list<u64> rest) {
        const GuestAddr vtbl = static_cast<GuestAddr>(read_ptr(iface));
        const GuestAddr fn = static_cast<GuestAddr>(read_ptr(vtbl + slot * ps()));
        std::vector<u64> args{iface};
        args.insert(args.end(), rest.begin(), rest.end());
        return static_cast<u32>(guest_call(fn, args.data(), args.size()));
    }

    // ---- fake data objects ----------------------------------------------------
    GuestAddr new_data_object() {
        const GuestAddr at = DOBJ + static_cast<GuestAddr>(data_.size()) * 0x40u;
        wptr(at, DOBJ_VTBL);
        data_[at] = FakeData{};
        return at;
    }
    std::string format_name(u32 cf) {
        for (const auto& [name, id] : atoms_) if (id == cf) return name;
        return "cf" + std::to_string(cf);
    }
    u64 data_object_call(u32 slot, const u64* args, usize count) {
        const GuestAddr self = static_cast<GuestAddr>(args[0]);
        auto it = data_.find(self);
        if (it == data_.end()) { ADD_FAILURE() << "unknown data object"; return 0x80004005u; }
        FakeData& d = it->second;
        if (slot == 1) return ++d.refs;
        if (slot == 2) return --d.refs;
        EXPECT_TRUE(slot == 3 || slot == 7) << "data object slot " << slot;
        const GuestAddr fmt = static_cast<GuestAddr>(args[1]);
        const GuestAddr med = static_cast<GuestAddr>(args[2]);
        const std::string name = format_name(memory_.read_u16(fmt).value_or(0));
        // FORMATETC: ptd NULL, DVASPECT_CONTENT, lindex -1 (every probe row).
        EXPECT_EQ(read_ptr(fmt + ps()), 0u);
        EXPECT_EQ(memory_.read_u32(fmt + 2 * ps()).value_or(0), 1u);
        EXPECT_EQ(memory_.read_u32(fmt + 2 * ps() + 4).value_or(0), 0xFFFFFFFFu);
        const u32 tymed = memory_.read_u32(fmt + 2 * ps() + 8).value_or(0);
        if (slot == 7) {
            EXPECT_EQ(count, 4u);
            const u32 medium_tymed = memory_.read_u32(med).value_or(0);
            EXPECT_EQ(medium_tymed, tymed);
            EXPECT_EQ(read_ptr(med + 2 * ps()), 0u);  // pUnkForRelease
            d.calls.push_back({"SetData", name, tymed, static_cast<u32>(args[3])});
            if (name == d.fail_format) return 0x80004001u;
            const u64 handle = read_ptr(med + ps());
            Medium stored{tymed, {}, 0};
            if (tymed == 1) {
                const u64 p = globals_.global_lock(handle);
                stored.bytes.resize(globals_.global_size(handle));
                (void)memory_.read_bytes(static_cast<GuestAddr>(p), reinterpret_cast<Byte*>(stored.bytes.data()),
                                         stored.bytes.size());
                (void)globals_.global_unlock(handle);
                (void)globals_.global_free(handle);  // fRelease: the receiver owns it
            } else {
                stored.stream = static_cast<GuestAddr>(handle);
                stored.bytes = read_stream(stored.stream);
            }
            d.stored[name] = std::move(stored);
            return 0;
        }
        d.calls.push_back({"GetData", name, tymed, 0});
        auto found = d.stored.find(name);
        if (found == d.stored.end()) return kDvEFormatEtc;
        if (found->second.tymed != tymed) return 0x80040069u;  // DV_E_TYMED
        (void)memory_.write_u32(med, tymed);
        if (tymed == 1) {
            const u64 hg = globals_.global_alloc(2, found->second.bytes.size());
            const u64 p = globals_.global_lock(hg);
            (void)memory_.write_bytes(static_cast<GuestAddr>(p), reinterpret_cast<const Byte*>(found->second.bytes.data()),
                                      found->second.bytes.size());
            (void)globals_.global_unlock(hg);
            wptr(med + ps(), hg);
        } else {
            const u64 a[1] = {found->second.stream};
            (void)vtable_call(found->second.stream, 1, a, 1);  // AddRef
            wptr(med + ps(), found->second.stream);
        }
        wptr(med + 2 * ps(), 0);
        return 0;
    }
    u64 vtable_call(GuestAddr obj, u32 slot, const u64* args, usize count) {
        const GuestAddr vtbl = static_cast<GuestAddr>(read_ptr(obj));
        return guest_call(static_cast<GuestAddr>(read_ptr(vtbl + slot * ps())), args, count);
    }
    /// The whole stream through IStream::Read from position 0 (it is created
    /// at position 0; the probe reads it the same way).
    std::vector<u8> read_stream(GuestAddr stream) {
        const GuestAddr buf = DATA + 0x8000, got = DATA + 0x7FF0;
        const u64 args[4] = {stream, buf, 256, got};
        (void)vtable_call(stream, 3, args, 4);
        std::vector<u8> out(memory_.read_u32(got).value_or(0));
        (void)memory_.read_bytes(buf, reinterpret_cast<Byte*>(out.data()), out.size());
        // Back to 0, as found: Seek(0, STREAM_SEEK_SET) is not needed by the
        // object under test, so recreate the position by reading nothing more.
        return out;
    }

    // ---- fake kernel32 / user32 / gdi32 ----------------------------------------
    static ExportEntry entry(const char* name, std::function<void(Marshaler&)> fn) {
        return ExportEntry{name, 0, std::move(fn), 0};
    }
    DllExports fake_kernel32() {
        DllExports e;
        e.entries.push_back(entry("GlobalAlloc", [this](Marshaler& m) {
            m.set_return(globals_.global_alloc(m.arg32(0), m.arg(1))); }));
        e.entries.push_back(entry("GlobalLock", [this](Marshaler& m) { m.set_return(globals_.global_lock(m.arg_ptr(0))); }));
        e.entries.push_back(entry("GlobalUnlock", [this](Marshaler& m) { m.set_return(globals_.global_unlock(m.arg_ptr(0))); }));
        e.entries.push_back(entry("GlobalFree", [this](Marshaler& m) { m.set_return(globals_.global_free(m.arg_ptr(0))); }));
        return e;
    }
    u32 atom(const std::string& name) {
        auto [it, added] = atoms_.emplace(name, 0xC000u + static_cast<u32>(atoms_.size()));
        return it->second;
    }
    std::string guest_wide(GuestAddr at) {
        std::string s;
        for (usize i = 0; i < 256; ++i) {
            const u16 c = memory_.read_u16(at + i * 2).value_or(0);
            if (c == 0) break;
            s.push_back(static_cast<char>(c));
        }
        return s;
    }
    DllExports fake_user32() {
        DllExports e;
        e.entries.push_back(entry("RegisterClipboardFormatW", [this](Marshaler& m) {
            m.set_return(atom(guest_wide(m.arg_ptr(0)))); }));
        e.entries.push_back(entry("RegisterWindowMessageW", [this](Marshaler& m) {
            m.set_return(atom(guest_wide(m.arg_ptr(0)))); }));
        e.entries.push_back(entry("IsWindow", [](Marshaler& m) { m.set_return(m.arg_ptr(0) == kTestHwnd ? 1 : 0); }));
        e.entries.push_back(entry("SendMessageW", [this](Marshaler& m) {
            const u64 hwnd = m.arg_ptr(0);
            const u32 msg = m.arg32(1);
            const u64 wparam = m.arg(2);
            const GuestAddr shdi = m.arg_ptr(3);
            if (hwnd != kTestHwnd) { m.set_return(0); return; }
            EXPECT_EQ(msg, atom("ShellGetDragImage"));
            EXPECT_EQ(wparam, 0u);
            ++messages_;
            // "wnd DI_GETDRAGIMAGE ... in: size=0x0 off=0,0 hbmp_nonzero=0 key=0x0"
            for (GuestAddr i = 0; i < 16 + 2 * ps(); i += 4) EXPECT_EQ(memory_.read_u32(shdi + i).value_or(1), 0u);
            if (window_answer_ == 1 || window_answer_ == 3) {
                // The probe's window: 8x4 make_dib bitmap, offset 1,2, CLR_NONE.
                (void)memory_.write_u32(shdi, 8);
                (void)memory_.write_u32(shdi + 4, 4);
                (void)memory_.write_u32(shdi + 8, 1);
                (void)memory_.write_u32(shdi + 12, 2);
                wptr(shdi + 16, window_bitmap_);
                (void)memory_.write_u32(shdi + 16 + ps(), 0xFFFFFFFFu);
            }
            m.set_return(window_answer_ == 1 || window_answer_ == 2 ? 1 : 0);
        }));
        return e;
    }
    DllExports fake_gdi32() {
        DllExports e;
        e.entries.push_back(entry("CreateCompatibleDC", [this](Marshaler& m) {
            m.set_return(next_dc_++); dc_selected_[next_dc_ - 1] = 0; }));
        e.entries.push_back(entry("SelectObject", [this](Marshaler& m) {
            const u64 dc = m.arg_ptr(0), obj = m.arg_ptr(1);
            auto dc_it = dc_selected_.find(dc);
            if (dc_it == dc_selected_.end()) { m.set_return(0); return; }
            if (obj == kStockBitmap) {
                if (auto b = bitmaps_.find(dc_it->second); b != bitmaps_.end()) b->second.selected_in = 0;
                dc_it->second = 0;
                m.set_return(kStockBitmap);
                return;
            }
            auto b = bitmaps_.find(obj);
            if (b == bitmaps_.end() || (b->second.selected_in != 0 && b->second.selected_in != dc)) {
                m.set_return(0);
                return;
            }
            const u64 old = dc_it->second;
            if (auto ob = bitmaps_.find(old); ob != bitmaps_.end()) ob->second.selected_in = 0;
            b->second.selected_in = dc;
            dc_it->second = obj;
            m.set_return(old == 0 ? kStockBitmap : old);
        }));
        e.entries.push_back(entry("CreateDIBSection", [this](Marshaler& m) {
            const GuestAddr info = m.arg_ptr(1);
            const GuestAddr bits_out = m.arg_ptr(3);
            EXPECT_EQ(memory_.read_u32(info).value_or(0), 40u);
            const int w = static_cast<int>(memory_.read_u32(info + 4).value_or(0));
            const int h = static_cast<int>(memory_.read_u32(info + 8).value_or(0));
            EXPECT_GT(h, 0) << "bottom-up DIB";
            EXPECT_EQ(memory_.read_u16(info + 14).value_or(0), 32u);
            const GuestAddr bits = task_memory_.allocate(static_cast<u64>(w) * h * 4 + 4);
            std::vector<u8> zero(static_cast<usize>(w) * h * 4, 0);
            (void)memory_.write_bytes(bits, reinterpret_cast<const Byte*>(zero.data()), zero.size());
            const u64 handle = next_bitmap_++;
            bitmaps_[handle] = FakeBitmap{w, h, {}, 0};
            dib_bits_[handle] = bits;
            wptr(bits_out, bits);
            m.set_return(handle);
        }));
        e.entries.push_back(entry("BitBlt", [this](Marshaler& m) {
            const u64 dst_dc = m.arg_ptr(0);
            const int cx = static_cast<int>(m.arg32(3)), cy = static_cast<int>(m.arg32(4));
            const u64 src_dc = m.arg_ptr(5);
            EXPECT_EQ(m.arg32(8), 0x00CC0020u);
            const u64 dst = dc_selected_[dst_dc], src = dc_selected_[src_dc];
            const FakeBitmap& s = bitmaps_[src];
            const GuestAddr bits = dib_bits_[dst];
            for (int y = 0; y < cy; ++y)
                for (int x = 0; x < cx; ++x)
                    if (x < s.w && y < s.h)
                        (void)memory_.write_u32(bits + static_cast<GuestAddr>(((cy - 1 - y) * cx + x) * 4),
                                                s.px[static_cast<usize>(y * s.w + x)]);
            m.set_return(1);
        }));
        e.entries.push_back(entry("GdiFlush", [](Marshaler& m) { m.set_return(1); }));
        e.entries.push_back(entry("DeleteDC", [this](Marshaler& m) { dc_selected_.erase(m.arg_ptr(0)); m.set_return(1); }));
        e.entries.push_back(entry("DeleteObject", [this](Marshaler& m) {
            ++deleted_[m.arg_ptr(0)];
            m.set_return(1); }));
        return e;
    }
    u64 bitmap(int w, int h, std::vector<u32> top_down) {
        const u64 handle = next_bitmap_++;
        bitmaps_[handle] = FakeBitmap{w, h, std::move(top_down), 0};
        return handle;
    }

    // ---- helpers ---------------------------------------------------------------
    void wptr(GuestAddr at, u64 v) {
        if (is64()) (void)memory_.write_u64(at, v); else (void)memory_.write_u32(at, static_cast<u32>(v));
    }
    u64 read_ptr(GuestAddr at) {
        return is64() ? memory_.read_u64(at).value_or(0) : memory_.read_u32(at).value_or(0);
    }
    GuestAddr guid_at(GuestAddr at, const Guid& g) {
        (void)memory_.write_bytes(at, reinterpret_cast<const Byte*>(&g), 16);
        return at;
    }
    u32 create(const Guid& iid, GuestAddr& out, GuestAddr outer = 0) {
        wptr(DATA + 0x40, 0x5A5A);
        Marshaler m(memory_);
        m.attach_cpu(cpu_);
        bool claimed = false;
        const u32 hr = vitreo::winapi::drag_drop_helper_co_create_instance(mgr_, m, kClsid, iid, outer,
                                                                           DATA + 0x40, claimed);
        EXPECT_TRUE(claimed);
        out = static_cast<GuestAddr>(read_ptr(DATA + 0x40));
        return hr;
    }
    GuestAddr qi(GuestAddr obj, const Guid& iid, u32& hr) {
        wptr(DATA + 0x60, 0x5A5A);
        hr = method(obj, 0, {guid_at(DATA + 0x80, iid), DATA + 0x60});
        return static_cast<GuestAddr>(read_ptr(DATA + 0x60));
    }
    /// SHDRAGIMAGE in caller layout.
    GuestAddr shdi(int cx, int cy, int x, int y, u64 hbmp, u32 key) {
        const GuestAddr at = DATA + 0x200;
        (void)memory_.write_u32(at, static_cast<u32>(cx));
        (void)memory_.write_u32(at + 4, static_cast<u32>(cy));
        (void)memory_.write_u32(at + 8, static_cast<u32>(x));
        (void)memory_.write_u32(at + 12, static_cast<u32>(y));
        wptr(at + 16, hbmp);
        (void)memory_.write_u32(at + 16 + ps(), key);
        return at;
    }
    std::vector<std::string> set_calls(GuestAddr d) {
        std::vector<std::string> out;
        for (const auto& c : data_[d].calls)
            if (c.what == "SetData")
                out.push_back(c.format + " 0x" + std::to_string(c.tymed) + "/0x" + std::to_string(c.tymed) +
                              " r" + std::to_string(c.release));
        return out;
    }
    std::vector<std::string> get_calls(GuestAddr d) {
        std::vector<std::string> out;
        for (const auto& c : data_[d].calls)
            if (c.what == "GetData") out.push_back(c.format + " 0x" + std::to_string(c.tymed));
        return out;
    }
    std::vector<u32> stored_pixels(GuestAddr d) {
        const auto& b = data_[d].stored["DragImageBits"].bytes;
        std::vector<u32> px((b.size() - 24) / 4);
        if (!px.empty()) std::memcpy(px.data(), b.data() + 24, px.size() * 4);
        return px;
    }
    u32 header(GuestAddr d, int index) {
        const auto& b = data_[d].stored["DragImageBits"].bytes;
        u32 v = 0;
        std::memcpy(&v, b.data() + index * 4, 4);
        return v;
    }
    std::string context_hex(GuestAddr d) {
        std::string s;
        char buf[3];
        for (u8 c : data_[d].stored["DragContext"].bytes) { std::snprintf(buf, sizeof buf, "%02x", c); s += buf; }
        return s;
    }
    void expect_header(GuestAddr d, const std::string& label) {
        const BitsHeader w = bits_of(lines_, label);
        EXPECT_EQ(static_cast<int>(header(d, 0)), w.cx) << label;
        EXPECT_EQ(static_cast<int>(header(d, 1)), w.cy) << label;
        EXPECT_EQ(static_cast<int>(header(d, 2)), w.x) << label;
        EXPECT_EQ(static_cast<int>(header(d, 3)), w.y) << label;
        EXPECT_EQ(header(d, 4) != 0 ? 1 : 0, w.hbmp_nonzero) << label;
        EXPECT_EQ(header(d, 5), w.key) << label;
        EXPECT_EQ(data_[d].stored["DragImageBits"].bytes.size() - 24, w.payload) << label;
    }

    static constexpr u64 kStockBitmap = 0x0188000Fu;

    std::vector<std::string> lines_;
    GuestMemory memory_;
    HandleTable handles_;
    VirtualMemoryManager vmm_{memory_};
    HeapManager heap_manager_{vmm_, memory_, handles_};
    GlobalLocalManager globals_{heap_manager_};
    ComTaskMemoryManager task_memory_{heap_manager_};
    cpu::CpuState cpu_;
    ComCoreManager mgr_{task_memory_};
    ThunkRegistry registry_{is64() ? 0x7FFB00000000ull : 0x70000000ull};
    std::map<GuestAddr, FakeData> data_;
    std::map<std::string, u32> atoms_;
    std::map<u64, FakeBitmap> bitmaps_;
    std::map<u64, GuestAddr> dib_bits_;
    std::map<u64, u64> dc_selected_;
    std::map<u64, int> deleted_;
    u64 next_dc_ = 0x01010001u;
    u64 next_bitmap_ = 0x05050001u;
    int window_answer_ = 0;  // 1 fill+TRUE, 2 TRUE only, 3 fill+FALSE
    u64 window_bitmap_ = 0;
    int messages_ = 0;
    GuestAddr depth_ = 0;
};

INSTANTIATE_TEST_SUITE_P(Bitness, DragDropHelperTest, ::testing::Values(false, true),
                         [](const ::testing::TestParamInfo<bool>& info) {
                             return info.param ? "x64" : "x86";
                         });

// drag_image_pixel against every measured pixel table (ifb_alpha_ramp,
// px_*, ifb_dib32, ifw_answer).
TEST_P(DragDropHelperTest, PixelTransformMatchesEveryMeasuredTable) {
    struct Case { const char* label; std::vector<u32> src; int w, h; u32 key; };
    const Case cases[] = {
        {"ifb_alpha_ramp", probe_ramp(), 16, 16, 0xFFFFFFFFu},
        {"px_alpha_mixed", probe_px(0), 16, 16, 0xFFFFFFFFu},
        {"px_alpha_all_zero", probe_px(1), 16, 16, 0xFFFFFFFFu},
        {"px_alpha_all_zero_key", probe_px(1), 16, 16, 0x00FF00FFu},
        {"px_alpha_mixed_key", probe_px(0), 16, 16, 0x00FF00FFu},
        {"px_alpha_all_ff", probe_px(2), 16, 16, 0xFFFFFFFFu},
        {"px_alpha_all_ff_key", probe_px(2), 16, 16, 0x00FF00FFu},
        {"ifb_dib32", probe_gradient(32, 16), 32, 16, 0xFFFFFFFFu},
        {"ifw_answer", probe_gradient(8, 4), 8, 4, 0xFFFFFFFFu},
    };
    for (const auto& c : cases) {
        const std::vector<u32> windows = pixels_of(lines_, c.label);
        const std::vector<u32> src = flip(c.src, c.w, c.h);
        ASSERT_EQ(windows.size(), src.size()) << c.label;
        for (usize i = 0; i < src.size(); ++i) {
            ASSERT_EQ(vitreo::winapi::drag_image_pixel(src[i], c.key), windows[i])
                << c.label << " pixel " << i << " src 0x" << std::hex << src[i];
        }
    }
    // px_key_byte_order: the key is a COLORREF (0x00BBGGRR).
    EXPECT_EQ(vitreo::winapi::drag_image_pixel(0xFF123456u, 0x00563412u), 0u);
    EXPECT_NE(vitreo::winapi::drag_image_pixel(0xFF563412u, 0x00563412u), 0u);
    EXPECT_NE(std::string(section(lines_, "px_key_byte_order").back()).find(" 0=bf41270e"), std::string::npos);
    EXPECT_EQ(vitreo::winapi::drag_image_pixel(0xFF563412u, 0x00563412u), 0xBF41270Eu);
}

// create_* and qi * rows.
TEST_P(DragDropHelperTest, ActivationAndQueryInterface) {
    GuestAddr obj = 0;
    EXPECT_EQ(create(kIidUnknown, obj, DATA + 0x500), hr_of(lines_, "create_aggregated_iunknown"));
    EXPECT_EQ(create(kIidDsh, obj, DATA + 0x500), hr_of(lines_, "create_aggregated_dsh"));
    EXPECT_EQ(create(kIidDropTarget, obj), hr_of(lines_, "create_idroptarget"));
    ASSERT_EQ(create(kIidUnknown, obj), hr_of(lines_, "create"));
    ASSERT_NE(obj, 0u);

    struct Row { const char* name; Guid iid; char id; };
    const Row rows[] = {
        {"IUnknown", kIidUnknown, 'A'}, {"IDragSourceHelper", kIidDsh, 'A'}, {"IDragSourceHelper2", kIidDsh2, 'A'},
        {"IDropTargetHelper", kIidDth, 'B'}, {"IInitializeWithWindow", kIidIww, 'C'},
        {"IMarshal", kIidMarshal, 0}, {"IDropTarget", kIidDropTarget, 0}, {"IDataObject", kIidDataObject, 0},
    };
    GuestAddr ids[3] = {obj, 0, 0};
    for (const auto& r : rows) {
        u32 hr = 0;
        const GuestAddr got = qi(obj, r.iid, hr);
        EXPECT_EQ(hr, hr_of(lines_, std::string("qi ") + r.name)) << r.name;
        if (r.id == 0) { EXPECT_EQ(got, 0u) << r.name; continue; }
        GuestAddr& want = ids[r.id - 'A'];
        if (want == 0) want = got;
        EXPECT_EQ(got, want) << r.name;
        // unk_back=A from every interface.
        u32 back_hr = 0;
        EXPECT_EQ(qi(got, kIidUnknown, back_hr), obj) << r.name;
        (void)method(got, 2, {});
        (void)method(got, 2, {});
    }
    EXPECT_NE(ids[1], ids[0]);
    EXPECT_NE(ids[2], ids[1]);
    EXPECT_EQ(method(obj, 0, {guid_at(DATA + 0x80, kIidUnknown), 0}), hr_of(lines_, "qi_null_ppv"));
    EXPECT_EQ(method(obj, 1, {}), 2u);  // refs: addref=2 release=1
    EXPECT_EQ(method(obj, 2, {}), 1u);
    EXPECT_EQ(method(obj, 2, {}), 0u);
}

// ifb_*: argument checks, the stored formats and layout, HBITMAP ownership.
TEST_P(DragDropHelperTest, InitializeFromBitmap) {
    GuestAddr obj = 0;
    ASSERT_EQ(create(kIidDsh, obj), 0u);
    const GuestAddr d0 = new_data_object();
    EXPECT_EQ(method(obj, 3, {0, d0}), hr_of(lines_, "ifb_null_shdi"));
    const u64 gradient = bitmap(32, 16, probe_gradient(32, 16));
    EXPECT_EQ(method(obj, 3, {shdi(32, 16, 3, 4, gradient, 0xFFFFFFFFu), 0}), hr_of(lines_, "ifb_null_dobj"));
    EXPECT_EQ(method(obj, 3, {0, 0}), hr_of(lines_, "ifb_null_both"));
    EXPECT_TRUE(data_[d0].calls.empty());
    EXPECT_EQ(method(obj, 3, {shdi(0, 0, 3, 4, gradient, 0xFFFFFFFFu), d0}), hr_of(lines_, "ifb_zero_size"));
    EXPECT_EQ(method(obj, 3, {shdi(-4, 4, 0, 0, gradient, 0xFFFFFFFFu), d0}), hr_of(lines_, "ifb_negative_size"));
    EXPECT_TRUE(data_[d0].calls.empty());

    // ifb_dib32: formats, header, pixels, context; the bitmap is not deleted.
    const GuestAddr d = new_data_object();
    EXPECT_EQ(method(obj, 3, {shdi(32, 16, 3, 4, gradient, 0xFFFFFFFFu), d}), hr_of(lines_, "ifb_dib32"));
    ASSERT_EQ(set_data_calls(lines_, "ifb_dib32"),
              (std::vector<std::string>{"DragImageBits 0x1/0x1 r1", "DragContext 0x4/0x4 r1"}));
    EXPECT_EQ(set_calls(d), set_data_calls(lines_, "ifb_dib32"));
    ASSERT_EQ(pixels_of(lines_, "ifb_dib32").size(), 512u);
    expect_header(d, "ifb_dib32");
    EXPECT_EQ(header(d, 4), static_cast<u32>(gradient));
    EXPECT_EQ(stored_pixels(d), pixels_of(lines_, "ifb_dib32"));
    EXPECT_EQ(context_hex(d), context_of(lines_, "ifb_dib32"));
    EXPECT_EQ(deleted_.count(gradient), 0u);
    EXPECT_EQ(bitmaps_[gradient].selected_in, 0u);
    EXPECT_EQ(data_[d].refs, 1u);  // d_bitmap refs=1

    // ifb_null_hbmp: success, zero pixels, context {0,0,0,0}.
    const GuestAddr dn = new_data_object();
    EXPECT_EQ(method(obj, 3, {shdi(32, 16, 3, 4, 0, 0xFFFFFFFFu), dn}), hr_of(lines_, "ifb_null_hbmp"));
    EXPECT_EQ(context_hex(dn), context_of(lines_, "ifb_null_hbmp"));
    for (u32 px : stored_pixels(dn)) ASSERT_EQ(px, 0u);
    // ifb_bogus_hbmp and ifb_selected_bitmap: not selectable -> zero pixels.
    const GuestAddr db = new_data_object();
    EXPECT_EQ(method(obj, 3, {shdi(32, 16, 3, 4, 0x0BAD0BADu, 0xFFFFFFFFu), db}), hr_of(lines_, "ifb_bogus_hbmp"));
    EXPECT_EQ(context_hex(db), context_of(lines_, "ifb_bogus_hbmp"));
    for (u32 px : stored_pixels(db)) ASSERT_EQ(px, 0u);
    const u64 selected = bitmap(4, 2, probe_gradient(4, 2));
    bitmaps_[selected].selected_in = 0x0DC0DC0Du;
    const GuestAddr ds = new_data_object();
    EXPECT_EQ(method(obj, 3, {shdi(4, 2, 0, 0, selected, 0xFFFFFFFFu), ds}), hr_of(lines_, "ifb_selected_bitmap"));
    EXPECT_EQ(stored_pixels(ds), pixels_of(lines_, "ifb_selected_bitmap"));

    // ifb_size_smaller_than_bitmap / ifb_size_larger_than_bitmap: top-left.
    const GuestAddr d8 = new_data_object();
    EXPECT_EQ(method(obj, 3, {shdi(8, 4, 0, 0, bitmap(16, 16, probe_ramp()), 0xFFFFFFFFu), d8}),
              hr_of(lines_, "ifb_size_smaller_than_bitmap"));
    EXPECT_EQ(stored_pixels(d8), pixels_of(lines_, "ifb_size_smaller_than_bitmap"));
    const GuestAddr d20 = new_data_object();
    EXPECT_EQ(method(obj, 3, {shdi(20, 18, 0, 0, bitmap(16, 16, probe_ramp()), 0xFFFFFFFFu), d20}),
              hr_of(lines_, "ifb_size_larger_than_bitmap"));
    EXPECT_EQ(stored_pixels(d20), pixels_of(lines_, "ifb_size_larger_than_bitmap"));
    const GuestAddr dk = new_data_object();
    EXPECT_EQ(method(obj, 3, {shdi(32, 16, 3, 4, gradient, 0x00FF00FFu), dk}), hr_of(lines_, "ifb_colorkey"));
    expect_header(dk, "ifb_colorkey");
    const GuestAddr doff = new_data_object();
    EXPECT_EQ(method(obj, 3, {shdi(16, 16, -5, 40, bitmap(16, 16, probe_ramp()), 0xFFFFFFFFu), doff}),
              hr_of(lines_, "ifb_offset_outside"));
    expect_header(doff, "ifb_offset_outside");

    // SetData failures: the first failing HRESULT, nothing after it.
    const GuestAddr f1 = new_data_object();
    data_[f1].fail_format = "DragImageBits";
    EXPECT_EQ(method(obj, 3, {shdi(32, 16, 3, 4, gradient, 0xFFFFFFFFu), f1}), hr_of(lines_, "ifb_setdata_fails"));
    EXPECT_EQ(set_calls(f1), set_data_calls(lines_, "ifb_setdata_fails"));
    const GuestAddr f2 = new_data_object();
    data_[f2].fail_format = "DragContext";
    EXPECT_EQ(method(obj, 3, {shdi(4, 2, 0, 0, bitmap(4, 2, probe_gradient(4, 2)), 0xFFFFFFFFu), f2}),
              hr_of(lines_, "ifb_context_setdata_fails"));
    EXPECT_EQ(set_calls(f2), set_data_calls(lines_, "ifb_context_setdata_fails"));
}

// setflags_* / ifb_after_setflags* / ifb_fresh_object / ifb_flags_setdata_fails.
TEST_P(DragDropHelperTest, SetFlagsAddsDragSourceHelperFlags) {
    GuestAddr obj = 0;
    ASSERT_EQ(create(kIidDsh2, obj), 0u);
    const u64 bmp = bitmap(32, 16, probe_gradient(32, 16));
    EXPECT_EQ(method(obj, 5, {0}), hr_of(lines_, "setflags_0"));
    EXPECT_EQ(method(obj, 5, {0xFFFFFFFFu}), hr_of(lines_, "setflags_ffff"));
    EXPECT_EQ(method(obj, 5, {1}), hr_of(lines_, "setflags_1"));
    const GuestAddr d1 = new_data_object();
    EXPECT_EQ(method(obj, 3, {shdi(32, 16, 3, 4, bmp, 0xFFFFFFFFu), d1}), hr_of(lines_, "ifb_after_setflags1"));
    EXPECT_EQ(set_calls(d1), set_data_calls(lines_, "ifb_after_setflags1"));
    EXPECT_EQ(data_[d1].stored["DragSourceHelperFlags"].bytes, (std::vector<u8>{1, 0, 0, 0}));
    GuestAddr fresh = 0;
    ASSERT_EQ(create(kIidDsh, fresh), 0u);
    const GuestAddr d2 = new_data_object();
    EXPECT_EQ(method(fresh, 3, {shdi(32, 16, 3, 4, bmp, 0xFFFFFFFFu), d2}), hr_of(lines_, "ifb_fresh_object"));
    EXPECT_EQ(set_calls(d2), set_data_calls(lines_, "ifb_fresh_object"));
    EXPECT_EQ(method(obj, 5, {2}), hr_of(lines_, "setflags_2_again"));
    const GuestAddr d3 = new_data_object();
    EXPECT_EQ(method(obj, 3, {shdi(32, 16, 3, 4, bmp, 0xFFFFFFFFu), d3}), hr_of(lines_, "ifb_after_setflags2"));
    EXPECT_EQ(data_[d3].stored["DragSourceHelperFlags"].bytes, (std::vector<u8>{2, 0, 0, 0}));
    EXPECT_EQ(method(obj, 5, {0}), 0u);
    const GuestAddr d4 = new_data_object();
    EXPECT_EQ(method(obj, 3, {shdi(32, 16, 3, 4, bmp, 0xFFFFFFFFu), d4}), hr_of(lines_, "ifb_after_setflags0"));
    EXPECT_EQ(set_calls(d4), set_data_calls(lines_, "ifb_after_setflags0"));
    EXPECT_EQ(method(obj, 5, {1}), 0u);
    const GuestAddr f = new_data_object();
    data_[f].fail_format = "DragSourceHelperFlags";
    EXPECT_EQ(method(obj, 3, {shdi(4, 2, 0, 0, bitmap(4, 2, probe_gradient(4, 2)), 0xFFFFFFFFu), f}),
              hr_of(lines_, "ifb_flags_setdata_fails"));
    EXPECT_EQ(set_calls(f), set_data_calls(lines_, "ifb_flags_setdata_fails"));
}

// ifw_*: DI_GETDRAGIMAGE, the default image, argument checks.
TEST_P(DragDropHelperTest, InitializeFromWindow) {
    GuestAddr obj = 0;
    ASSERT_EQ(create(kIidDsh, obj), 0u);
    const GuestAddr pt = DATA + 0x300;
    (void)memory_.write_u32(pt, 5);
    (void)memory_.write_u32(pt + 4, 6);
    window_bitmap_ = bitmap(8, 4, probe_gradient(8, 4));

    window_answer_ = 1;
    const GuestAddr d1 = new_data_object();
    EXPECT_EQ(method(obj, 4, {kTestHwnd, pt, d1}), hr_of(lines_, "ifw_answer"));
    EXPECT_EQ(messages_, 1);
    EXPECT_EQ(set_calls(d1), set_data_calls(lines_, "ifw_answer"));
    expect_header(d1, "ifw_answer");
    EXPECT_EQ(stored_pixels(d1), pixels_of(lines_, "ifw_answer"));
    EXPECT_EQ(deleted_.count(window_bitmap_), 0u);  // window_bitmap object_type=7
    const GuestAddr d2 = new_data_object();
    EXPECT_EQ(method(obj, 4, {kTestHwnd, 0, d2}), hr_of(lines_, "ifw_answer_null_pt"));
    expect_header(d2, "ifw_answer_null_pt");

    window_answer_ = 0;
    const GuestAddr d3 = new_data_object();
    EXPECT_EQ(method(obj, 4, {kTestHwnd, pt, d3}), hr_of(lines_, "ifw_no_answer"));
    ASSERT_EQ(set_data_calls(lines_, "ifw_no_answer").size(), 3u);
    EXPECT_EQ(set_calls(d3), set_data_calls(lines_, "ifw_no_answer"));
    EXPECT_EQ(data_[d3].stored["UsingDefaultDragImage"].bytes, (std::vector<u8>{1, 0, 0, 0}));
    expect_header(d3, "ifw_no_answer");
    EXPECT_EQ(context_hex(d3), context_of(lines_, "ifw_no_answer"));
    for (u32 px : stored_pixels(d3)) ASSERT_EQ(px, 0u);

    window_answer_ = 2;
    const GuestAddr d4 = new_data_object();
    EXPECT_EQ(method(obj, 4, {kTestHwnd, pt, d4}), hr_of(lines_, "ifw_true_without_image"));
    EXPECT_EQ(set_calls(d4), set_data_calls(lines_, "ifw_true_without_image"));
    expect_header(d4, "ifw_true_without_image");

    window_answer_ = 3;
    const GuestAddr d5 = new_data_object();
    EXPECT_EQ(method(obj, 4, {kTestHwnd, pt, d5}), hr_of(lines_, "ifw_false_with_image"));
    EXPECT_EQ(set_calls(d5), set_data_calls(lines_, "ifw_false_with_image"));
    expect_header(d5, "ifw_false_with_image");
    EXPECT_EQ(context_hex(d5), context_of(lines_, "ifw_false_with_image"));
    {
        // nonzero_px: the window bitmap at the 96x96 canvas' top-left.
        const std::vector<u32> px = stored_pixels(d5);
        std::string got = "  nonzero_px:";
        char buf[32];
        for (usize i = 0; i < px.size(); ++i)
            if (px[i]) { std::snprintf(buf, sizeof buf, " %zu=%08x", i, px[i]); got += buf; }
        bool found = false;
        for (const auto& l : section(lines_, "ifw_false_with_image")) found |= l == got;
        EXPECT_TRUE(found) << got;
    }

    window_answer_ = 0;
    const int before = messages_;
    const GuestAddr d6 = new_data_object();
    EXPECT_EQ(method(obj, 4, {0, pt, d6}), hr_of(lines_, "ifw_null_hwnd"));
    EXPECT_EQ(set_calls(d6), set_data_calls(lines_, "ifw_null_hwnd"));
    expect_header(d6, "ifw_no_answer");  // same image: 96x96 at 48,89
    EXPECT_EQ(method(obj, 4, {kTestHwnd, pt, 0}), hr_of(lines_, "ifw_null_dobj"));
    EXPECT_EQ(method(obj, 4, {0, 0, 0}), hr_of(lines_, "ifw_null_all"));
    EXPECT_EQ(messages_, before);  // seen=0
    const GuestAddr d7 = new_data_object();
    EXPECT_EQ(method(obj, 4, {0x1234, pt, d7}), hr_of(lines_, "ifw_bogus_hwnd"));
    EXPECT_EQ(set_calls(d7), set_data_calls(lines_, "ifw_bogus_hwnd"));
    EXPECT_EQ(data_[d7].stored["DragImageBits"].bytes.size(), 24u);  // size=24 head=0...ffffffff
    EXPECT_EQ(header(d7, 0), 0u);
    EXPECT_EQ(header(d7, 5), 0xFFFFFFFFu);
    const GuestAddr d8 = new_data_object();
    data_[d8].fail_format = "UsingDefaultDragImage";
    EXPECT_EQ(method(obj, 4, {0, 0, d8}), hr_of(lines_, "ifw_default_setdata_fails"));
    EXPECT_EQ(set_calls(d8), set_data_calls(lines_, "ifw_default_setdata_fails"));
}

// dth_* / cache_* / ctx_only_*: what the target side reads and writes.
TEST_P(DragDropHelperTest, DropTargetHelperDataObjectProtocol) {
    GuestAddr obj = 0;
    ASSERT_EQ(create(kIidUnknown, obj), 0u);
    u32 hr = 0;
    const GuestAddr dth = qi(obj, kIidDth, hr);
    ASSERT_EQ(hr, 0u);
    const GuestAddr pt = DATA + 0x300;
    (void)memory_.write_u32(pt, 10);
    (void)memory_.write_u32(pt + 4, 20);

    // Not entered: every call succeeds and touches nothing.
    const GuestAddr e = new_data_object();
    EXPECT_EQ(method(dth, 4, {}), hr_of(lines_, "dth_leave_first"));
    EXPECT_EQ(method(dth, 5, {pt, 1}), hr_of(lines_, "dth_over_first"));
    EXPECT_EQ(method(dth, 7, {1}), hr_of(lines_, "dth_show_first"));
    EXPECT_EQ(method(dth, 6, {e, pt, 1}), hr_of(lines_, "dth_drop_first"));
    EXPECT_TRUE(data_[e].calls.empty());

    // dth_enter_empty: the reads, then DragContext's DV_E_FORMATETC; entered.
    EXPECT_EQ(method(dth, 3, {kTestHwnd, e, pt, 1}), hr_of(lines_, "dth_enter_empty"));
    ASSERT_EQ(get_data_calls(lines_, "dth_enter_empty").size(), 9u);
    EXPECT_EQ(get_calls(e), get_data_calls(lines_, "dth_enter_empty"));
    EXPECT_EQ(data_[e].refs, 2u);  // d_empty refs=2
    data_[e].calls.clear();
    EXPECT_EQ(method(dth, 4, {}), hr_of(lines_, "dth_leave_empty"));
    EXPECT_EQ(set_calls(e), set_data_calls(lines_, "dth_leave_empty"));
    EXPECT_EQ(data_[e].stored["IsShowingLayered"].bytes, (std::vector<u8>{0, 0, 0, 0}));
    EXPECT_EQ(data_[e].refs, 1u);
    data_[e].calls.clear();

    EXPECT_EQ(method(dth, 3, {kTestHwnd, e, 0, 1}), hr_of(lines_, "dth_enter_null_pt"));
    EXPECT_EQ(method(dth, 3, {kTestHwnd, 0, 0, 1}), hr_of(lines_, "dth_enter_null_both"));
    EXPECT_TRUE(data_[e].calls.empty());
    EXPECT_EQ(method(dth, 3, {kTestHwnd, 0, pt, 1}), hr_of(lines_, "dth_enter_null_dobj"));
    EXPECT_EQ(method(dth, 4, {}), hr_of(lines_, "dth_leave_2"));

    // Drop releases the ENTERED object whatever its own arguments are.
    EXPECT_EQ(method(dth, 3, {kTestHwnd, e, pt, 1}), hr_of(lines_, "dth_enter_for_drop_null_dobj"));
    data_[e].calls.clear();
    EXPECT_EQ(method(dth, 5, {pt, 1}), hr_of(lines_, "dth_over_after_failed_enter"));
    EXPECT_EQ(get_calls(e), get_data_calls(lines_, "dth_over_after_failed_enter"));
    data_[e].calls.clear();
    EXPECT_EQ(method(dth, 6, {0, pt, 1}), hr_of(lines_, "dth_drop_entered_null_dobj"));
    EXPECT_EQ(set_calls(e), set_data_calls(lines_, "dth_drop_entered_null_dobj"));
    EXPECT_EQ(data_[e].refs, 1u);
    EXPECT_EQ(method(dth, 3, {kTestHwnd, e, pt, 1}), hr_of(lines_, "dth_enter_for_drop_other_dobj"));
    const GuestAddr other = new_data_object();
    data_[e].calls.clear();
    EXPECT_EQ(method(dth, 6, {other, pt, 1}), hr_of(lines_, "dth_drop_other_dobj"));
    EXPECT_EQ(set_calls(e), set_data_calls(lines_, "dth_drop_other_dobj"));
    EXPECT_TRUE(data_[other].calls.empty());
    EXPECT_EQ(data_[e].refs, 1u);

    // cache_*: a context this process stored is taken by the first DragEnter
    // without reading it back; the next DragEnter reads it; nesting is a no-op.
    const GuestAddr dsh = obj;
    const GuestAddr c = new_data_object();
    ASSERT_EQ(method(dsh, 3, {shdi(4, 2, 0, 0, bitmap(4, 2, probe_gradient(4, 2)), 0xFFFFFFFFu), c}),
              hr_of(lines_, "cache_init"));
    data_[c].calls.clear();
    EXPECT_EQ(method(dth, 3, {kTestHwnd, c, pt, 1}), hr_of(lines_, "cache_enter1"));
    std::vector<std::string> windows = get_data_calls(lines_, "cache_enter1");
    EXPECT_EQ(get_calls(c), windows);
    // Vitreo shows no drag window: Windows' IsShowingLayered=1/DragWindow
    // writes are the only rows it leaves out.
    EXPECT_EQ(set_data_calls(lines_, "cache_enter1"),
              (std::vector<std::string>{"IsShowingLayered 0x1/0x1 r1", "DragWindow 0x1/0x1 r1"}));
    EXPECT_TRUE(set_calls(c).empty());
    EXPECT_EQ(method(dth, 4, {}), hr_of(lines_, "cache_leave1"));
    data_[c].calls.clear();
    EXPECT_EQ(method(dth, 3, {kTestHwnd, c, pt, 1}), hr_of(lines_, "cache_enter2"));
    ASSERT_EQ(get_data_calls(lines_, "cache_enter2").size(), 13u);
    EXPECT_EQ(get_calls(c), get_data_calls(lines_, "cache_enter2"));
    data_[c].calls.clear();
    EXPECT_EQ(method(dth, 3, {kTestHwnd, c, pt, 1}), hr_of(lines_, "cache_enter_nested"));
    EXPECT_TRUE(data_[c].calls.empty());
    EXPECT_EQ(data_[c].refs, 2u);  // d_cache refs=2
    EXPECT_EQ(method(dth, 4, {}), hr_of(lines_, "cache_leave2"));
    EXPECT_EQ(data_[c].refs, 1u);

    // ctx_only_enter: DragContext but no DragImageBits.
    const GuestAddr o = new_data_object();
    data_[o].stored["DragContext"] = data_[c].stored["DragContext"];
    {
        const u64 a[1] = {data_[o].stored["DragContext"].stream};
        (void)vtable_call(data_[o].stored["DragContext"].stream, 1, a, 1);
    }
    EXPECT_EQ(method(dth, 3, {kTestHwnd, o, pt, 1}), hr_of(lines_, "ctx_only_enter"));
    EXPECT_EQ(get_calls(o), get_data_calls(lines_, "ctx_only_enter"));
    EXPECT_EQ(method(dth, 4, {}), hr_of(lines_, "ctx_only_leave"));

    // DragOver / Show argument rules while entered (dth_over_null_pt, dth_show_*).
    EXPECT_EQ(method(dth, 3, {kTestHwnd, e, pt, 1}), kDvEFormatEtc);
    EXPECT_EQ(method(dth, 5, {0, 1}), hr_of(lines_, "dth_over_null_pt"));
    EXPECT_EQ(method(dth, 7, {0}), hr_of(lines_, "dth_show_false"));
    EXPECT_EQ(method(dth, 7, {1}), hr_of(lines_, "dth_show_true"));
    EXPECT_EQ(method(dth, 6, {e, 0, 1}), hr_of(lines_, "dth_drop_entered_null_pt"));
    EXPECT_EQ(data_[e].refs, 1u);
    (void)method(dth, 2, {});
    EXPECT_EQ(method(obj, 2, {}), 0u);
}

// iww_init_*.
TEST_P(DragDropHelperTest, InitializeWithWindow) {
    GuestAddr iww = 0;
    ASSERT_EQ(create(kIidIww, iww), 0u);
    EXPECT_EQ(method(iww, 3, {0}), hr_of(lines_, "iww_init_null"));
    EXPECT_EQ(method(iww, 3, {kTestHwnd}), hr_of(lines_, "iww_init_hwnd"));
    EXPECT_EQ(method(iww, 3, {0x1234}), hr_of(lines_, "iww_init_bogus"));
    u32 hr = 0;
    EXPECT_NE(qi(iww, kIidDth, hr), iww);
    EXPECT_EQ(hr, 0u);
}

// CoCreateInstance routes the class; CLSCTX_LOCAL_SERVER does not reach it.
TEST_P(DragDropHelperTest, CoCreateInstanceDispatch) {
    EXPECT_TRUE(ComCoreManager::has_builtin_class(kClsid));
    (void)mgr_.co_initialize();
    auto call = [&](u32 context) {
        guid_at(DATA, kClsid);
        guid_at(DATA + 0x20, kIidDth);
        wptr(DATA + 0x40, 0x5A5A);
        cpu_.set_sp(STACK + 0x400);
        const u64 args[5] = {DATA, 0, context, DATA + 0x20, DATA + 0x40};
        if (is64()) {
            cpu_.gpr.rcx = args[0]; cpu_.gpr.rdx = args[1]; cpu_.gpr.r8 = args[2]; cpu_.gpr.r9 = args[3];
            (void)memory_.write_u64(STACK + 0x400 + 0x28, args[4]);
        } else {
            for (int i = 0; i < 5; ++i) (void)memory_.write_u32(STACK + 0x404 + i * 4, static_cast<u32>(args[i]));
        }
        Marshaler m(memory_);
        m.attach_cpu(cpu_);
        return mgr_.co_create_instance(m);
    };
    EXPECT_EQ(call(1), 0u);
    const GuestAddr dth = static_cast<GuestAddr>(read_ptr(DATA + 0x40));
    ASSERT_NE(dth, 0u);
    u32 hr = 0;
    const GuestAddr unk = qi(dth, kIidUnknown, hr);
    EXPECT_EQ(dth, unk + ps());  // IDropTargetHelper is identity B
    EXPECT_EQ(call(4), hr_of(lines_, "create_local_server"));
}

} // namespace
