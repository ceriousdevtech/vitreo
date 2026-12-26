// SPDX-License-Identifier: LGPL-2.1-only
/// @file vbs_activescript.cpp
/// @brief The VBScript engine object guests create (vbs_activescript.hpp).

#include "winapi/script/vbscript/vbs_activescript.hpp"
#include "winapi/core/marshaler.hpp"
#include "core/memory/guest_memory.hpp"

#include <map>
#include <mutex>

namespace vitreo::winapi::vbscript {

namespace {

// activscp.h / objsafe.h / unknwn.h IIDs.
constexpr Guid kIidIUnknown{0x00000000, 0x0000, 0x0000, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr Guid kIidIDispatch{0x00020400, 0x0000, 0x0000, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr Guid kIidIActiveScript{0xBB1A2AE1, 0xA4F9, 0x11CF, {0x8F, 0x20, 0x00, 0x80, 0x5F, 0x2C, 0xD0, 0x64}};
constexpr Guid kIidParse32{0xBB1A2AE2, 0xA4F9, 0x11CF, {0x8F, 0x20, 0x00, 0x80, 0x5F, 0x2C, 0xD0, 0x64}};
constexpr Guid kIidParse64{0xC7EF7658, 0xE1EE, 0x480E, {0x97, 0xEA, 0xD5, 0x2C, 0xB4, 0xD7, 0x6D, 0x17}};
constexpr Guid kIidProcOld32{0x1CFF0050, 0x6FDD, 0x11D0, {0x93, 0x28, 0x00, 0xA0, 0xC9, 0x0D, 0xCA, 0xA9}};
constexpr Guid kIidProcOld64{0x21F57128, 0x08C9, 0x4638, {0xBA, 0x12, 0x22, 0xD1, 0x5D, 0x88, 0xDC, 0x5C}};
constexpr Guid kIidProc32{0xAA5B6A80, 0xB834, 0x11D0, {0x93, 0x2F, 0x00, 0xA0, 0xC9, 0x0D, 0xCA, 0xA9}};
constexpr Guid kIidProc64{0xC64713B6, 0xE029, 0x4CC5, {0x92, 0x00, 0x43, 0x8B, 0x72, 0x89, 0x0B, 0x6A}};
constexpr Guid kIidProc2_32{0x71EE5B20, 0xFB04, 0x11D1, {0xB3, 0xA8, 0x00, 0xA0, 0xC9, 0x11, 0xE8, 0xB2}};
constexpr Guid kIidProc2_64{0xFE7C4271, 0x210C, 0x448D, {0x9F, 0x54, 0x76, 0xDA, 0xB7, 0x04, 0x7B, 0x28}};
constexpr Guid kIidProperty{0x4954E0D0, 0xFBC7, 0x11D1, {0x84, 0x10, 0x00, 0x60, 0x08, 0xC3, 0xFB, 0xFC}};
constexpr Guid kIidObjectSafety{0xCB5BDC81, 0x93C1, 0x11CF, {0x8F, 0x20, 0x00, 0x80, 0x5F, 0x2C, 0xD0, 0x64}};
constexpr Guid kIidError{0xEAE1BA61, 0xA4ED, 0x11CF, {0x8F, 0x20, 0x00, 0x80, 0x5F, 0x2C, 0xD0, 0x64}};
constexpr Guid kIidError64{0xB21FB2A1, 0x5B8F, 0x4963, {0x8C, 0x21, 0x21, 0x45, 0x0F, 0x84, 0xED, 0x7F}};
constexpr Guid kIidSiteWindow{0xD10F6761, 0x83E9, 0x11CF, {0x8F, 0x20, 0x00, 0x80, 0x5F, 0x2C, 0xD0, 0x64}};

constexpr u32 SCRIPTSTATE_UNINITIALIZED = 0, SCRIPTSTATE_STARTED = 1, SCRIPTSTATE_CONNECTED = 2,
              SCRIPTSTATE_DISCONNECTED = 3, SCRIPTSTATE_CLOSED = 4, SCRIPTSTATE_INITIALIZED = 5;
constexpr u32 SCRIPTTEXT_DELAYEXECUTION = 0x1, SCRIPTTEXT_ISEXPRESSION = 0x20;
constexpr u32 SCRIPTINFO_IUNKNOWN = 0x1;
// Measured (activescript_probe): supported INTERFACESAFE_FOR_UNTRUSTED_DATA |
// INTERFACE_USES_DISPEX | INTERFACE_USES_SECURITY_MANAGER, enabled
// INTERFACE_USES_DISPEX at creation.
constexpr u32 kSafetySupported = 0x2 | 0x4 | 0x8;
constexpr u32 kSafetyInitial = 0x4;
constexpr HRESULT SCRIPT_E_REPORTED = static_cast<HRESULT>(0x80020101u);
constexpr u32 SCRIPTPROP_NAME = 0, SCRIPTPROP_MAJORVERSION = 1, SCRIPTPROP_MINORVERSION = 2, SCRIPTPROP_BUILDNUMBER = 3;

// IActiveScriptSite slots.
constexpr usize kSiteGetLcid = 3, kSiteGetItemInfo = 4, kSiteOnStateChange = 7, kSiteOnScriptError = 8,
                kSiteOnEnter = 9, kSiteOnLeave = 10;

u32 psz(const GuestComPort& p) { return p.is_64bit() ? 8u : 4u; }
u64 rptr(GuestComPort& p, GuestAddr at) {
    return p.is_64bit() ? p.memory().read_u64(at).value_or(0) : p.memory().read_u32(at).value_or(0);
}
void wptr(GuestComPort& p, GuestAddr at, u64 v) {
    if (p.is_64bit()) (void)p.memory().write_u64(at, v);
    else (void)p.memory().write_u32(at, static_cast<u32>(v));
}
Guid rguid(GuestMemory& m, GuestAddr at) {
    Guid g;
    g.data1 = m.read_u32(at).value_or(0);
    g.data2 = m.read_u16(at + 4).value_or(0);
    g.data3 = m.read_u16(at + 6).value_or(0);
    for (usize i = 0; i < 8; ++i) g.data4[i] = m.read_u8(at + 8 + static_cast<GuestAddr>(i)).value_or(0);
    return g;
}
void wguid(GuestComPort& p, GuestAddr at, const Guid& g) {
    (void)p.memory().write_u32(at, g.data1);
    (void)p.memory().write_u16(at + 4, g.data2);
    (void)p.memory().write_u16(at + 6, g.data3);
    for (usize i = 0; i < 8; ++i) (void)p.memory().write_u8(at + 8 + static_cast<GuestAddr>(i), g.data4[i]);
}
HRESULT vcall(GuestComPort& p, GuestAddr iface, usize slot, std::vector<u64> args) {
    const GuestAddr vtbl = static_cast<GuestAddr>(rptr(p, iface));
    const GuestAddr fn = vtbl == 0 ? 0 : static_cast<GuestAddr>(rptr(p, vtbl + static_cast<GuestAddr>(slot * psz(p))));
    if (fn == 0) return hr::E_POINTER;
    args.insert(args.begin(), iface);
    return static_cast<HRESULT>(static_cast<u32>(p.call(fn, args)));
}
std::u16string rwstr(GuestComPort& p, GuestAddr at) {
    std::u16string s;
    for (u32 i = 0; at != 0 && i < (1u << 24); ++i) {
        const u16 c = p.memory().read_u16(at + i * 2).value_or(0);
        if (c == 0) break;
        s.push_back(static_cast<char16_t>(c));
    }
    return s;
}

/// The guest interfaces of one engine object, in block order.
enum Iface : u32 { kScript, kParse, kProc, kProcOld, kProc2, kProperty, kSafety, kIfaceCount };

struct ScriptObject;

/// The engine's services for a guest host: COM through the process port,
/// MsgBox owned by the site's window (IActiveScriptSiteWindow::GetWindow).
class SiteEngineHost final : public EngineHost {
public:
    SiteEngineHost(GuestComPort& port, ScriptObject& owner);
    HRESULT create_object(const std::u16string& progid, const std::u16string& server, Value& out) override;
    HRESULT get_object(const std::u16string* path, const std::u16string* progid, Value& out) override {
        return base_.get_object(path, progid, out);
    }
    HRESULT message_box(const std::u16string& prompt, i32 buttons, const std::u16string& title, i32& result) override {
        return base_.message_box(prompt, buttons, title, result);
    }
    HRESULT input_box(const std::u16string& prompt, const std::u16string& title, const std::u16string& def,
                      std::optional<std::u16string>& result) override {
        return base_.input_box(prompt, title, def, result);
    }
    u32 user_lcid() override;

private:
    GuestComPort& port_;
    ScriptObject& owner_;
    GuestEngineHost base_;
};

struct ScriptObject {
    GuestComPort& port;
    GuestAddr block{0};
    u32 refs{1};
    u32 state{SCRIPTSTATE_UNINITIALIZED};
    GuestAddr site{0};
    u32 safety{kSafetyInitial};
    u32 thread_id{0};
    bool running{false};
    std::map<u32, Value> properties;
    std::vector<std::pair<std::u16string, u32>> items;
    std::unique_ptr<SiteEngineHost> host;
    std::unique_ptr<Engine> engine;
    u64 next_context{0};

    explicit ScriptObject(GuestComPort& p) : port(p) {}

    GuestAddr iface(Iface i) const { return block + i * psz(port); }

    void ensure_engine() {
        if (engine) return;
        host = std::make_unique<SiteEngineHost>(port, *this);
        engine = std::make_unique<Engine>(*host);
        for (auto& [name, flags] : items) add_item(name, flags);
    }

    void add_item(const std::u16string& name, u32 flags) {
        GuestComPort* p = &port;
        ScriptObject* self = this;
        engine->add_named_item(name, flags, [p, self, name]() -> ObjectRef {
            if (self->site == 0) return nullptr;
            // IActiveScriptSite::GetItemInfo(name, SCRIPTINFO_IUNKNOWN, &punk, NULL).
            const GuestAddr s = task_alloc(*p, static_cast<u32>((name.size() + 1) * 2) + 16);
            for (usize i = 0; i < name.size(); ++i) (void)p->memory().write_u16(s + static_cast<GuestAddr>(i * 2), name[i]);
            const GuestAddr out = s + static_cast<GuestAddr>((name.size() + 1) * 2 + 7) / 8 * 8;
            wptr(*p, out, 0);
            const HRESULT h = vcall(*p, self->site, kSiteGetItemInfo, {s, SCRIPTINFO_IUNKNOWN, out, 0});
            const GuestAddr unk = hr::failed(h) ? 0 : static_cast<GuestAddr>(rptr(*p, out));
            task_free(*p, s);
            if (unk == 0) return nullptr;
            // The item's IDispatch.
            const GuestAddr q = task_alloc(*p, 32);
            wguid(*p, q, kIidIDispatch);
            wptr(*p, q + 16, 0);
            GuestAddr disp = 0;
            if (vcall(*p, unk, 0, {q, q + 16}) == hr::S_OK) disp = static_cast<GuestAddr>(rptr(*p, q + 16));
            task_free(*p, q);
            (void)vcall(*p, unk, 2, {});
            return disp != 0 ? wrap_guest(*p, disp, true) : nullptr;
        });
    }

    void change_state(u32 s) {
        state = s;
        if (site != 0) (void)vcall(port, site, kSiteOnStateChange, {s});
    }

    /// OnScriptError through a fresh IActiveScriptError.
    void report(const ScriptError& e);

    /// Run queued code (SCRIPTSTATE_STARTED); errors go to the site.
    void run_pending() {
        if (!engine) return;
        enter();
        auto e = engine->run_pending();
        leave();
        if (e) report(*e);
    }
    void enter() {
        running = true;
        if (site != 0) (void)vcall(port, site, kSiteOnEnter, {});
    }
    void leave() {
        running = false;
        if (site != 0) (void)vcall(port, site, kSiteOnLeave, {});
    }
    void close() {
        if (state != SCRIPTSTATE_CLOSED && site != 0) change_state(SCRIPTSTATE_CLOSED);
        if (engine) engine->close();
        engine.reset();
        host.reset();
        items.clear();
        if (site != 0) {
            const GuestAddr s = site;
            site = 0;
            (void)vcall(port, s, 2, {});
        }
        state = SCRIPTSTATE_CLOSED;
    }
};

SiteEngineHost::SiteEngineHost(GuestComPort& port, ScriptObject& owner)
    : port_(port), owner_(owner), base_(port, [this]() -> u64 {
          // IActiveScriptSiteWindow::GetWindow on the site, when it has one.
          if (owner_.site == 0) return 0;
          const GuestAddr q = task_alloc(port_, 40);
          wguid(port_, q, kIidSiteWindow);
          wptr(port_, q + 16, 0);
          u64 hwnd = 0;
          if (vcall(port_, owner_.site, 0, {q, q + 16}) == hr::S_OK) {
              const GuestAddr w = static_cast<GuestAddr>(rptr(port_, q + 16));
              wptr(port_, q + 24, 0);
              if (vcall(port_, w, 3, {q + 24}) == hr::S_OK) hwnd = rptr(port_, q + 24);
              (void)vcall(port_, w, 2, {});
          }
          task_free(port_, q);
          return hwnd;
      }) {}

u32 SiteEngineHost::user_lcid() {
    if (owner_.site == 0) return EngineHost::user_lcid();
    const GuestAddr q = task_alloc(port_, 8);
    const HRESULT h = vcall(port_, owner_.site, kSiteGetLcid, {q});
    const u32 lcid = hr::failed(h) ? 0 : port_.memory().read_u32(q).value_or(0);
    task_free(port_, q);
    return lcid != 0 ? lcid : EngineHost::user_lcid();
}

HRESULT SiteEngineHost::create_object(const std::u16string& progid, const std::u16string& server, Value& out) {
    const HRESULT h = base_.create_object(progid, server, out);
    if (hr::failed(h) || (owner_.safety & 0x2) == 0) return h;
    // INTERFACESAFE_FOR_UNTRUSTED_DATA: the object must agree to be safe
    // for untrusted callers and data (IObjectSafety), else it is refused.
    if (!out.obj || out.obj->native_kind() == nullptr) return h;
    const GuestAddr unk = static_cast<GuestAddr>(out.obj->native_handle());
    const GuestAddr q = task_alloc(port_, 40);
    wguid(port_, q, kIidObjectSafety);
    wptr(port_, q + 16, 0);
    bool safe = false;
    if (vcall(port_, unk, 0, {q, q + 16}) == hr::S_OK) {
        const GuestAddr os = static_cast<GuestAddr>(rptr(port_, q + 16));
        wguid(port_, q, kIidIDispatch);
        safe = vcall(port_, os, 4, {q, 3, 3}) == hr::S_OK;  // SetInterfaceSafetyOptions
        (void)vcall(port_, os, 2, {});
    }
    task_free(port_, q);
    if (!safe) {
        out = Value{};
        return hr::control(err::CantCreateObject);
    }
    return h;
}

// ---- IActiveScriptError -------------------------------------------------------------

struct ErrorObject {
    ScriptError error;
    u32 refs{1};
};
std::mutex g_mutex;
std::map<GuestAddr, std::pair<std::shared_ptr<ScriptObject>, Iface>> g_scripts;
std::map<GuestAddr, std::shared_ptr<ErrorObject>> g_errors;
GuestAddr g_vtbls[kIfaceCount] = {};
GuestAddr g_error_vtbl = 0;

GuestAddr export_error(GuestComPort& p, const ScriptError& e) {
    std::lock_guard lock(g_mutex);
    if (g_error_vtbl == 0) {
        static const char* const kSlots[] = {"Vitreo_VbsAs_Err_QueryInterface", "Vitreo_VbsAs_Err_AddRef",
                                             "Vitreo_VbsAs_Err_Release", "Vitreo_VbsAs_Err_GetExceptionInfo",
                                             "Vitreo_VbsAs_Err_GetSourcePosition", "Vitreo_VbsAs_Err_GetSourceLineText",
                                             "Vitreo_VbsAs_Err_GetSourcePosition64"};
        g_error_vtbl = task_alloc(p, static_cast<u32>(std::size(kSlots) * psz(p)));
        if (g_error_vtbl == 0) return 0;
        for (usize i = 0; i < std::size(kSlots); ++i)
            wptr(p, g_error_vtbl + static_cast<GuestAddr>(i * psz(p)), p.export_address("vbscript.dll", kSlots[i]));
    }
    const GuestAddr iface = task_alloc(p, 2 * psz(p));
    if (iface == 0) return 0;
    wptr(p, iface, g_error_vtbl);
    auto obj = std::make_shared<ErrorObject>();
    obj->error = e;
    g_errors[iface] = obj;
    return iface;
}

void ScriptObject::report(const ScriptError& e) {
    if (site == 0) return;
    const GuestAddr err = export_error(port, e);
    if (err == 0) return;
    (void)vcall(port, site, kSiteOnScriptError, {err});
    (void)vcall(port, err, 2, {});
}

std::shared_ptr<ErrorObject> error_of(GuestAddr iface) {
    std::lock_guard lock(g_mutex);
    auto it = g_errors.find(iface);
    return it == g_errors.end() ? nullptr : it->second;
}

u32 err_query_interface(Marshaler& m) {
    GuestComPort* p = guest_com_port();
    if (p == nullptr || m.arg_ptr(2) == 0) return static_cast<u32>(hr::E_POINTER);
    const Guid iid = rguid(p->memory(), m.arg_ptr(1));
    auto e = error_of(m.arg_ptr(0));
    if (!e || !(iid == kIidIUnknown || iid == kIidError || iid == kIidError64)) {
        wptr(*p, m.arg_ptr(2), 0);
        return static_cast<u32>(hr::E_NOINTERFACE);
    }
    {
        std::lock_guard lock(g_mutex);
        ++e->refs;
    }
    wptr(*p, m.arg_ptr(2), m.arg_ptr(0));
    return 0;
}
u32 err_add_ref(Marshaler& m) {
    std::lock_guard lock(g_mutex);
    auto it = g_errors.find(m.arg_ptr(0));
    return it == g_errors.end() ? 0 : ++it->second->refs;
}
u32 err_release(Marshaler& m) {
    GuestComPort* p = guest_com_port();
    u32 left = 0;
    {
        std::lock_guard lock(g_mutex);
        auto it = g_errors.find(m.arg_ptr(0));
        if (it == g_errors.end()) return 0;
        left = --it->second->refs;
        if (left == 0) g_errors.erase(it);
    }
    if (left == 0 && p != nullptr) task_free(*p, m.arg_ptr(0));
    return left;
}
u32 err_get_exception_info(Marshaler& m) {
    GuestComPort* p = guest_com_port();
    auto e = error_of(m.arg_ptr(0));
    const GuestAddr exc = m.arg_ptr(1);
    if (p == nullptr || !e || exc == 0) return static_cast<u32>(hr::E_POINTER);
    const bool x64 = p->is_64bit();
    std::vector<Byte> zero(x64 ? 64 : 32, 0);
    (void)p->memory().write_bytes(exc, zero.data(), zero.size());
    const ScriptError& se = e->error;
    // wCode stays 0; scode carries the error (measured).
    wptr(*p, exc + (x64 ? 8 : 4), se.source.empty() ? 0 : alloc_bstr(*p, se.source));
    const std::u16string desc = se.report_description();
    wptr(*p, exc + (x64 ? 16 : 8), desc.empty() ? 0 : alloc_bstr(*p, desc));
    wptr(*p, exc + (x64 ? 24 : 12), se.help_file.empty() ? 0 : alloc_bstr(*p, se.help_file));
    (void)p->memory().write_u32(exc + (x64 ? 32 : 16), se.help_context);
    (void)p->memory().write_u32(exc + (x64 ? 56 : 28), static_cast<u32>(se.hresult()));
    return 0;
}
u32 err_position(Marshaler& m, bool wide_context) {
    GuestComPort* p = guest_com_port();
    auto e = error_of(m.arg_ptr(0));
    if (p == nullptr || !e) return static_cast<u32>(hr::E_UNEXPECTED);
    const ScriptError& se = e->error;
    if (m.arg_ptr(1) != 0) {
        if (wide_context) (void)p->memory().write_u64(m.arg_ptr(1), se.context);
        else (void)p->memory().write_u32(m.arg_ptr(1), static_cast<u32>(se.context));
    }
    if (m.arg_ptr(2) != 0) (void)p->memory().write_u32(m.arg_ptr(2), se.line == 0 ? 0 : se.line - 1);
    if (m.arg_ptr(3) != 0) (void)p->memory().write_u32(m.arg_ptr(3), se.column == 0 ? 0 : se.column - 1);
    return 0;
}
u32 err_get_source_position(Marshaler& m) { return err_position(m, false); }
u32 err_get_source_position64(Marshaler& m) { return err_position(m, true); }
u32 err_get_source_line_text(Marshaler& m) {
    GuestComPort* p = guest_com_port();
    auto e = error_of(m.arg_ptr(0));
    if (p == nullptr || !e || m.arg_ptr(1) == 0) return static_cast<u32>(hr::E_POINTER);
    // Only a compilation error has its source line (measured: E_FAIL).
    if (!e->error.compile) {
        wptr(*p, m.arg_ptr(1), 0);
        return static_cast<u32>(hr::E_FAIL);
    }
    wptr(*p, m.arg_ptr(1), alloc_bstr(*p, e->error.line_text));
    return 0;
}

// ---- the engine object -------------------------------------------------------------------

std::pair<std::shared_ptr<ScriptObject>, Iface> script_of(GuestAddr iface) {
    std::lock_guard lock(g_mutex);
    auto it = g_scripts.find(iface);
    if (it == g_scripts.end()) return {nullptr, kScript};
    return it->second;
}

u32 s_query_interface(Marshaler& m) {
    GuestComPort* p = guest_com_port();
    auto [o, which] = script_of(m.arg_ptr(0));
    if (p == nullptr || !o) return static_cast<u32>(hr::E_UNEXPECTED);
    if (m.arg_ptr(2) == 0) return static_cast<u32>(hr::E_POINTER);
    const Guid iid = rguid(p->memory(), m.arg_ptr(1));
    // Measured (activescript_probe): the Parse and ParseProcedure2
    // interfaces of the process's own bitness only; neither
    // IActiveScriptParseProcedure nor ...Old.
    const bool x64 = p->is_64bit();
    int target = -1;
    if (iid == kIidIUnknown || iid == kIidIActiveScript) target = kScript;
    else if (iid == (x64 ? kIidParse64 : kIidParse32)) target = kParse;
    else if (iid == (x64 ? kIidProc2_64 : kIidProc2_32)) target = kProc2;
    else if (iid == kIidProperty) target = kProperty;
    else if (iid == kIidObjectSafety) target = kSafety;
    if (target < 0) {
        wptr(*p, m.arg_ptr(2), 0);
        return static_cast<u32>(hr::E_NOINTERFACE);
    }
    {
        std::lock_guard lock(g_mutex);
        ++o->refs;
    }
    wptr(*p, m.arg_ptr(2), o->iface(static_cast<Iface>(target)));
    return 0;
}
u32 s_add_ref(Marshaler& m) {
    auto [o, which] = script_of(m.arg_ptr(0));
    if (!o) return 0;
    std::lock_guard lock(g_mutex);
    return ++o->refs;
}
u32 s_release(Marshaler& m) {
    auto [o, which] = script_of(m.arg_ptr(0));
    if (!o) return 0;
    u32 left;
    {
        std::lock_guard lock(g_mutex);
        left = --o->refs;
        if (left == 0)
            for (u32 i = 0; i < kIfaceCount; ++i) g_scripts.erase(o->iface(static_cast<Iface>(i)));
    }
    if (left == 0) {
        try {
            o->close();
        } catch (...) {
        }
        task_free(o->port, o->block);
    }
    return left;
}

// IActiveScript
u32 as_set_script_site(Marshaler& m) {
    auto [o, w] = script_of(m.arg_ptr(0));
    const GuestAddr site = m.arg_ptr(1);
    if (!o) return static_cast<u32>(hr::E_UNEXPECTED);
    if (site == 0) return static_cast<u32>(hr::E_POINTER);
    if (o->site != 0) return static_cast<u32>(hr::E_UNEXPECTED);  // already set
    (void)vcall(o->port, site, 1, {});
    o->site = site;
    o->ensure_engine();
    // InitNew (or a later SetScriptState) moves to initialized (measured:
    // OnStateChange 5 comes from InitNew).
    return 0;
}
u32 as_get_script_site(Marshaler& m) {
    auto [o, w] = script_of(m.arg_ptr(0));
    const GuestAddr out = m.arg_ptr(2);
    if (!o || out == 0) return static_cast<u32>(hr::E_POINTER);
    wptr(o->port, out, 0);
    if (o->site == 0) return static_cast<u32>(hr::S_FALSE);
    return static_cast<u32>(vcall(o->port, o->site, 0, {m.arg_ptr(1), out}));
}
u32 as_set_script_state(Marshaler& m) {
    auto [o, w] = script_of(m.arg_ptr(0));
    if (!o) return static_cast<u32>(hr::E_UNEXPECTED);
    const u32 s = m.arg32(1);
    if (o->state == SCRIPTSTATE_CLOSED) return static_cast<u32>(hr::E_UNEXPECTED);
    try {
        switch (s) {
        case SCRIPTSTATE_STARTED:
        case SCRIPTSTATE_CONNECTED:
            if (o->state == SCRIPTSTATE_UNINITIALIZED) return static_cast<u32>(hr::E_UNEXPECTED);
            o->change_state(s);
            o->run_pending();
            return 0;
        case SCRIPTSTATE_DISCONNECTED:
        case SCRIPTSTATE_INITIALIZED:
            if (o->state == SCRIPTSTATE_UNINITIALIZED && o->site == 0) return static_cast<u32>(hr::E_UNEXPECTED);
            o->change_state(s);
            return 0;
        case SCRIPTSTATE_UNINITIALIZED: {
            // Back to a fresh engine: persistent items survive, code does
            // not (Learn IActiveScript::SetScriptState).
            std::vector<std::pair<std::u16string, u32>> keep;
            for (auto& it : o->items)
                if ((it.second & SCRIPTITEM_ISPERSISTENT) != 0) keep.push_back(it);
            if (o->engine) o->engine->close();
            o->engine.reset();
            o->items = keep;
            if (o->site != 0) {
                const GuestAddr site = o->site;
                o->site = 0;
                (void)vcall(o->port, site, 2, {});
            }
            o->state = SCRIPTSTATE_UNINITIALIZED;
            return 0;
        }
        case SCRIPTSTATE_CLOSED:
            o->close();
            return 0;
        default:
            return static_cast<u32>(hr::E_INVALIDARG);
        }
    } catch (...) {
        return static_cast<u32>(hr::E_UNEXPECTED);
    }
}
u32 as_get_script_state(Marshaler& m) {
    auto [o, w] = script_of(m.arg_ptr(0));
    if (!o || m.arg_ptr(1) == 0) return static_cast<u32>(hr::E_POINTER);
    (void)o->port.memory().write_u32(m.arg_ptr(1), o->state);
    return 0;
}
u32 as_close(Marshaler& m) {
    auto [o, w] = script_of(m.arg_ptr(0));
    if (!o) return static_cast<u32>(hr::E_UNEXPECTED);
    try {
        o->close();
    } catch (...) {
    }
    return 0;
}
u32 as_add_named_item(Marshaler& m) {
    auto [o, w] = script_of(m.arg_ptr(0));
    if (!o) return static_cast<u32>(hr::E_UNEXPECTED);
    if (o->state == SCRIPTSTATE_CLOSED) return static_cast<u32>(hr::E_UNEXPECTED);
    const std::u16string name = rwstr(o->port, m.arg_ptr(1));
    if (name.empty()) return static_cast<u32>(hr::E_INVALIDARG);
    const u32 flags = m.arg32(2);
    o->items.emplace_back(name, flags);
    if (o->engine) o->add_item(name, flags);
    return 0;
}
u32 as_add_type_lib(Marshaler&) {
    // Importing a type library's constants and coclasses into the
    // namespace needs its decoded type descriptions.
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED vbscript!IActiveScript::AddTypeLib\n");
    return static_cast<u32>(hr::E_NOTIMPL);
}
u32 as_get_script_dispatch(Marshaler& m) {
    auto [o, w] = script_of(m.arg_ptr(0));
    const GuestAddr out = m.arg_ptr(2);
    if (!o || out == 0) return static_cast<u32>(hr::E_POINTER);
    wptr(o->port, out, 0);
    if (!o->engine || o->state == SCRIPTSTATE_CLOSED) return static_cast<u32>(hr::E_UNEXPECTED);
    const GuestAddr d = export_object(o->port, o->engine->global_object());
    if (d == 0) return static_cast<u32>(hr::E_OUTOFMEMORY);
    wptr(o->port, out, d);
    return 0;
}
u32 current_tid(GuestComPort& p) {
    const GuestAddr fn = p.export_address("kernel32.dll", "GetCurrentThreadId");
    return fn == 0 ? 0 : static_cast<u32>(p.call(fn, {}));
}
u32 as_get_current_script_thread_id(Marshaler& m) {
    auto [o, w] = script_of(m.arg_ptr(0));
    if (!o || m.arg_ptr(1) == 0) return static_cast<u32>(hr::E_POINTER);
    (void)o->port.memory().write_u32(m.arg_ptr(1), current_tid(o->port));
    return 0;
}
u32 as_get_script_thread_id(Marshaler& m) {
    auto [o, w] = script_of(m.arg_ptr(0));
    if (!o || m.arg_ptr(2) == 0) return static_cast<u32>(hr::E_POINTER);
    (void)o->port.memory().write_u32(m.arg_ptr(2), m.arg32(1));
    return 0;
}
u32 as_get_script_thread_state(Marshaler& m) {
    auto [o, w] = script_of(m.arg_ptr(0));
    if (!o || m.arg_ptr(2) == 0) return static_cast<u32>(hr::E_POINTER);
    (void)o->port.memory().write_u32(m.arg_ptr(2), o->running ? 1u : 0u);
    return 0;
}
u32 as_interrupt_script_thread(Marshaler& m) {
    auto [o, w] = script_of(m.arg_ptr(0));
    if (!o) return static_cast<u32>(hr::E_UNEXPECTED);
    if (o->engine) o->engine->interrupt();
    return 0;
}
u32 as_clone(Marshaler& m) {
    auto [o, w] = script_of(m.arg_ptr(0));
    if (o && m.arg_ptr(1) != 0) wptr(o->port, m.arg_ptr(1), 0);
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED vbscript!IActiveScript::Clone\n");
    return static_cast<u32>(hr::E_NOTIMPL);
}

// IActiveScriptParse
u32 ap_init_new(Marshaler& m) {
    auto [o, w] = script_of(m.arg_ptr(0));
    if (!o) return static_cast<u32>(hr::E_UNEXPECTED);
    o->ensure_engine();
    if (o->state == SCRIPTSTATE_UNINITIALIZED) o->change_state(SCRIPTSTATE_INITIALIZED);
    return 0;
}
u32 ap_add_scriptlet(Marshaler& m) {
    auto [o, w] = script_of(m.arg_ptr(0));
    if (o && m.arg_ptr(10) != 0) wptr(o->port, m.arg_ptr(10), 0);
    // Event scriptlets bind to connection points of named items.
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED vbscript!IActiveScriptParse::AddScriptlet\n");
    return static_cast<u32>(hr::E_NOTIMPL);
}
u32 ap_parse_script_text(Marshaler& m) {
    // (this, code, itemName, punkContext, delimiter, cookie, startLine, flags, pvarResult, pexcepinfo)
    auto [o, w] = script_of(m.arg_ptr(0));
    if (!o) return static_cast<u32>(hr::E_UNEXPECTED);
    if (!o->engine || o->state == SCRIPTSTATE_CLOSED || o->state == SCRIPTSTATE_UNINITIALIZED)
        return static_cast<u32>(hr::E_UNEXPECTED);
    GuestComPort& p = o->port;
    const std::u16string code = rwstr(p, m.arg_ptr(1));
    const u64 cookie = p.is_64bit() ? m.arg(5) : m.arg32(5);
    const u32 line = m.arg32(6) + 1;
    const u32 flags = m.arg32(7);
    const GuestAddr result = m.arg_ptr(8);
    try {
        if (result != 0) write_variant(p, Value{}, result);
        if ((flags & SCRIPTTEXT_ISEXPRESSION) != 0) {
            Value v;
            o->enter();
            auto e = o->engine->evaluate(code, line, cookie, v);
            o->leave();
            if (e) {
                o->report(*e);
                return static_cast<u32>(SCRIPT_E_REPORTED);
            }
            if (result != 0) write_variant(p, v, result);
            return 0;
        }
        if (auto e = o->engine->add_code(code, line, cookie)) {
            o->report(*e);
            return static_cast<u32>(SCRIPT_E_REPORTED);
        }
        // Measured: the code runs at once, in the initialized state too and
        // with SCRIPTTEXT_DELAYEXECUTION.
        {
            o->enter();
            auto e = o->engine->run_pending();
            o->leave();
            if (e) {
                o->report(*e);
                return static_cast<u32>(SCRIPT_E_REPORTED);
            }
        }
        return 0;
    } catch (...) {
        return static_cast<u32>(hr::E_UNEXPECTED);
    }
}

// IActiveScriptParseProcedure / Old / 2
u32 parse_procedure(Marshaler& m, bool has_name) {
    auto [o, w] = script_of(m.arg_ptr(0));
    if (!o) return static_cast<u32>(hr::E_UNEXPECTED);
    GuestComPort& p = o->port;
    // New: (code, params, procName, itemName, punkContext, delimiter, cookie, line, flags, ppdisp)
    // Old: (code, params, itemName, punkContext, delimiter, cookie, line, flags, ppdisp)
    const usize shift = has_name ? 1 : 0;
    const std::u16string code = rwstr(p, m.arg_ptr(1));
    const std::u16string params = rwstr(p, m.arg_ptr(2));
    const std::u16string name = has_name ? rwstr(p, m.arg_ptr(3)) : std::u16string();
    const u64 cookie = p.is_64bit() ? m.arg(6 + shift) : m.arg32(6 + shift);
    const u32 line = m.arg32(7 + shift) + 1;
    const GuestAddr out = m.arg_ptr(9 + shift);
    if (out == 0) return static_cast<u32>(hr::E_POINTER);
    wptr(p, out, 0);
    if (!o->engine) return static_cast<u32>(hr::E_UNEXPECTED);
    try {
        ObjectRef fn;
        if (auto e = o->engine->parse_procedure(code, params, name, line, cookie, fn)) {
            o->report(*e);
            return static_cast<u32>(SCRIPT_E_REPORTED);
        }
        const GuestAddr d = export_object(p, fn);
        if (d == 0) return static_cast<u32>(hr::E_OUTOFMEMORY);
        wptr(p, out, d);
        return 0;
    } catch (...) {
        return static_cast<u32>(hr::E_UNEXPECTED);
    }
}
u32 pp_parse_procedure_text(Marshaler& m) { return parse_procedure(m, true); }
u32 ppo_parse_procedure_text(Marshaler& m) { return parse_procedure(m, false); }

// IActiveScriptProperty
u32 prop_get(Marshaler& m) {
    // (this, dwProperty, pvarIndex, pvarValue)
    auto [o, w] = script_of(m.arg_ptr(0));
    const GuestAddr out = m.arg_ptr(3);
    if (!o || out == 0) return static_cast<u32>(hr::E_POINTER);
    const u32 id = m.arg32(1);
    Value v;
    switch (id) {
    case SCRIPTPROP_NAME: v = Value::string(u"VBScript"); break;
    case SCRIPTPROP_MAJORVERSION: v = Value::i4(10); break;  // ScriptEngineMajorVersion, measured
    case SCRIPTPROP_MINORVERSION: v = Value::i4(8); break;
    case SCRIPTPROP_BUILDNUMBER: v = Value::i4(16384); break;
    default: {
        auto it = o->properties.find(id);
        if (it == o->properties.end()) return static_cast<u32>(hr::E_INVALIDARG);
        v = it->second;
    }
    }
    write_variant(o->port, v, out);
    return 0;
}
u32 prop_set(Marshaler& m) {
    auto [o, w] = script_of(m.arg_ptr(0));
    if (!o || m.arg_ptr(3) == 0) return static_cast<u32>(hr::E_POINTER);
    const u32 id = m.arg32(1);
    switch (id) {
    case 0x1000: case 0x1001: case 0x1002: case 0x1003: case 0x1004: case 0x1100: case 0x1101: case 0x2000:
    case 0x3000: case 0x3001: case 0x4000: case 0x70000000: case 0x70000001: case 0x70000002: case 0x70000004:
        try {
            o->properties[id] = read_variant(o->port, m.arg_ptr(3));
        } catch (...) {
            return static_cast<u32>(hr::E_INVALIDARG);
        }
        return 0;
    default:
        return static_cast<u32>(hr::E_INVALIDARG);
    }
}

// IObjectSafety
u32 os_get(Marshaler& m) {
    auto [o, w] = script_of(m.arg_ptr(0));
    if (!o || m.arg_ptr(2) == 0 || m.arg_ptr(3) == 0) return static_cast<u32>(hr::E_POINTER);
    (void)o->port.memory().write_u32(m.arg_ptr(2), kSafetySupported);
    (void)o->port.memory().write_u32(m.arg_ptr(3), o->safety);
    return 0;
}
u32 os_set(Marshaler& m) {
    auto [o, w] = script_of(m.arg_ptr(0));
    if (!o) return static_cast<u32>(hr::E_UNEXPECTED);
    const u32 mask = m.arg32(2), enabled = m.arg32(3);
    if ((mask & ~kSafetySupported) != 0) return static_cast<u32>(hr::E_FAIL);
    o->safety = (o->safety & ~mask) | (enabled & mask);
    return 0;
}

}  // namespace

const std::vector<ThunkExport>& active_script_thunk_exports() {
    static const std::vector<ThunkExport> list = {
        {"Vitreo_VbsAs_QueryInterface", 12, s_query_interface},
        {"Vitreo_VbsAs_AddRef", 4, s_add_ref},
        {"Vitreo_VbsAs_Release", 4, s_release},
        {"Vitreo_VbsAs_SetScriptSite", 8, as_set_script_site},
        {"Vitreo_VbsAs_GetScriptSite", 12, as_get_script_site},
        {"Vitreo_VbsAs_SetScriptState", 8, as_set_script_state},
        {"Vitreo_VbsAs_GetScriptState", 8, as_get_script_state},
        {"Vitreo_VbsAs_Close", 4, as_close},
        {"Vitreo_VbsAs_AddNamedItem", 12, as_add_named_item},
        {"Vitreo_VbsAs_AddTypeLib", 20, as_add_type_lib},
        {"Vitreo_VbsAs_GetScriptDispatch", 12, as_get_script_dispatch},
        {"Vitreo_VbsAs_GetCurrentScriptThreadID", 8, as_get_current_script_thread_id},
        {"Vitreo_VbsAs_GetScriptThreadID", 12, as_get_script_thread_id},
        {"Vitreo_VbsAs_GetScriptThreadState", 12, as_get_script_thread_state},
        {"Vitreo_VbsAs_InterruptScriptThread", 16, as_interrupt_script_thread},
        {"Vitreo_VbsAs_Clone", 8, as_clone},
        {"Vitreo_VbsAs_InitNew", 4, ap_init_new},
        {"Vitreo_VbsAs_AddScriptlet", 48, ap_add_scriptlet},
        {"Vitreo_VbsAs_ParseScriptText", 40, ap_parse_script_text},
        {"Vitreo_VbsAs_ParseProcedureText", 44, pp_parse_procedure_text},
        {"Vitreo_VbsAs_ParseProcedureTextOld", 40, ppo_parse_procedure_text},
        {"Vitreo_VbsAs_GetProperty", 16, prop_get},
        {"Vitreo_VbsAs_SetProperty", 16, prop_set},
        {"Vitreo_VbsAs_GetInterfaceSafetyOptions", 16, os_get},
        {"Vitreo_VbsAs_SetInterfaceSafetyOptions", 16, os_set},
        {"Vitreo_VbsAs_Err_QueryInterface", 12, err_query_interface},
        {"Vitreo_VbsAs_Err_AddRef", 4, err_add_ref},
        {"Vitreo_VbsAs_Err_Release", 4, err_release},
        {"Vitreo_VbsAs_Err_GetExceptionInfo", 8, err_get_exception_info},
        {"Vitreo_VbsAs_Err_GetSourcePosition", 16, err_get_source_position},
        {"Vitreo_VbsAs_Err_GetSourceLineText", 8, err_get_source_line_text},
        {"Vitreo_VbsAs_Err_GetSourcePosition64", 16, err_get_source_position64},
    };
    return list;
}

GuestAddr active_script_class_factory(GuestComPort& port) {
    GuestComPort* p = &port;
    return export_raw_class_factory(port, [p] { return create_active_script(*p); });
}

GuestAddr create_active_script(GuestComPort& port) {
    const u32 ps = psz(port);
    std::lock_guard lock(g_mutex);
    if (g_vtbls[kScript] == 0) {
        const std::vector<std::vector<const char*>> slots = {
            {"Vitreo_VbsAs_SetScriptSite", "Vitreo_VbsAs_GetScriptSite", "Vitreo_VbsAs_SetScriptState",
             "Vitreo_VbsAs_GetScriptState", "Vitreo_VbsAs_Close", "Vitreo_VbsAs_AddNamedItem", "Vitreo_VbsAs_AddTypeLib",
             "Vitreo_VbsAs_GetScriptDispatch", "Vitreo_VbsAs_GetCurrentScriptThreadID", "Vitreo_VbsAs_GetScriptThreadID",
             "Vitreo_VbsAs_GetScriptThreadState", "Vitreo_VbsAs_InterruptScriptThread", "Vitreo_VbsAs_Clone"},
            {"Vitreo_VbsAs_InitNew", "Vitreo_VbsAs_AddScriptlet", "Vitreo_VbsAs_ParseScriptText"},
            {"Vitreo_VbsAs_ParseProcedureText"},
            {"Vitreo_VbsAs_ParseProcedureTextOld"},
            {"Vitreo_VbsAs_ParseProcedureText"},
            {"Vitreo_VbsAs_GetProperty", "Vitreo_VbsAs_SetProperty"},
            {"Vitreo_VbsAs_GetInterfaceSafetyOptions", "Vitreo_VbsAs_SetInterfaceSafetyOptions"},
        };
        for (u32 i = 0; i < kIfaceCount; ++i) {
            const usize n = 3 + slots[i].size();
            const GuestAddr v = task_alloc(port, static_cast<u32>(n * ps));
            if (v == 0) return 0;
            wptr(port, v, port.export_address("vbscript.dll", "Vitreo_VbsAs_QueryInterface"));
            wptr(port, v + ps, port.export_address("vbscript.dll", "Vitreo_VbsAs_AddRef"));
            wptr(port, v + 2 * ps, port.export_address("vbscript.dll", "Vitreo_VbsAs_Release"));
            for (usize k = 0; k < slots[i].size(); ++k)
                wptr(port, v + static_cast<GuestAddr>((3 + k) * ps), port.export_address("vbscript.dll", slots[i][k]));
            g_vtbls[i] = v;
        }
    }
    auto o = std::make_shared<ScriptObject>(port);
    o->block = task_alloc(port, kIfaceCount * ps);
    if (o->block == 0) return 0;
    for (u32 i = 0; i < kIfaceCount; ++i) {
        wptr(port, o->block + i * ps, g_vtbls[i]);
        g_scripts[o->block + i * ps] = {o, static_cast<Iface>(i)};
    }
    return o->block;
}

}  // namespace vitreo::winapi::vbscript
