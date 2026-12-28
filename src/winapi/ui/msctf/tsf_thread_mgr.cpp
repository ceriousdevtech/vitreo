// SPDX-License-Identifier: LGPL-2.1-only
/// @file tsf_thread_mgr.cpp
/// @brief The thread manager (ITfThreadMgr and its thirteen companions) and
/// the document managers it creates.
/// Measured rows: tests/oracle_data/msctf_tsf_probe{32,64}.expected, sections
/// "thread manager", "documents", "windows", "keys" and "ui elements". That
/// machine had no foreground window, so what depends on one (OnSetFocus,
/// ITfThreadFocusSink, AssociateFocus taking effect) follows Learn.

#include "tsf_internal.hpp"

#include <algorithm>

namespace vitreo::winapi::inline msctf {
namespace tsf {

namespace {

constexpr Guid kSystemFunctionProvider{0x9a698bb0u, 0x0f21u, 0x11d3u, {0x8d, 0xf1, 0x00, 0x10, 0x5a, 0x27, 0x99, 0xb5}};
constexpr Guid kAppFunctionProvider{0x4caef01eu, 0x12afu, 0x4b0eu, {0x9d, 0xb1, 0xa6, 0xec, 0x5b, 0x88, 0x12, 0x08}};

// msctf.h TF_TMAE_*, TF_TMF_ACTIVATED.
constexpr u32 kNoActivateTip = 0x1, kNoActivateKeyboardLayout = 0x20, kActivateFlags = 0x7F, kActivated = 0x80000000u;

// ITfThreadMgrEventSink
constexpr u32 kOnInitDocumentMgr = 3, kOnUninitDocumentMgr = 4, kOnSetFocus = 5, kOnPushContext = 6, kOnPopContext = 7;

constexpr u32 kWorkMessage = 0x8000;  // WM_APP, to msctf's own window

} // namespace

bool ThreadMgr::thread_in_foreground(Tsf& t, Marshaler& m) const {
    const u64 front = t.user32(m, "GetForegroundWindow", {});
    return front != 0 &&
           static_cast<u32>(t.user32(m, "GetWindowThreadProcessId", {front, 0})) == thread_id;
}

bool ThreadMgr::owns_client(u32 tid) const {
    if (tid == 0) return false;
    if (tid == client_id) return true;
    for (const auto& [clsid, id] : clients) if (id == tid) return true;
    return false;
}

void ThreadMgr::closing(Tsf& t, Marshaler& m) {
    --t.managers;
    if (const auto had = std::exchange(focus, nullptr)) (void)t.release(m, had);
    sinks.clear(t, m);
    compartments.clear(t, m);
    if (const GuestAddr p = std::exchange(function_provider, 0); p != 0) t.release_ptr(m, p);
    for (const UiElement& e : std::exchange(ui_elements, {})) t.release_ptr(m, e.element);
    if (const GuestAddr w = std::exchange(marshal_window, 0); w != 0) (void)t.user32(m, "DestroyWindow", {w});
}

u32 ThreadMgr::activate(Tsf& t, Marshaler& m, u32 wanted) {
    const GuestAddr out = m.arg_ptr(1);
    if (out == 0) return E_INVALIDARG_;
    (void)m.write_u32(out, 0);
    if ((wanted & ~kActivateFlags) != 0) return E_INVALIDARG_;
    // Learn: TF_TMAE_NOACTIVATEKEYBOARDLAYOUT only counts next to
    // TF_TMAE_NOACTIVATETIP.
    if ((wanted & kNoActivateTip) == 0) wanted &= ~kNoActivateKeyboardLayout;
    if (client_id == 0) client_id = t.next_id++;
    (void)m.write_u32(out, client_id);
    if (activations++ == 0) {
        flags = kActivated | wanted;
        return S_OK_;
    }
    // The first activation's flags stay.
    return flags == (kActivated | wanted) ? S_OK_ : S_FALSE_;
}

u32 ThreadMgr::deactivate(Tsf& t, Marshaler& m) {
    if (activations == 0) return E_UNEXPECTED_;
    if (--activations != 0) return S_OK_;
    flags = 0;
    return set_focus(t, m, nullptr, false);
}

u32 ThreadMgr::active_flags(Marshaler& m) {
    const GuestAddr out = m.arg_ptr(1);
    if (out == 0) return E_INVALIDARG_;
    (void)m.write_u32(out, flags);
    return S_OK_;
}

u32 ThreadMgr::set_focus(Tsf& t, Marshaler& m, const std::shared_ptr<Document>& doc, bool from_window) {
    if (doc == focus) {
        focus_from_window = from_window && doc != nullptr;
        return S_OK_;
    }
    const auto old = focus;
    focus = doc;
    focus_from_window = from_window && doc != nullptr;
    if (doc) {
        ++doc->refs;  // the focus holds a reference
        if (!doc->stack.empty()) {
            const auto top = doc->stack.back();
            if (top->store_ready()) {
                const auto view = top->active_view(t, m);
                if (Scratch wnd(t, m, 8); view && top->store_has_window && wnd.ok()) {
                    (void)top->store_call(t, m, 28 /* GetWnd */, {*view, wnd.at()});
                }
            }
        }
    }
    if (sinks.any(Called::ITfThreadMgrEventSink) && thread_in_foreground(t, m)) {
        sinks.notify(t, m, Called::ITfThreadMgrEventSink, kOnSetFocus,
                     {doc ? doc->block : 0, old ? old->block : 0});
    }
    if (old) (void)t.release(m, old);
    return S_OK_;
}

u32 ThreadMgr::associate_focus(Tsf& t, Marshaler& m) {
    const u32 hwnd = m.arg32(1);
    const GuestAddr wanted = m.arg_ptr(2), previous = m.arg_ptr(3);
    if (previous == 0) return E_INVALIDARG_;
    (void)m.write_ptr(previous, 0);
    const auto doc = wanted == 0 ? nullptr : t.find_as<Document>(wanted);
    if (wanted != 0 && !doc) return E_INVALIDARG_;
    if (hwnd == 0 || static_cast<u32>(t.user32(m, "IsWindow", {hwnd})) == 0) return E_INVALIDARG_;
    if (const auto it = associations.find(hwnd); it != associations.end()) {
        if (const auto old = it->second.lock()) {
            ++old->refs;
            (void)m.write_ptr(previous, old->block);
        }
        associations.erase(it);
    }
    if (doc) associations[hwnd] = doc;
    return S_OK_;
}

u32 ThreadMgr::get_function_provider(Tsf& t, Marshaler& m) {
    const auto clsid = read_guid(m, m.arg_ptr(1));
    const GuestAddr out = m.arg_ptr(2);
    if (!clsid || out == 0) return E_INVALIDARG_;
    (void)m.write_ptr(out, 0);
    if (same(*clsid, kSystemFunctionProvider)) {
        return t.give(m, t.make<FunctionProvider>(m, {Iface::ITfFunctionProvider}), Iface::ITfFunctionProvider, out);
    }
    if (function_provider != 0) {
        bool wanted = same(*clsid, kAppFunctionProvider) && function_provider_client == client_id;
        for (const auto& [id, tid] : clients) wanted = wanted || (same(id, *clsid) && tid == function_provider_client);
        if (wanted) {
            t.add_ref(m, function_provider);
            (void)m.write_ptr(out, function_provider);
            return S_OK_;
        }
    }
    return TF_E_NOPROVIDER_;
}

u32 ThreadMgr::thread_mgr(Tsf& t, Marshaler& m, u32 slot) {
    switch (slot) {
    case slot::ITfThreadMgr_Activate: return activate(t, m, 0);
    case slot::ITfThreadMgrEx_ActivateEx: return activate(t, m, m.arg32(2));
    case slot::ITfThreadMgr_Deactivate: return deactivate(t, m);
    case slot::ITfThreadMgrEx_GetActiveFlags: return active_flags(m);
    case slot::ITfThreadMgr_CreateDocumentMgr: {
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return E_POINTER_;
        auto doc = t.make<Document>(m, {Iface::ITfDocumentMgr, Iface::ITfCompartmentMgr, Iface::ITfSource,
                                        Iface::ITfTransitoryExtensionSink});
        if (!doc) return E_OUTOFMEMORY_;
        doc->manager = t.thread_manager();
        std::erase_if(documents, [](const auto& d) { return d.expired(); });
        documents.push_back(doc);
        return t.give(m, doc, Iface::ITfDocumentMgr, out);
    }
    case slot::ITfThreadMgr_EnumDocumentMgrs: {
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return E_INVALIDARG_;
        std::vector<GuestAddr> list;
        for (const auto& weak : documents) if (const auto d = weak.lock(); d && d->refs != 0) list.push_back(d->block);
        return t.give_enumerator(m, Iface::IEnumTfDocumentMgrs, std::move(list), out);
    }
    case slot::ITfThreadMgr_GetFocus: {
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return E_INVALIDARG_;
        (void)m.write_ptr(out, 0);
        if (!focus) return S_FALSE_;
        ++focus->refs;
        (void)m.write_ptr(out, focus->block);
        return S_OK_;
    }
    case slot::ITfThreadMgr_SetFocus: {
        const GuestAddr wanted = m.arg_ptr(1);
        const auto doc = wanted == 0 ? nullptr : t.find_as<Document>(wanted);
        if (wanted != 0 && !doc) return E_INVALIDARG_;
        return set_focus(t, m, doc, false);
    }
    case slot::ITfThreadMgr_AssociateFocus: return associate_focus(t, m);
    case slot::ITfThreadMgr_IsThreadFocus: {
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return E_INVALIDARG_;
        (void)m.write_u32(out, thread_in_foreground(t, m) ? 1u : 0u);
        return S_OK_;
    }
    case slot::ITfThreadMgr_GetFunctionProvider: return get_function_provider(t, m);
    case slot::ITfThreadMgr_EnumFunctionProviders: {
        // The system's own provider is not listed.
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return E_INVALIDARG_;
        std::vector<GuestAddr> list;
        if (function_provider != 0) list.push_back(function_provider);
        return t.give_enumerator(m, Iface::IEnumTfFunctionProviders, std::move(list), out);
    }
    case slot::ITfThreadMgr_GetGlobalCompartment: {
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return E_INVALIDARG_;
        return t.give(m, t.make<CompartmentHolder>(m, {Iface::ITfCompartmentMgr}), Iface::ITfCompartmentMgr, out);
    }
    default: return E_NOTIMPL_;
    }
}

u32 ThreadMgr::thread_mgr2(Tsf& t, Marshaler& m, u32 slot) {
    switch (slot) {
    // The same arguments as ITfThreadMgr(Ex) in another order of methods.
    case slot::ITfThreadMgr2_Activate: return thread_mgr(t, m, slot::ITfThreadMgr_Activate);
    case slot::ITfThreadMgr2_Deactivate: return thread_mgr(t, m, slot::ITfThreadMgr_Deactivate);
    case slot::ITfThreadMgr2_CreateDocumentMgr: return thread_mgr(t, m, slot::ITfThreadMgr_CreateDocumentMgr);
    case slot::ITfThreadMgr2_EnumDocumentMgrs: return thread_mgr(t, m, slot::ITfThreadMgr_EnumDocumentMgrs);
    case slot::ITfThreadMgr2_GetFocus: return thread_mgr(t, m, slot::ITfThreadMgr_GetFocus);
    case slot::ITfThreadMgr2_SetFocus: return thread_mgr(t, m, slot::ITfThreadMgr_SetFocus);
    case slot::ITfThreadMgr2_IsThreadFocus: return thread_mgr(t, m, slot::ITfThreadMgr_IsThreadFocus);
    case slot::ITfThreadMgr2_GetFunctionProvider: return thread_mgr(t, m, slot::ITfThreadMgr_GetFunctionProvider);
    case slot::ITfThreadMgr2_EnumFunctionProviders: return thread_mgr(t, m, slot::ITfThreadMgr_EnumFunctionProviders);
    case slot::ITfThreadMgr2_GetGlobalCompartment: return thread_mgr(t, m, slot::ITfThreadMgr_GetGlobalCompartment);
    case slot::ITfThreadMgr2_ActivateEx: return thread_mgr(t, m, slot::ITfThreadMgrEx_ActivateEx);
    case slot::ITfThreadMgr2_GetActiveFlags: return thread_mgr(t, m, slot::ITfThreadMgrEx_GetActiveFlags);
    case slot::ITfThreadMgr2_SuspendKeystrokeHandling:
        ++keys_suspended;
        return S_OK_;
    case slot::ITfThreadMgr2_ResumeKeystrokeHandling:
        if (keys_suspended == 0) return E_FAIL_;
        --keys_suspended;
        return S_OK_;
    default: return E_NOTIMPL_;
    }
}

u32 ThreadMgr::keystroke_mgr(Tsf&, Marshaler& m, u32 slot) {
    // Key event sinks and preserved keys belong to text services: with the
    // client id of an application every one of these calls is E_INVALIDARG,
    // so no key is ever preserved and none is eaten.
    switch (slot) {
    case slot::ITfKeystrokeMgr_TestKeyDown:
    case slot::ITfKeystrokeMgr_TestKeyUp:
    case slot::ITfKeystrokeMgr_KeyDown:
    case slot::ITfKeystrokeMgr_KeyUp:
    case slot::ITfKeystrokeMgr_IsPreservedKey:
    case slot::ITfKeystrokeMgr_SimulatePreservedKey: {
        const GuestAddr out = m.arg_ptr(3);  // pfEaten / pfRegistered
        if (out == 0) return E_INVALIDARG_;
        (void)m.write_u32(out, 0);
        return slot == slot::ITfKeystrokeMgr_IsPreservedKey ? S_FALSE_ : S_OK_;
    }
    case slot::ITfKeystrokeMgr_GetForeground:
    case slot::ITfKeystrokeMgr_GetPreservedKey: {
        const GuestAddr out = m.arg_ptr(slot == slot::ITfKeystrokeMgr_GetForeground ? 1 : 3);
        if (out == 0) return E_INVALIDARG_;
        write_guid(m, out, kGuidNull);
        return S_FALSE_;
    }
    case slot::ITfKeystrokeMgr_GetPreservedKeyDescription:
        if (const GuestAddr out = m.arg_ptr(2); out != 0) (void)m.write_ptr(out, 0);
        return E_INVALIDARG_;
    case slot::ITfKeystrokeMgr_UnpreserveKey: return CONNECT_E_NOCONNECTION_;
    default: return E_INVALIDARG_;  // Advise/UnadviseKeyEventSink, PreserveKey, SetPreservedKeyDescription
    }
}

u32 ThreadMgr::message_pump(Tsf& t, Marshaler& m, u32 slot) {
    const bool peek = slot == slot::ITfMessagePump_PeekMessageA || slot == slot::ITfMessagePump_PeekMessageW;
    const bool wide = slot == slot::ITfMessagePump_PeekMessageW || slot == slot::ITfMessagePump_GetMessageW;
    const u64 msg = m.arg_ptr(1), hwnd = m.arg_ptr(2), low = m.arg32(3), high = m.arg32(4);
    const u64 remove = peek ? m.arg32(5) : 0;
    const GuestAddr result = m.arg_ptr(peek ? 6 : 5);
    if (result == 0) return E_INVALIDARG_;
    const u64 answer = peek
        ? t.user32(m, wide ? "PeekMessageW" : "PeekMessageA", {msg, hwnd, low, high, remove})
        : t.user32(m, wide ? "GetMessageW" : "GetMessageA", {msg, hwnd, low, high});
    (void)m.write_u32(result, static_cast<u32>(answer));
    return S_OK_;
}

u32 ThreadMgr::ui_element_mgr(Tsf& t, Marshaler& m, u32 slot) {
    // ITfUIElementSink: BeginUIElement 3, UpdateUIElement 4, EndUIElement 5.
    const auto element = [&](u32 id) {
        auto it = ui_elements.begin();
        while (it != ui_elements.end() && it->id != id) ++it;
        return it;
    };
    switch (slot) {
    case slot::ITfUIElementMgr_BeginUIElement: {
        const GuestAddr punk = m.arg_ptr(1), show = m.arg_ptr(2), id_out = m.arg_ptr(3);
        if (punk == 0 || id_out == 0) return E_INVALIDARG_;
        u32 id = 0;  // the lowest free number
        while (element(id) != ui_elements.end()) ++id;
        t.add_ref(m, punk);
        ui_elements.push_back({id, punk});
        (void)m.write_u32(id_out, id);
        // Without a sink the text service draws its element; a sink reads FALSE
        // and what it leaves there is the answer.
        Scratch shown(t, m, 4);
        if (!shown.ok()) return E_OUTOFMEMORY_;
        if (!sinks.any(Called::ITfUIElementSink)) (void)m.write_u32(shown.at(), 1);
        sinks.notify(t, m, Called::ITfUIElementSink, 3, {id, shown.at()});
        if (show != 0) (void)m.write_u32(show, shown.u32_at());
        return S_OK_;
    }
    case slot::ITfUIElementMgr_UpdateUIElement: {
        const u32 id = m.arg32(1);
        if (element(id) == ui_elements.end()) return E_INVALIDARG_;
        sinks.notify(t, m, Called::ITfUIElementSink, 4, {id});
        return S_OK_;
    }
    case slot::ITfUIElementMgr_EndUIElement: {
        const u32 id = m.arg32(1);
        if (element(id) == ui_elements.end()) return E_INVALIDARG_;
        sinks.notify(t, m, Called::ITfUIElementSink, 5, {id});
        if (const auto it = element(id); it != ui_elements.end()) {
            const GuestAddr held = it->element;
            ui_elements.erase(it);
            t.release_ptr(m, held);
        }
        return S_OK_;
    }
    case slot::ITfUIElementMgr_GetUIElement: {
        const auto it = element(m.arg32(1));
        const GuestAddr out = m.arg_ptr(2);
        if (out == 0 || it == ui_elements.end()) return E_INVALIDARG_;
        t.add_ref(m, it->element);
        (void)m.write_ptr(out, it->element);
        return S_OK_;
    }
    case slot::ITfUIElementMgr_EnumUIElements: {
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return E_INVALIDARG_;
        std::vector<GuestAddr> list;
        for (const UiElement& e : ui_elements) list.push_back(e.element);
        return t.give_enumerator(m, Iface::IEnumTfUIElements, std::move(list), out);
    }
    default: return E_NOTIMPL_;
    }
}

u32 ThreadMgr::source_single(Tsf& t, Marshaler& m, u32 slot) {
    // A thread manager takes one single sink, the function provider.
    const u32 tid = m.arg32(1);
    const auto iid = read_guid(m, m.arg_ptr(2));
    if (!iid || !same(*iid, iid_of(Iface::ITfFunctionProvider)) || !owns_client(tid)) return E_INVALIDARG_;
    if (slot == slot::ITfSourceSingle_AdviseSingleSink) {
        const GuestAddr punk = m.arg_ptr(3);
        if (punk == 0) return E_INVALIDARG_;
        if (function_provider != 0) return CONNECT_E_ADVISELIMIT_;
        const GuestAddr sink = t.query_guest(m, punk, *iid);
        if (sink == 0) return E_FAIL_;
        function_provider = sink;
        function_provider_client = tid;
        return S_OK_;
    }
    if (function_provider == 0 || function_provider_client != tid) return CONNECT_E_NOCONNECTION_;
    t.release_ptr(m, std::exchange(function_provider, 0));
    return S_OK_;
}

u32 ThreadMgr::call(Tsf& t, Marshaler& m, Iface iface, u32 slot) {
    switch (iface) {
    case Iface::ITfThreadMgr:
    case Iface::ITfThreadMgrEx: return thread_mgr(t, m, slot);
    case Iface::ITfThreadMgr2: return thread_mgr2(t, m, slot);
    case Iface::ITfCompartmentMgr: return compartments.call(t, m, slot);
    case Iface::ITfKeystrokeMgr: return keystroke_mgr(t, m, slot);
    case Iface::ITfMessagePump: return message_pump(t, m, slot);
    case Iface::ITfUIElementMgr: return ui_element_mgr(t, m, slot);
    case Iface::ITfSourceSingle: return source_single(t, m, slot);
    case Iface::ITfDisplayAttributeMgr: return display_attribute_call(t, m, slot);
    case Iface::ITfCategoryMgr: return category_call(t, m, slot);
    case Iface::ITfLangBarItemMgr: return lang_bar_item_call(t, m, slot);
    case Iface::ITfConfigureSystemKeystrokeFeed:
        if (slot == slot::ITfConfigureSystemKeystrokeFeed_DisableSystemKeystrokeFeed) {
            ++feed_disabled;
            return S_OK_;
        }
        if (feed_disabled == 0) return E_UNEXPECTED_;
        --feed_disabled;
        return S_OK_;
    case Iface::ITfSource: {
        constexpr Called accepted[] = {
            Called::ITfThreadMgrEventSink, Called::ITfActiveLanguageProfileNotifySink,
            Called::ITfInputProcessorProfileActivationSink, Called::ITfKeyTraceEventSink,
            Called::ITfPreservedKeyNotifySink, Called::ITfThreadFocusSink,
            Called::ITfDisplayAttributeNotifySink, Called::ITfUIElementSink};
        return slot == slot::ITfSource_AdviseSink ? sinks.advise(t, m, accepted) : sinks.unadvise(t, m);
    }
    case Iface::ITfClientId: {
        const auto clsid = read_guid(m, m.arg_ptr(1));
        const GuestAddr out = m.arg_ptr(2);
        if (!clsid || out == 0) return E_INVALIDARG_;
        u32 id = 0;
        for (const auto& [known, tid] : clients) if (same(known, *clsid)) id = tid;
        if (id == 0) {
            id = t.next_id++;
            clients.emplace_back(*clsid, id);
        }
        (void)m.write_u32(out, id);
        return S_OK_;
    }
    default: return E_NOTIMPL_;
    }
}

// ---- work done when the thread next dispatches messages ----------------------

void ThreadMgr::post_work(Tsf& t, Marshaler& m) {
    if (marshal_window == 0) {
        const auto proc = t.com.thunk_registry()->get_thunk_address("msctf.dll", "Vitreo_Tsf_MarshalWindowProc");
        constexpr std::u16string_view name = u"VitreoTsfMarshalWndClass";
        const GuestAddr p = pointer_size(m);
        const u32 class_bytes = p == 8 ? 80 : 48;
        Scratch s(t, m, class_bytes + 64);
        if (proc.is_err() || !s.ok()) return;
        const GuestAddr name_at = s.at(class_bytes);
        for (usize i = 0; i < name.size(); ++i) (void)m.write_u16(name_at + i * 2, name[i]);
        const u64 module = t.com.call_guest_export(m, "kernel32.dll", "GetModuleHandleW", {0});
        // WNDCLASSEXW: cbSize, style, lpfnWndProc, cbClsExtra, cbWndExtra,
        // hInstance, hIcon, hCursor, hbrBackground, lpszMenuName, lpszClassName, hIconSm.
        (void)m.write_u32(s.at(), class_bytes);
        (void)m.write_ptr(s.at(8), proc.value());
        (void)m.write_ptr(s.at(16) + static_cast<GuestAddr>(p), module);
        (void)m.write_ptr(s.at(16) + 6 * p, name_at);
        (void)t.user32(m, "RegisterClassExW", {s.at()});  // fails when it exists already
        const u64 message_only = p == 8 ? ~u64{2} : 0xFFFFFFFDu;  // HWND_MESSAGE
        marshal_window = static_cast<GuestAddr>(
            t.user32(m, "CreateWindowExW", {0, name_at, 0, 0, 0, 0, 0, 0, message_only, 0, module, 0}));
    }
    if (marshal_window == 0 || work_posted) return;
    work_posted = static_cast<u32>(t.user32(m, "PostMessageW", {marshal_window, kWorkMessage, 0, 0})) != 0;
}

// ---- document managers ------------------------------------------------------

u32 Document::create_context(Tsf& t, Marshaler& m) {
    const u32 tid = m.arg32(1);
    const GuestAddr punk = m.arg_ptr(3), out = m.arg_ptr(4), cookie_out = m.arg_ptr(5);
    if (out == 0 || cookie_out == 0) return E_INVALIDARG_;
    (void)m.write_ptr(out, 0);
    (void)m.write_u32(cookie_out, 0);
    const auto tm = manager.lock();
    if (!tm || !tm->owns_client(tid)) return E_INVALIDARG_;
    auto c = t.make<Context>(m, {Iface::ITfContext, Iface::ITfContextComposition,
        Iface::ITfContextOwnerCompositionServices, Iface::ITfQueryEmbedded, Iface::ITfInsertAtSelection,
        Iface::ITfMouseTracker, Iface::ITfContextOwnerServices, Iface::ITfCompartmentMgr, Iface::ITfSource,
        Iface::ITfSourceSingle, Iface::IServiceProvider});
    if (!c) return E_OUTOFMEMORY_;
    c->manager = tm;
    if (punk != 0) {
        c->store = t.query_guest(m, punk, iid_of(Called::ITextStoreACP));
        if (c->store == 0) {
            c->store = t.query_guest(m, punk, iid_of(Called::ITextStoreACP2));
            c->store_has_window = false;
        }
        if (c->store == 0) {
            if (const GuestAddr anchor = t.query_guest(m, punk, iid_of(Called::ITextStoreAnchor)); anchor != 0) {
                t.release_ptr(m, anchor);
                unimplemented("ITfDocumentMgr::CreateContext: ITextStoreAnchor");
                (void)t.release(m, c);
                return E_FAIL_;
            }
        }
        c->composition_sink = t.query_guest(m, punk, iid_of(Called::ITfContextOwnerCompositionSink));
        if (c->store != 0) c->store_cookie = t.next_id++;
    }
    (void)m.write_u32(cookie_out, c->store_cookie);
    return t.give(m, c, Iface::ITfContext, out);
}

u32 Document::push(Tsf& t, Marshaler& m) {
    const auto c = t.find_as<Context>(m.arg_ptr(1));
    if (!c) return E_INVALIDARG_;
    if (stack.size() >= 2) return TF_E_STACKFULL_;
    const bool first = stack.empty();
    ++c->refs;
    stack.push_back(c);
    if (c->pushes++ == 0) {
        c->document = std::static_pointer_cast<Document>(shared_from_this());
        c->disconnected = false;
        c->attach_store(t, m);
    }
    if (const auto tm = manager.lock()) {
        if (first) tm->sinks.notify(t, m, Called::ITfThreadMgrEventSink, kOnInitDocumentMgr, {block});
        tm->sinks.notify(t, m, Called::ITfThreadMgrEventSink, kOnPushContext, {c->block});
    }
    return S_OK_;
}

void Document::pop_top(Tsf& t, Marshaler& m, bool notify) {
    const auto c = stack.back();
    if (const auto tm = manager.lock(); tm && notify) {
        tm->sinks.notify(t, m, Called::ITfThreadMgrEventSink, kOnPopContext, {c->block});
    }
    if (stack.empty() || stack.back() != c) return;  // a sink popped it
    stack.pop_back();
    if (--c->pushes == 0) {
        c->disconnected = true;
        c->detach_store(t, m);
        // The store goes here, not with the context: the application may still hold that.
        if (const GuestAddr store = std::exchange(c->store, 0); store != 0) t.release_ptr(m, store);
    }
    if (c->document.lock().get() == this && std::find(stack.begin(), stack.end(), c) == stack.end()) c->document.reset();
    (void)t.release(m, c);
}

u32 Document::pop_all(Tsf& t, Marshaler& m, bool notify) {
    while (!stack.empty()) pop_top(t, m, notify);
    if (const auto tm = manager.lock(); tm && notify) {
        tm->sinks.notify(t, m, Called::ITfThreadMgrEventSink, kOnUninitDocumentMgr, {block});
    }
    return S_OK_;
}

void Document::closing(Tsf& t, Marshaler& m) {
    if (!stack.empty()) (void)pop_all(t, m, false);
    if (const auto c = std::exchange(empty, nullptr)) (void)t.release(m, c);
    compartments.clear(t, m);
    sinks.clear(t, m);
}

u32 Document::call(Tsf& t, Marshaler& m, Iface iface, u32 slot) {
    if (iface == Iface::ITfCompartmentMgr) return compartments.call(t, m, slot);
    if (iface == Iface::ITfSource) {
        if (slot == slot::ITfSource_AdviseSink) {
            if (const auto iid = read_guid(m, m.arg_ptr(1)); iid && same(*iid, iid_of(Iface::ITfTransitoryExtensionSink))) {
                unimplemented("ITfSource::AdviseSink(ITfTransitoryExtensionSink)");
            }
            return sinks.advise(t, m, {});
        }
        return sinks.unadvise(t, m);
    }
    if (iface == Iface::ITfTransitoryExtensionSink) {
        unimplemented("ITfTransitoryExtensionSink::OnTransitoryExtensionUpdated");
        return E_FAIL_;
    }
    switch (slot) {
    case slot::ITfDocumentMgr_CreateContext: return create_context(t, m);
    case slot::ITfDocumentMgr_Push: return push(t, m);
    case slot::ITfDocumentMgr_Pop: {
        const u32 flags = m.arg32(1);
        if (flags > 1) return E_INVALIDARG_;
        // The base context only goes with TF_POPF_ALL.
        if (stack.empty() || (flags == 0 && stack.size() == 1)) return E_FAIL_;
        if (flags == 1) return pop_all(t, m, true);
        pop_top(t, m, true);
        return S_OK_;
    }
    case slot::ITfDocumentMgr_GetTop:
    case slot::ITfDocumentMgr_GetBase: {
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return E_INVALIDARG_;
        std::shared_ptr<Context> c;
        if (!stack.empty()) {
            c = slot == slot::ITfDocumentMgr_GetTop ? stack.back() : stack.front();
        } else {
            // A document without contexts answers with an empty one of its own.
            if (!empty) {
                empty = t.make<Context>(m, {Iface::ITfContext, Iface::ITfContextComposition,
                    Iface::ITfContextOwnerCompositionServices, Iface::ITfQueryEmbedded,
                    Iface::ITfInsertAtSelection, Iface::ITfMouseTracker, Iface::ITfContextOwnerServices,
                    Iface::ITfCompartmentMgr, Iface::ITfSource, Iface::ITfSourceSingle, Iface::IServiceProvider});
                if (!empty) return E_OUTOFMEMORY_;
                empty->manager = manager;
                empty->document = std::static_pointer_cast<Document>(shared_from_this());
            }
            c = empty;
        }
        ++c->refs;
        return t.give(m, c, Iface::ITfContext, out);
    }
    case slot::ITfDocumentMgr_EnumContexts: {
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return E_POINTER_;
        std::vector<GuestAddr> list;
        for (const auto& c : stack) list.push_back(c->block);
        return t.give_enumerator(m, Iface::IEnumTfContexts, std::move(list), out);
    }
    default: return E_NOTIMPL_;
    }
}

// ---- the system's function provider -----------------------------------------

u32 FunctionProvider::call(Tsf& t, Marshaler& m, Iface, u32 slot) {
    switch (slot) {
    case slot::ITfFunctionProvider_GetType: {
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return E_INVALIDARG_;
        write_guid(m, out, kSystemFunctionProvider);
        return S_OK_;
    }
    case slot::ITfFunctionProvider_GetDescription: {
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return E_INVALIDARG_;
        constexpr std::u16string_view text = u"System Function Provider";
        Scratch s(t, m, 64);
        if (!s.ok()) return E_OUTOFMEMORY_;
        for (usize i = 0; i < text.size(); ++i) (void)m.write_u16(s.at() + i * 2, text[i]);
        const u64 bstr = t.com.call_oleaut32(m, "SysAllocString", {s.at()});
        (void)m.write_ptr(out, bstr);
        return bstr != 0 ? S_OK_ : E_OUTOFMEMORY_;
    }
    case slot::ITfFunctionProvider_GetFunction: {
        // No text service, so no functions (reconversion and the like).
        const GuestAddr out = m.arg_ptr(3);
        if (out == 0) return E_INVALIDARG_;
        (void)m.write_ptr(out, 0);
        return E_NOINTERFACE_;
    }
    default: return E_NOTIMPL_;
    }
}

} // namespace tsf

using namespace tsf;

u64 Tsf::marshal_window_proc(Marshaler& m) {
    const u64 hwnd = m.arg_ptr(0), w = m.arg(2), l = m.arg(3);
    const u32 message = m.arg32(1);
    if (message != kWorkMessage) return user32(m, "DefWindowProcW", {hwnd, message, w, l});
    if (const auto tm = thread_manager()) {
        tm->work_posted = false;
        const auto documents = tm->documents;
        for (const auto& weak : documents) {
            const auto doc = weak.lock();
            if (!doc) continue;
            const auto contexts = doc->stack;
            for (const auto& c : contexts) c->run_queued(*this, m);
        }
    }
    return 0;
}

void tsf_window_focus_changed(Tsf& t, Marshaler& m, u32 hwnd, bool gained, u32 other) {
    const auto tm = t.thread_manager();
    if (!tm || tm->activations == 0) return;
    // ITfThreadFocusSink: OnSetThreadFocus 3, OnKillThreadFocus 4.
    if (!gained) {
        const bool stays = other != 0 &&
            static_cast<u32>(t.user32(m, "GetWindowThreadProcessId", {other, 0})) == tm->thread_id;
        if (stays || !std::exchange(tm->thread_focus, false)) return;
        tm->sinks.notify(t, m, Called::ITfThreadFocusSink, 4);
        return;
    }
    if (!std::exchange(tm->thread_focus, true)) tm->sinks.notify(t, m, Called::ITfThreadFocusSink, 3);
    const auto it = tm->associations.find(hwnd);
    const auto doc = it == tm->associations.end() ? nullptr : it->second.lock();
    if (doc) (void)tm->set_focus(t, m, doc, true);
    else if (tm->focus_from_window) (void)tm->set_focus(t, m, nullptr, true);
}

} // namespace vitreo::winapi::msctf
