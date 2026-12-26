// SPDX-License-Identifier: LGPL-2.1-only

/// @file riched20.cpp
/// @brief Riched20.dll and Riched32.dll exports and class registration. See
///        riched20.hpp for the contract sources.

#include "riched20.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"

#include <atomic>
#include <cstdio>
#include <memory>

namespace vitreo::winapi::inline riched20 {

namespace {

constexpr u32 kEInvalidArg = 0x80070057u;
constexpr u32 kEFail = 0x80004005u;

void unimplemented_once(std::atomic_flag& flag, const char* what) {
    if (!flag.test_and_set()) std::fprintf(stderr, "[vitreo] UNIMPLEMENTED riched20!%s\n", what);
}

struct Ctx {
    RichEditModuleServices services;
};

// The class procedures: WNDPROC (CALLBACK), 16 argument bytes on x86.
void riched20_RichEditANSIWndProc(Marshaler& m, Ctx& c) { c.services.control_proc(m, L"RichEdit20A", true); }
void riched20_RichEdit10ANSIWndProc(Marshaler& m, Ctx& c) { c.services.control_proc(m, L"RICHEDIT", true); }
/// RichEdit20W's procedure, not exported (richedit_classes_probe:
/// proc_eq_ANSI=0 proc_eq_10ANSI=0 for the W class).
void riched20_RichEditWndProcW(Marshaler& m, Ctx& c) { c.services.control_proc(m, L"RichEdit20W", false); }

// HRESULT CreateTextServices(IUnknown*, ITextHost*, IUnknown**): Learn's
// argument checks; the windowless text services object is not provided.
void riched20_CreateTextServices(Marshaler& m) {
    static std::atomic_flag reported = ATOMIC_FLAG_INIT;
    const GuestAddr host = m.arg_ptr(1);
    const GuestAddr out = m.arg_ptr(2);
    if (host == 0 || out == 0) {
        m.set_return(kEInvalidArg);
        return;
    }
    (void)m.write_ptr(out, 0);
    unimplemented_once(reported, "CreateTextServices: windowless text services object (ITextServices/TOM)");
    m.set_return(kEFail);
}

// Undocumented; the x86 export is `ret` (no arguments). Windows registers the
// REListBox20W and REComboBox20W classes here.
void riched20_REExtendedRegisterClass(Marshaler& m) {
    static std::atomic_flag reported = ATOMIC_FLAG_INIT;
    unimplemented_once(reported, "REExtendedRegisterClass: the REListBox20W / REComboBox20W classes");
    m.set_return(0u);
}

constexpr ExportRow<Ctx> kRiched20Exports[] = {
    row<Ctx, riched20_CreateTextServices>("CreateTextServices", 4, 12),
    row<Ctx, riched20_REExtendedRegisterClass>("REExtendedRegisterClass", 8, 0),
    row<Ctx, riched20_RichEdit10ANSIWndProc>("RichEdit10ANSIWndProc", 9, 16),
    row<Ctx, riched20_RichEditANSIWndProc>("RichEditANSIWndProc", 10, 16),
    internal_row<Ctx, riched20_RichEditWndProcW>("VitreoRichEdit20WndProcW", 0, 16),
};

} // namespace

DllExports create_riched20_thunks(bool guest_is_64bit, RichEditModuleServices services) {
    DllExports exports;
    auto ctx = std::make_shared<Ctx>(Ctx{services});
    append_rows(exports, kRiched20Exports, ctx, guest_is_64bit);
    exports.lifecycle.unloads_on_last_free = true;
    exports.lifecycle.process_attach = [ctx](GuestAddr base) {
        auto& s = ctx->services;
        if (s.publish_interface_ids) s.publish_interface_ids("riched20.dll");
        s.register_class(L"RichEdit20W", true, base, s.export_address("riched20.dll", "VitreoRichEdit20WndProcW"));
        s.register_class(L"RichEdit20A", false, base, s.export_address("riched20.dll", "RichEditANSIWndProc"));
    };
    exports.lifecycle.process_detach = [ctx](GuestAddr base) {
        (void)ctx->services.unregister_class(L"RichEdit20W", base);
        (void)ctx->services.unregister_class(L"RichEdit20A", base);
    };
    return exports;
}

DllExports create_riched32_thunks(RichEditModuleServices services) {
    // Riched32.dll exports nothing; it imports Riched20.dll, whose
    // RichEdit10ANSIWndProc is the RICHEDIT class procedure.
    DllExports exports;
    auto ctx = std::make_shared<Ctx>(Ctx{std::move(services)});
    exports.lifecycle.unloads_on_last_free = true;
    exports.lifecycle.process_attach = [ctx](GuestAddr base) {
        auto& s = ctx->services;
        s.register_class(L"RICHEDIT", false, base, s.export_address("riched20.dll", "RichEdit10ANSIWndProc"));
    };
    exports.lifecycle.process_detach = [ctx](GuestAddr base) { (void)ctx->services.unregister_class(L"RICHEDIT", base); };
    return exports;
}

} // namespace vitreo::winapi::riched20
