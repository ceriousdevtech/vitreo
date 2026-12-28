// SPDX-License-Identifier: LGPL-2.1-only
/// @file tsf_context.cpp
/// @brief Contexts, edit sessions, the text store sink, views, ranges and
/// properties.
/// Measured rows: tests/oracle_data/msctf_tsf_probe{32,64}.expected, sections
/// "context", "text store" and "ranges".
///
/// The application owns the text (ITextStoreACP) and msctf reads it. Vitreo
/// has no text service, so nothing writes it back: every call that would is
/// checked like Windows checks it and then refused as UNIMPLEMENTED.

#include "tsf_internal.hpp"

#include <algorithm>
#include <cstring>

namespace vitreo::winapi::inline msctf {
namespace tsf {

namespace {

// msctf.h TF_ES_*; TS_LF_* (textstor.h) uses the same bits.
constexpr u32 kSync = 0x1, kRead = 0x2, kReadWrite = 0x6, kAsync = 0x8;
constexpr u32 kStatusReadOnly = 0x1;         // TS_SD_READONLY
constexpr u32 kSinkMaskAll = 0x1F;           // TS_AS_ALL_SINKS
constexpr u16 kEmbeddedCharacter = 0xFFFC;   // TS_CHAR_EMBEDDED
constexpr u32 kDefaultSelection = 0xFFFFFFFFu;

// ITextStoreACP slots.
enum Store : u32 {
    AdviseSink = 3, UnadviseSink, RequestLock, GetStatus, QueryInsert, GetSelection, SetSelection,
    GetText, SetText, GetFormattedText, GetEmbedded, QueryInsertEmbedded, InsertEmbedded,
    InsertTextAtSelection, InsertEmbeddedAtSelection, RequestSupportedAttrs, RequestAttrsAtPosition,
    RequestAttrsTransitioningAtPosition, FindNextAttrTransition, RetrieveRequestedAttrs, GetEndACP,
    GetActiveView, GetACPFromPoint, GetTextExt, GetScreenExt, GetWnd
};

u64 sx(i32 v) { return static_cast<u64>(static_cast<i64>(v)); }

} // namespace

// ---- the text store ----------------------------------------------------------

u32 Context::store_call(Tsf& t, Marshaler& m, u32 slot, std::vector<u64> args) {
    if (store == 0) return E_UNEXPECTED_;
    return t.call_slot(m, store, slot, std::move(args));
}

void Context::attach_store(Tsf& t, Marshaler& m) {
    if (store == 0 || advised) return;
    auto sink = t.make<StoreSink>(m, {Iface::ITextStoreACPSink, Iface::ITfMouseTrackerACP,
                                      Iface::ITextStoreACPServices, Iface::IServiceProvider});
    Scratch iid(t, m, sizeof(Guid));
    if (!sink || !iid.ok()) return;
    sink->context = std::static_pointer_cast<Context>(shared_from_this());
    write_guid(m, iid.at(), iid_of(Iface::ITextStoreACPSink));
    advised = true;  // the store may call back from inside AdviseSink
    if (failed(store_call(t, m, Store::AdviseSink, {iid.at(), sink->block, kSinkMaskAll}))) advised = false;
    store_sink = sink;  // keeps the reference make() gave
}

void Context::detach_store(Tsf& t, Marshaler& m) {
    auto queue = std::exchange(m_queue, {});
    for (const Session& s : queue) if (s.session != 0) t.release_ptr(m, s.session);
    const auto sink = std::exchange(store_sink, nullptr);
    if (!sink) return;
    if (std::exchange(advised, false)) (void)store_call(t, m, Store::UnadviseSink, {sink->block});
    (void)t.release(m, sink);
}

void Context::closing(Tsf& t, Marshaler& m) {
    detach_store(t, m);
    sinks.clear(t, m);
    compartments.clear(t, m);
    for (GuestAddr* p : {&store, &composition_sink, &cleanup_sink}) {
        if (const GuestAddr held = std::exchange(*p, 0); held != 0) t.release_ptr(m, held);
    }
}

std::optional<u32> Context::active_view(Tsf& t, Marshaler& m) {
    Scratch out(t, m, 4);
    if (!out.ok() || failed(store_call(t, m, Store::GetActiveView, {out.at()}))) return std::nullopt;
    return out.u32_at();
}

u32 Context::check_cookie(u32 ec, bool write) const {
    if (disconnected) return TF_E_DISCONNECTED_;
    if (lock != 0 && ec == cookie && (!write || (lock & kReadWrite) == kReadWrite)) return S_OK_;
    // The cookie CreateContext gave out reads the store.
    if (!write && ec != 0 && ec == store_cookie && store_ready()) return S_OK_;
    return TF_E_NOLOCK_;
}

u32 Context::read_text(Tsf& t, Marshaler& m, i32 start, i32 end, u32 want, std::vector<u16>& out,
                       i32& next, bool stop_at_object) {
    constexpr u32 kChars = 128, kRuns = 33;
    constexpr u32 kPlain = 0, kHidden = 1;  // TsRunType; TS_RT_OPAQUE is 2
    next = start;
    // text, then TS_RUNINFO {uCount, type}, then the three results.
    constexpr u32 runs_at = kChars * 2, results_at = runs_at + kRuns * 8;
    Scratch s(t, m, results_at + 12);
    if (!s.ok()) return E_OUTOFMEMORY_;
    while (want != 0 && (end < 0 || next < end)) {
        for (u32 i = 0; i < 12; i += 4) (void)m.write_u32(s.at(results_at + i), 0);
        const u32 hr = store_call(t, m, Store::GetText,
            {sx(next), sx(end), s.at(), kChars, s.at(results_at), s.at(runs_at), kRuns, s.at(results_at + 4),
             s.at(results_at + 8)});
        if (failed(hr)) return hr;
        const u32 chars = std::min(s.u32_at(results_at), kChars);
        const u32 runs = std::min(s.u32_at(results_at + 4), kRuns);
        const i32 after = static_cast<i32>(s.u32_at(results_at + 8));
        i32 at = next;
        u32 used = 0;
        for (u32 r = 0; r < runs && want != 0; ++r) {
            const u32 count = s.u32_at(runs_at + r * 8), type = s.u32_at(runs_at + r * 8 + 4);
            if (type == kHidden) {
                at += static_cast<i32>(count);  // positions without characters
                continue;
            }
            for (u32 i = 0; i < count && want != 0 && used < chars; ++i, ++used) {
                const u16 c = m.read_u16(s.at(used * 2)).value_or(0);
                if (stop_at_object && c == kEmbeddedCharacter) { next = at; return S_FALSE_; }
                out.push_back(c);
                ++at;
                --want;
            }
            if (type != kPlain && used == chars) at = std::max(at, after);
        }
        if (want != 0) at = std::max(at, after);
        if (at <= next) break;  // the end of the text
        next = at;
    }
    if (end >= 0) next = std::min(next, end);
    return S_OK_;
}

// ---- edit sessions -----------------------------------------------------------

u32 Context::run(Tsf& t, Marshaler& m, Session s, u32 lock_flags) {
    const u32 outer_lock = lock, outer_cookie = cookie;
    if (outer_lock == 0) {
        lock = lock_flags & kReadWrite;
        cookie = t.next_id++;
    }
    u32 hr = S_OK_;
    if (s.session != 0) {
        hr = t.call_slot(m, s.session, 3 /* DoEditSession */, {cookie});
        t.release_ptr(m, s.session);
    } else if (s.work) {
        s.work();
    }
    lock = outer_lock;
    cookie = outer_cookie;
    return hr;
}

u32 Context::request_lock(Tsf& t, Marshaler& m, Session s, u32& session_hr) {
    const u32 lock_flags = s.flags & (kSync | kReadWrite);
    const GuestAddr session = s.session;
    m_immediate = std::move(s);
    const auto drop = [&] {
        m_immediate.reset();
        if (session != 0) t.release_ptr(m, session);
    };
    Scratch out(t, m, 4);
    if (!out.ok()) { drop(); return session_hr = E_OUTOFMEMORY_; }
    (void)m.write_u32(out.at(), E_FAIL_);
    const u32 hr = store_call(t, m, Store::RequestLock, {lock_flags, out.at()});
    if (!m_immediate) {  // granted during the call
        session_hr = m_immediate_result;
        return S_OK_;
    }
    if (failed(hr)) { drop(); return session_hr = hr; }
    const u32 answer = out.u32_at();
    if (answer == TF_S_ASYNC_) {
        // The store grants it later through OnLockGranted.
        m_queue.push_back(std::move(*m_immediate));
        m_immediate.reset();
        session_hr = TF_S_ASYNC_;
        return S_OK_;
    }
    drop();
    session_hr = failed(answer) ? answer : E_FAIL_;  // for example TS_E_SYNCHRONOUS
    return S_OK_;
}

u32 Context::lock_granted(Tsf& t, Marshaler& m, u32 lock_flags) {
    if ((lock_flags & kRead) == 0 || (lock_flags & ~(kSync | kReadWrite)) != 0) return E_INVALIDARG_;
    if (lock != 0) return E_UNEXPECTED_;
    const auto allowed = [&](const Session& s) { return ((s.flags & kReadWrite) & ~lock_flags) == 0; };
    if (m_immediate && allowed(*m_immediate)) {
        Session s = std::move(*m_immediate);
        m_immediate.reset();
        const u32 hr = run(t, m, std::move(s), lock_flags);
        m_immediate_result = hr;
        return hr;
    }
    while (true) {
        const auto it = std::find_if(m_queue.begin(), m_queue.end(), allowed);
        if (it == m_queue.end()) return S_OK_;
        Session s = std::move(*it);
        m_queue.erase(it);
        (void)run(t, m, std::move(s), lock_flags);
    }
}

void Context::run_queued(Tsf& t, Marshaler& m) {
    while (!m_queue.empty() && store_ready() && lock == 0) {
        const usize before = m_queue.size();
        Scratch out(t, m, 4);
        if (!out.ok()) return;
        (void)store_call(t, m, Store::RequestLock, {m_queue.front().flags & kReadWrite, out.at()});
        if (m_queue.size() >= before) return;  // the store grants it later, or not at all
    }
}

u32 Context::with_read_lock(Tsf& t, Marshaler& m, std::function<void()> work) {
    if (!store_ready() || lock != 0) {
        work();
        return S_OK_;
    }
    u32 session_hr = S_OK_;
    (void)request_lock(t, m, Session{kRead, 0, std::move(work)}, session_hr);
    return S_OK_;
}

u32 Context::request_edit_session(Tsf& t, Marshaler& m) {
    // The client id is not checked.
    const GuestAddr session = m.arg_ptr(2), result = m.arg_ptr(4);
    const u32 flags = m.arg32(3);
    const auto answer = [&](u32 hr, u32 session_hr) {
        (void)m.write_u32(result, session_hr);
        return hr;
    };
    if (result == 0) return E_INVALIDARG_;
    if (disconnected) return answer(TF_E_DISCONNECTED_, E_FAIL_);
    if (session == 0) return E_INVALIDARG_;
    const bool sync = (flags & kSync) != 0, async = (flags & kAsync) != 0;
    if ((flags & kRead) == 0 || (flags & ~(kSync | kReadWrite | kAsync)) != 0 || (sync && async)) {
        return answer(E_INVALIDARG_, E_FAIL_);
    }
    const bool write = (flags & kReadWrite) == kReadWrite;
    const auto queue = [&] {
        t.add_ref(m, session);
        m_queue.push_back(Session{flags & ~kAsync, session, {}});
        if (store_ready()) if (const auto tm = manager.lock()) tm->post_work(t, m);
        return answer(S_OK_, TF_S_ASYNC_);
    };
    if (!store_ready()) {
        // No text to lock: a synchronous session cannot run, another one waits.
        // An owner is asked for its status all the same before a write.
        if (const GuestAddr owner = write ? sinks.first(Called::ITfContextOwner) : 0; owner != 0) {
            if (Scratch status(t, m, 8); status.ok()) (void)t.call_slot(m, owner, 6 /* GetStatus */, {status.at()});
        }
        if (sync || (!async && pushes == 0)) return answer(E_UNEXPECTED_, E_UNEXPECTED_);
        return queue();
    }
    if (async) return queue();
    if (lock != 0) {
        if (write && (lock & kReadWrite) != kReadWrite) {
            return sync ? answer(TF_E_LOCKED_, TF_E_LOCKED_) : queue();
        }
        t.add_ref(m, session);
        const u32 hr = run(t, m, Session{flags, session, {}}, lock);
        return answer(S_OK_, hr);
    }
    if (write) {
        Scratch status(t, m, 8);
        if (status.ok() && !failed(store_call(t, m, Store::GetStatus, {status.at()})) &&
            (status.u32_at() & kStatusReadOnly) != 0) {
            return answer(S_OK_, TF_E_READONLY_);
        }
    }
    t.add_ref(m, session);
    u32 session_hr = E_FAIL_;
    const u32 hr = request_lock(t, m, Session{flags, session, {}}, session_hr);
    return answer(hr, session_hr);
}

// ---- change notifications ----------------------------------------------------

void notify_layout(Tsf& t, Marshaler& m, Context& c) {
    (void)c.with_read_lock(t, m, [&] {
        if (!c.sinks.any(Called::ITfTextLayoutSink)) return;
        auto view = t.make<View>(m, {Iface::ITfContextView});
        if (!view) return;
        view->context = std::static_pointer_cast<Context>(c.shared_from_this());
        ++c.refs;
        if (c.store_ready()) view->view_cookie = c.active_view(t, m).value_or(0);
        // ITfTextLayoutSink::OnLayoutChange(context, TF_LC_CHANGE, view)
        c.sinks.notify(t, m, Called::ITfTextLayoutSink, 3, {c.block, 1, view->block});
        (void)t.release(m, view);
    });
}

void notify_status(Tsf& t, Marshaler& m, Context& c, u32 flags) {
    (void)c.with_read_lock(t, m, [&] {
        c.sinks.notify(t, m, Called::ITfStatusSink, 3 /* OnStatusChange */, {c.block, flags});
    });
}

void notify_edit(Tsf& t, Marshaler& m, Context& c, bool selection) {
    (void)c.with_read_lock(t, m, [&] {
        if (!c.sinks.any(Called::ITfTextEditSink)) return;
        auto record = t.make<EditRecord>(m, {Iface::ITfEditRecord});
        if (!record) return;
        record->selection_changed = selection;
        c.sinks.notify(t, m, Called::ITfTextEditSink, 3 /* OnEndEdit */, {c.block, c.cookie, record->block});
        (void)t.release(m, record);
    });
}

u32 EditRecord::call(Tsf& t, Marshaler& m, Iface, u32 slot) {
    if (slot == slot::ITfEditRecord_GetSelectionStatus) {
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return E_INVALIDARG_;
        (void)m.write_u32(out, selection_changed ? 1u : 0u);
        return S_OK_;
    }
    const GuestAddr out = m.arg_ptr(4);
    if (out == 0) return E_INVALIDARG_;
    (void)m.write_ptr(out, 0);
    // An empty list would tell the caller that no text changed.
    unimplemented("ITfEditRecord::GetTextAndPropertyUpdates");
    (void)t;
    return E_FAIL_;
}

// ---- ranges and services -----------------------------------------------------

u32 Context::create_range(Tsf& t, Marshaler& m, i32 start, i32 end, GuestAddr out) {
    auto r = t.make<Range>(m, {Iface::ITfRangeACP, Iface::ITfSource});
    if (!r) return E_OUTOFMEMORY_;
    ++refs;  // the range keeps its context
    r->context = std::static_pointer_cast<Context>(shared_from_this());
    r->start = start;
    r->end = std::max(start, end);
    return t.give(m, r, Iface::ITfRangeACP, out);
}

u32 context_services(Tsf& t, Marshaler& m, Context& c, u32 slot) {
    // Serialize, Unserialize, ForceLoadProperty, CreateRange
    if (c.disconnected) return TF_E_DISCONNECTED_;
    if (slot != 3) {
        unimplemented("ITfContextOwnerServices: serialized properties");
        return E_FAIL_;
    }
    const i32 start = static_cast<i32>(m.arg32(1)), end = static_cast<i32>(m.arg32(2));
    const GuestAddr out = m.arg_ptr(3);
    if (out == 0) return E_INVALIDARG_;
    (void)m.write_ptr(out, 0);
    if (start > end) return E_INVALIDARG_;
    return c.create_range(t, m, std::max(start, 0), std::max(end, 0), out);
}

// ---- ITfContext --------------------------------------------------------------

u32 Context::get_selection(Tsf& t, Marshaler& m) {
    const u32 ec = m.arg32(1), index = m.arg32(2), count = m.arg32(3);
    const GuestAddr items = m.arg_ptr(4), fetched = m.arg_ptr(5);
    if (disconnected) {
        if (fetched != 0) (void)m.write_u32(fetched, 0);
        return TF_E_DISCONNECTED_;
    }
    if (items == 0 || fetched == 0) return E_INVALIDARG_;
    (void)m.write_u32(fetched, 0);
    if (const u32 hr = check_cookie(ec, false); hr != S_OK_) return hr;
    const u32 want = std::min(count, 64u);
    if (want == 0) return S_OK_;
    // TS_SELECTION_ACP {acpStart, acpEnd, {ase, fInterimChar}}
    Scratch acp(t, m, want * 16 + 4);
    if (!acp.ok()) return E_OUTOFMEMORY_;
    const u32 hr = store_call(t, m, Store::GetSelection,
                              {index == kDefaultSelection ? u64{kDefaultSelection} : index, want, acp.at(),
                               acp.at(want * 16)});
    if (failed(hr)) return hr;
    const u32 got = std::min(acp.u32_at(want * 16), want);
    // TF_SELECTION {range, {ase, fInterimChar}}
    const GuestAddr p = pointer_size(m), item = p + 8;
    for (u32 i = 0; i < got; ++i) {
        const u32 made = create_range(t, m, static_cast<i32>(acp.u32_at(i * 16)),
                                      static_cast<i32>(acp.u32_at(i * 16 + 4)), items + i * item);
        if (failed(made)) return made;
        (void)m.write_u32(items + i * item + p, acp.u32_at(i * 16 + 8));
        (void)m.write_u32(items + i * item + p + 4, acp.u32_at(i * 16 + 12));
        (void)m.write_u32(fetched, i + 1);
    }
    return S_OK_;
}

u32 Context::get_status(Tsf& t, Marshaler& m) {
    const GuestAddr out = m.arg_ptr(1);
    if (out == 0) return E_INVALIDARG_;
    (void)m.write_u32(out, 0);
    (void)m.write_u32(out + 4, 0);
    if (disconnected) return TF_E_DISCONNECTED_;
    if (store_ready()) return store_call(t, m, Store::GetStatus, {out});
    if (const GuestAddr owner = sinks.first(Called::ITfContextOwner); owner != 0) {
        // Measured: the owner is asked, and the caller still reads 0/0.
        Scratch status(t, m, 8);
        if (!status.ok()) return E_OUTOFMEMORY_;
        return t.call_slot(m, owner, 6 /* GetStatus */, {status.at()});
    }
    return S_OK_;
}

u32 Context::app_property(Tsf& t, Marshaler& m) {
    const auto id = read_guid(m, m.arg_ptr(1));
    const GuestAddr out = m.arg_ptr(2);
    if (!id || out == 0) return E_INVALIDARG_;
    (void)m.write_ptr(out, 0);
    if (disconnected) return TF_E_DISCONNECTED_;
    if (!store_ready()) return S_FALSE_;
    // TS_ATTRVAL {idAttr, dwOverlapId, varValue}
    const u32 value_bytes = static_cast<u32>(24 + variant_size(m));
    Scratch s(t, m, 24 + value_bytes);
    if (!s.ok()) return E_OUTOFMEMORY_;
    write_guid(m, s.at(), *id);
    if (failed(store_call(t, m, Store::RequestSupportedAttrs, {0, 1, s.at()}))) return S_FALSE_;
    if (failed(store_call(t, m, Store::RetrieveRequestedAttrs, {1, s.at(24), s.at(16)}))) return S_FALSE_;
    if (s.u32_at(16) == 0) return S_FALSE_;  // the application does not support the attribute
    (void)t.com.call_oleaut32(m, "VariantClear", {s.at(24 + 24)});
    unimplemented("ITfContext::GetAppProperty: text attributes of the application");
    return E_FAIL_;
}

u32 Context::track_properties(Tsf& t, Marshaler& m) {
    const GuestAddr list = m.arg_ptr(1), app_list = m.arg_ptr(3), out = m.arg_ptr(5);
    const u32 count = m.arg32(2), app_count = m.arg32(4);
    if (out == 0 || (list == 0 && count != 0) || (app_list == 0 && app_count != 0) || count > 1024) return E_INVALIDARG_;
    (void)m.write_ptr(out, 0);
    if (disconnected) return TF_E_DISCONNECTED_;
    std::vector<Guid> types;
    for (u32 i = 0; i < count; ++i) {
        const auto id = read_guid(m, static_cast<GuestAddr>(m.read_ptr(list + i * pointer_size(m)).value_or(0)));
        if (!id) return E_INVALIDARG_;
        types.push_back(*id);
    }
    if (app_count != 0) unimplemented("ITfContext::TrackProperties: text attributes of the application");
    auto p = t.make<Property>(m, {Iface::ITfReadOnlyProperty});
    if (!p) return E_OUTOFMEMORY_;
    ++refs;
    p->context = std::static_pointer_cast<Context>(shared_from_this());
    p->types = std::move(types);
    p->tracked = true;
    return t.give(m, p, Iface::ITfReadOnlyProperty, out);
}

u32 Context::context(Tsf& t, Marshaler& m, u32 slot) {
    switch (slot) {
    case slot::ITfContext_RequestEditSession: return request_edit_session(t, m);
    case slot::ITfContext_InWriteSession: {
        const GuestAddr out = m.arg_ptr(2);
        if (out == 0) return E_INVALIDARG_;
        (void)m.write_u32(out, (lock & kReadWrite) == kReadWrite ? 1u : 0u);
        return S_OK_;
    }
    case slot::ITfContext_GetSelection: return get_selection(t, m);
    case slot::ITfContext_SetSelection: {
        if (const u32 hr = check_cookie(m.arg32(1), true); hr != S_OK_) return hr;
        unimplemented("ITfContext::SetSelection");
        return E_FAIL_;
    }
    case slot::ITfContext_GetStart:
    case slot::ITfContext_GetEnd: {
        const GuestAddr out = m.arg_ptr(2);
        if (out == 0) return E_INVALIDARG_;
        const u32 ec = m.arg32(1);
        (void)m.write_ptr(out, 0);
        if (const u32 hr = check_cookie(ec, false); hr != S_OK_) return hr;
        i32 at = 0;
        if (slot == slot::ITfContext_GetEnd) {
            Scratch end(t, m, 4);
            if (!end.ok()) return E_OUTOFMEMORY_;
            if (const u32 hr = store_call(t, m, Store::GetEndACP, {end.at()}); failed(hr)) return hr;
            at = static_cast<i32>(end.u32_at());
        }
        return create_range(t, m, at, at, out);
    }
    case slot::ITfContext_GetActiveView: {
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return E_INVALIDARG_;
        (void)m.write_ptr(out, 0);
        if (disconnected) return TF_E_DISCONNECTED_;
        auto view = t.make<View>(m, {Iface::ITfContextView});
        if (!view) return E_OUTOFMEMORY_;
        ++refs;
        view->context = std::static_pointer_cast<Context>(shared_from_this());
        if (store_ready()) view->view_cookie = active_view(t, m).value_or(0);
        return t.give(m, view, Iface::ITfContextView, out);
    }
    case slot::ITfContext_EnumViews:
        return disconnected ? TF_E_DISCONNECTED_ : E_NOTIMPL_;  // Windows' own answer
    case slot::ITfContext_GetStatus: return get_status(t, m);
    case slot::ITfContext_GetProperty: {
        const auto id = read_guid(m, m.arg_ptr(1));
        const GuestAddr out = m.arg_ptr(2);
        if (!id || out == 0) return E_INVALIDARG_;
        (void)m.write_ptr(out, 0);
        if (disconnected) return TF_E_DISCONNECTED_;
        auto p = t.make<Property>(m, {Iface::ITfProperty, Iface::ITfSource});
        if (!p) return E_OUTOFMEMORY_;
        ++refs;
        p->context = std::static_pointer_cast<Context>(shared_from_this());
        p->types = {*id};
        if (std::none_of(properties.begin(), properties.end(), [&](const Guid& g) { return same(g, *id); })) {
            properties.push_back(*id);
        }
        return t.give(m, p, Iface::ITfProperty, out);
    }
    case slot::ITfContext_GetAppProperty: return app_property(t, m);
    case slot::ITfContext_TrackProperties: return track_properties(t, m);
    case slot::ITfContext_EnumProperties: {
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return E_INVALIDARG_;
        (void)m.write_ptr(out, 0);
        if (disconnected) return TF_E_DISCONNECTED_;
        // The properties somebody asked this context for.
        std::vector<ObjectPtr> made;
        std::vector<GuestAddr> list;
        for (const Guid& id : properties) {
            auto p = t.make<Property>(m, {Iface::ITfProperty, Iface::ITfSource});
            if (!p) break;
            ++refs;
            p->context = std::static_pointer_cast<Context>(shared_from_this());
            p->types = {id};
            made.push_back(p);
            list.push_back(p->block);
        }
        const u32 hr = t.give_enumerator(m, Iface::IEnumTfProperties, std::move(list), out);
        for (const auto& p : made) (void)t.release(m, p);
        return hr;
    }
    case slot::ITfContext_GetDocumentMgr: {
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return E_INVALIDARG_;
        (void)m.write_ptr(out, 0);
        const auto doc = document.lock();
        if (!doc) return S_FALSE_;
        ++doc->refs;
        return t.give(m, doc, Iface::ITfDocumentMgr, out);
    }
    case slot::ITfContext_CreateRangeBackup: {
        const GuestAddr out = m.arg_ptr(3);
        if (out == 0) return E_INVALIDARG_;
        (void)m.write_ptr(out, 0);
        if (const u32 hr = check_cookie(m.arg32(1), false); hr != S_OK_) return hr;
        unimplemented("ITfContext::CreateRangeBackup");
        return E_FAIL_;
    }
    default: return E_NOTIMPL_;
    }
}

u32 Context::composition(Tsf& t, Marshaler& m, u32 slot) {
    // Without a text service no composition ever exists.
    switch (slot) {
    case slot::ITfContextComposition_EnumCompositions:
    case slot::ITfContextComposition_FindComposition: {
        const bool find = slot == slot::ITfContextComposition_FindComposition;
        const GuestAddr out = m.arg_ptr(find ? 3 : 1);
        if (out == 0) return E_INVALIDARG_;
        const u32 ec = m.arg32(1);
        (void)m.write_ptr(out, 0);
        if (disconnected) return TF_E_DISCONNECTED_;
        if (find) if (const u32 hr = check_cookie(ec, false); hr != S_OK_) return hr;
        return t.give_enumerator(m, Iface::IEnumITfCompositionView, {}, out);
    }
    case slot::ITfContextComposition_StartComposition:
    case slot::ITfContextComposition_TakeOwnership: {
        const GuestAddr out = m.arg_ptr(4);
        if (out == 0) return E_INVALIDARG_;
        const u32 ec = m.arg32(1);
        (void)m.write_ptr(out, 0);
        if (const u32 hr = check_cookie(ec, true); hr != S_OK_) return hr;
        unimplemented("ITfContextComposition: starting a composition");
        return E_FAIL_;
    }
    case slot::ITfContextOwnerCompositionServices_TerminateComposition:
        if (disconnected) return TF_E_DISCONNECTED_;
        return m.arg_ptr(1) == 0 ? S_OK_ : E_INVALIDARG_;
    default: return E_NOTIMPL_;
    }
}

u32 Context::insert_at_selection(Tsf& t, Marshaler& m, u32 slot) {
    constexpr u32 kNoQuery = 1, kQueryOnly = 2;  // TF_IAS_*
    const u32 ec = m.arg32(1), flags = m.arg32(2);
    if (slot == slot::ITfInsertAtSelection_InsertEmbeddedAtSelection) {
        const GuestAddr out = m.arg_ptr(4);
        if (out != 0) (void)m.write_ptr(out, 0);
        if (const u32 hr = check_cookie(ec, true); hr != S_OK_) return hr;
        unimplemented("ITfInsertAtSelection::InsertEmbeddedAtSelection");
        return E_FAIL_;
    }
    const GuestAddr text = m.arg_ptr(3), out = m.arg_ptr(5);
    i32 count = static_cast<i32>(m.arg32(4));
    const bool query = (flags & kQueryOnly) != 0;
    if (query && (flags & kNoQuery) != 0) return E_INVALIDARG_;
    if (out == 0 && (flags & kNoQuery) == 0) return E_INVALIDARG_;
    if (text == 0 && count != 0 && !query) return E_INVALIDARG_;
    if (out != 0) (void)m.write_ptr(out, 0);
    if (const u32 hr = check_cookie(ec, !query); hr != S_OK_) return hr;
    if (!query) {
        unimplemented("ITfInsertAtSelection::InsertTextAtSelection: inserting text");
        return E_FAIL_;
    }
    if (count < 0) for (count = 0; text != 0 && m.read_u16(text + static_cast<GuestAddr>(count) * 2).value_or(0) != 0;) ++count;
    Scratch s(t, m, 20);  // start, end, TS_TEXTCHANGE
    if (!s.ok()) return E_OUTOFMEMORY_;
    const u32 hr = store_call(t, m, Store::InsertTextAtSelection,
                              {kQueryOnly, text, static_cast<u32>(count), s.at(), s.at(4), s.at(8)});
    if (failed(hr)) return hr;
    return create_range(t, m, static_cast<i32>(s.u32_at()), static_cast<i32>(s.u32_at(4)), out);
}

u32 Context::source_single(Tsf& t, Marshaler& m, u32 slot) {
    const auto iid = read_guid(m, m.arg_ptr(2));
    const auto tm = manager.lock();
    if (!iid || !tm || !tm->owns_client(m.arg32(1)) || !same(*iid, iid_of(Called::ITfCleanupContextSink))) return E_INVALIDARG_;
    if (slot == slot::ITfSourceSingle_AdviseSingleSink) {
        const GuestAddr punk = m.arg_ptr(3);
        if (punk == 0) return E_INVALIDARG_;
        if (cleanup_sink != 0) return CONNECT_E_ADVISELIMIT_;
        cleanup_sink = t.query_guest(m, punk, *iid);
        return cleanup_sink != 0 ? S_OK_ : E_FAIL_;
    }
    if (cleanup_sink == 0) return CONNECT_E_NOCONNECTION_;
    t.release_ptr(m, std::exchange(cleanup_sink, 0));
    return S_OK_;
}

namespace {

u32 query_service(Marshaler& m) {
    if (const GuestAddr out = m.arg_ptr(3); out != 0) (void)m.write_ptr(out, 0);
    unimplemented("IServiceProvider::QueryService");
    return E_NOINTERFACE_;
}

u32 mouse_tracker(Marshaler& m, u32 slot) {
    if (slot == slot::ITfMouseTracker_UnadviseMouseSink) return CONNECT_E_NOCONNECTION_;
    if (const GuestAddr cookie = m.arg_ptr(3); cookie != 0) (void)m.write_u32(cookie, 0xFFFFFFFFu);
    unimplemented("ITfMouseTracker::AdviseMouseSink");
    return E_FAIL_;
}

} // namespace

u32 Context::call(Tsf& t, Marshaler& m, Iface iface, u32 slot) {
    switch (iface) {
    case Iface::ITfContext: return context(t, m, slot);
    case Iface::ITfContextComposition:
    case Iface::ITfContextOwnerCompositionServices: return composition(t, m, slot);
    case Iface::ITfInsertAtSelection: return insert_at_selection(t, m, slot);
    case Iface::ITfMouseTracker: return mouse_tracker(m, slot);
    case Iface::ITfCompartmentMgr: return compartments.call(t, m, slot);
    case Iface::ITfSourceSingle: return source_single(t, m, slot);
    case Iface::IServiceProvider: return query_service(m);
    case Iface::ITfSource: {
        constexpr Called accepted[] = {Called::ITfTextEditSink, Called::ITfTextLayoutSink, Called::ITfStatusSink,
                                       Called::ITfEditTransactionSink, Called::ITfContextOwner,
                                       Called::ITfContextKeyEventSink};
        return slot == slot::ITfSource_AdviseSink ? sinks.advise(t, m, accepted) : sinks.unadvise(t, m);
    }
    case Iface::ITfQueryEmbedded: {
        const GuestAddr service = m.arg_ptr(1), format = m.arg_ptr(2), out = m.arg_ptr(3);
        if (out == 0) return E_INVALIDARG_;
        (void)m.write_u32(out, 0);
        if (disconnected) return TF_E_DISCONNECTED_;
        if (!store_ready()) return S_OK_;
        return store_call(t, m, Store::QueryInsertEmbedded, {service, format, out});
    }
    case Iface::ITfContextOwnerServices: {
        // Measured on a popped context: S_OK, and nobody is told.
        if (disconnected) return slot == slot::ITfContextOwnerServices_OnAttributeChange ? S_OK_ : TF_E_DISCONNECTED_;
        const u32 arg = m.arg32(1);
        switch (slot) {
        case slot::ITfContextOwnerServices_OnLayoutChange: notify_layout(t, m, *this); return S_OK_;
        case slot::ITfContextOwnerServices_OnStatusChange: notify_status(t, m, *this, arg); return S_OK_;
        case slot::ITfContextOwnerServices_OnAttributeChange: notify_edit(t, m, *this, false); return S_OK_;
        default: return context_services(t, m, *this, slot - slot::ITfContextOwnerServices_Serialize);
        }
    }
    default: return E_NOTIMPL_;
    }
}

// ---- ITextStoreACPSink -------------------------------------------------------

u32 StoreSink::call(Tsf& t, Marshaler& m, Iface iface, u32 slot) {
    if (iface == Iface::IServiceProvider) return query_service(m);
    if (iface == Iface::ITfMouseTrackerACP) return mouse_tracker(m, slot);
    const auto c = context.lock();
    if (!c || !c->store_ready()) return TF_E_DISCONNECTED_;
    if (iface == Iface::ITextStoreACPServices) {
        return context_services(t, m, *c, slot - slot::ITextStoreACPServices_Serialize);
    }
    const u32 first = m.arg32(1);
    switch (slot) {
    case slot::ITextStoreACPSink_OnTextChange:
        if (m.arg_ptr(2) == 0) return E_INVALIDARG_;
        [[fallthrough]];
    case slot::ITextStoreACPSink_OnSelectionChange:
        // Learn: TS_E_NOLOCK while the manager holds a lock on the document.
        if (c->lock != 0) return TF_E_NOLOCK_;
        notify_edit(t, m, *c, slot == slot::ITextStoreACPSink_OnSelectionChange);
        return S_OK_;
    case slot::ITextStoreACPSink_OnLayoutChange: notify_layout(t, m, *c); return S_OK_;
    case slot::ITextStoreACPSink_OnStatusChange: notify_status(t, m, *c, first); return S_OK_;
    case slot::ITextStoreACPSink_OnLockGranted: return c->lock_granted(t, m, first);
    case slot::ITextStoreACPSink_OnStartEditTransaction:
    case slot::ITextStoreACPSink_OnEndEditTransaction:
        // ITfEditTransactionSink: OnStartEditTransaction 3, OnEndEditTransaction 4.
        c->sinks.notify(t, m, Called::ITfEditTransactionSink,
                        slot == slot::ITextStoreACPSink_OnStartEditTransaction ? 3 : 4, {c->block});
        return S_OK_;
    default: return S_OK_;  // OnAttrsChange: no attributes are tracked
    }
}

// ---- views -------------------------------------------------------------------

void ContextPart::closing(Tsf& t, Marshaler& m) {
    if (const auto c = std::exchange(context, nullptr)) (void)t.release(m, c);
}

u32 View::call(Tsf& t, Marshaler& m, Iface, u32 slot) {
    Context& c = *context;
    if (c.disconnected) return TF_E_DISCONNECTED_;
    switch (slot) {
    case slot::ITfContextView_GetScreenExt:
    case slot::ITfContextView_GetWnd: {
        const bool wnd = slot == slot::ITfContextView_GetWnd;
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return E_INVALIDARG_;
        if (wnd) (void)m.write_ptr(out, 0);
        else for (u32 i = 0; i < 16; i += 4) (void)m.write_u32(out + i, 0);
        if (c.store_ready()) {
            if (wnd && !c.store_has_window) return E_NOTIMPL_;
            return c.store_call(t, m, wnd ? Store::GetWnd : Store::GetScreenExt, {view_cookie, out});
        }
        const GuestAddr owner = c.sinks.first(Called::ITfContextOwner);
        if (owner == 0) return E_FAIL_;
        return t.call_slot(m, owner, wnd ? 7 : 5, {out});  // ITfContextOwner::GetWnd, GetScreenExt
    }
    case slot::ITfContextView_GetTextExt: {
        const u32 ec = m.arg32(1);
        const auto range = t.find_as<Range>(m.arg_ptr(2));
        const GuestAddr rect = m.arg_ptr(3), clipped = m.arg_ptr(4);
        if (rect == 0 || clipped == 0 || !range) return E_INVALIDARG_;
        for (u32 i = 0; i < 16; i += 4) (void)m.write_u32(rect + i, 0);
        (void)m.write_u32(clipped, 0);
        if (const u32 hr = c.check_cookie(ec, false); hr != S_OK_) return hr;
        return c.store_call(t, m, Store::GetTextExt, {view_cookie, sx(range->start), sx(range->end), rect, clipped});
    }
    case slot::ITfContextView_GetRangeFromPoint: {
        const u32 ec = m.arg32(1), flags = m.arg32(3);
        const GuestAddr point = m.arg_ptr(2), out = m.arg_ptr(4);
        if (point == 0 || out == 0) return E_INVALIDARG_;
        (void)m.write_ptr(out, 0);
        if (const u32 hr = c.check_cookie(ec, false); hr != S_OK_) return hr;
        Scratch acp(t, m, 4);
        if (!acp.ok()) return E_OUTOFMEMORY_;
        if (const u32 hr = c.store_call(t, m, Store::GetACPFromPoint, {view_cookie, point, flags, acp.at()}); failed(hr)) return hr;
        const i32 at = static_cast<i32>(acp.u32_at());
        return c.create_range(t, m, at, at, out);
    }
    default: return E_NOTIMPL_;
    }
}

// ---- ranges ------------------------------------------------------------------

u32 Range::shift(Tsf& t, Marshaler& m, bool move_start) {
    const u32 ec = m.arg32(1);
    const i32 want = static_cast<i32>(m.arg32(2));
    const GuestAddr moved_out = m.arg_ptr(3), halt = m.arg_ptr(4);
    if (moved_out == 0) return E_INVALIDARG_;
    (void)m.write_u32(moved_out, 0);
    if (const u32 hr = context->check_cookie(ec, false); hr != S_OK_) return hr;
    // TF_HALTCOND {pHaltRange, aHaltPos, dwFlags}
    std::optional<i32> stop;
    bool stop_at_object = false;
    if (halt != 0) {
        const GuestAddr p = pointer_size(m);
        const GuestAddr other = static_cast<GuestAddr>(m.read_ptr(halt).value_or(0));
        if (other != 0) {
            const auto r = t.find_as<Range>(other);
            if (!r || r->context != context) return E_INVALIDARG_;
            stop = m.read_u32(halt + p).value_or(0) == 0 ? r->start : r->end;
        }
        stop_at_object = (m.read_u32(halt + p + 4).value_or(0) & 1u) != 0;  // TF_HF_OBJECT
    }
    i32& anchor = move_start ? start : end;
    const i32 from = anchor;
    i32 to = from, moved = 0;
    if (want > 0) {
        std::vector<u16> text;
        const i32 limit = stop && *stop >= from ? *stop : -1;
        if (limit != from) {
            const u32 hr = context->read_text(t, m, from, limit, static_cast<u32>(want), text, to, stop_at_object);
            if (failed(hr)) return hr;
        }
        moved = static_cast<i32>(text.size());
    } else if (want < 0) {
        const i32 limit = stop && *stop <= from ? *stop : 0;
        to = static_cast<i32>(std::max<i64>(limit, static_cast<i64>(from) + want));
        if (stop_at_object && to < from) {
            std::vector<u16> text;
            i32 next = 0;
            if (const u32 hr = context->read_text(t, m, to, from, static_cast<u32>(from - to), text, next); failed(hr)) return hr;
            for (usize i = text.size(); i-- > 0;) {
                if (text[i] == kEmbeddedCharacter) { to += static_cast<i32>(i) + 1; break; }
            }
        }
        moved = to - from;
    }
    anchor = to;
    // One end pushes the other along.
    if (start > end) (move_start ? end : start) = to;
    (void)m.write_u32(moved_out, static_cast<u32>(moved));
    return S_OK_;
}

u32 Range::get_text(Tsf& t, Marshaler& m) {
    constexpr u32 kMoveStart = 1, kIgnoreEnd = 2;  // TF_TF_*
    const u32 ec = m.arg32(1), flags = m.arg32(2), room = m.arg32(4);
    const GuestAddr out = m.arg_ptr(3), count = m.arg_ptr(5);
    if (count == 0 || (out == 0 && room != 0)) return E_INVALIDARG_;
    (void)m.write_u32(count, 0);
    if (const u32 hr = context->check_cookie(ec, false); hr != S_OK_) return hr;
    std::vector<u16> text;
    i32 next = start;
    if ((flags & kIgnoreEnd) != 0 || start < end) {
        const u32 hr = context->read_text(t, m, start, (flags & kIgnoreEnd) != 0 ? -1 : end, room, text, next);
        if (failed(hr)) return hr;
    }
    for (usize i = 0; i < text.size(); ++i) (void)m.write_u16(out + i * 2, text[i]);
    (void)m.write_u32(count, static_cast<u32>(text.size()));
    if ((flags & kMoveStart) != 0) {
        start = next;
        end = std::max(end, start);
    }
    return S_OK_;
}

u32 Range::call(Tsf& t, Marshaler& m, Iface iface, u32 slot) {
    if (iface == Iface::ITfSource) {
        return slot == slot::ITfSource_AdviseSink ? sinks.advise(t, m, {}) : sinks.unadvise(t, m);
    }
    Context& c = *context;
    const u32 ec = m.arg32(1);
    switch (slot) {
    case slot::ITfRange_GetText: return get_text(t, m);
    case slot::ITfRange_ShiftStart: return shift(t, m, true);
    case slot::ITfRange_ShiftEnd: return shift(t, m, false);
    case slot::ITfRange_ShiftStartToRange:
    case slot::ITfRange_ShiftEndToRange: {
        const auto r = t.find_as<Range>(m.arg_ptr(2));
        const u32 anchor = m.arg32(3);
        if (!r || r->context != context) return E_INVALIDARG_;
        if (const u32 hr = c.check_cookie(ec, false); hr != S_OK_) return hr;
        const i32 to = anchor == 0 ? r->start : r->end;
        if (slot == slot::ITfRange_ShiftStartToRange) {
            start = to;
            end = std::max(end, to);
        } else {
            end = to;
            start = std::min(start, to);
        }
        return S_OK_;
    }
    case slot::ITfRange_ShiftStartRegion:
    case slot::ITfRange_ShiftEndRegion: {
        const GuestAddr out = m.arg_ptr(3);
        if (out == 0) return E_INVALIDARG_;
        (void)m.write_u32(out, 0);
        if (const u32 hr = c.check_cookie(ec, false); hr != S_OK_) return hr;
        (void)m.write_u32(out, 1);  // a text store by position has no regions
        return S_OK_;
    }
    case slot::ITfRange_IsEmpty: {
        const GuestAddr out = m.arg_ptr(2);
        if (out == 0) return E_INVALIDARG_;
        (void)m.write_u32(out, 0);
        if (const u32 hr = c.check_cookie(ec, false); hr != S_OK_) return hr;
        (void)m.write_u32(out, start == end ? 1u : 0u);
        return S_OK_;
    }
    case slot::ITfRange_Collapse: {
        const u32 anchor = m.arg32(2);
        if (const u32 hr = c.check_cookie(ec, false); hr != S_OK_) return hr;
        (anchor == 0 ? end : start) = anchor == 0 ? start : end;
        return S_OK_;
    }
    case slot::ITfRange_IsEqualStart:
    case slot::ITfRange_IsEqualEnd:
    case slot::ITfRange_CompareStart:
    case slot::ITfRange_CompareEnd: {
        const auto r = t.find_as<Range>(m.arg_ptr(2));
        const u32 anchor = m.arg32(3);
        const GuestAddr out = m.arg_ptr(4);
        if (out == 0) return E_INVALIDARG_;
        (void)m.write_u32(out, 0);
        if (!r || r->context != context) return E_INVALIDARG_;
        if (const u32 hr = c.check_cookie(ec, false); hr != S_OK_) return hr;
        const bool from_start = slot == slot::ITfRange_IsEqualStart || slot == slot::ITfRange_CompareStart;
        const i32 mine = from_start ? start : end, theirs = anchor == 0 ? r->start : r->end;
        const bool equality = slot == slot::ITfRange_IsEqualStart || slot == slot::ITfRange_IsEqualEnd;
        const i32 order = mine < theirs ? -1 : mine > theirs ? 1 : 0;
        (void)m.write_u32(out, equality ? static_cast<u32>(order == 0) : static_cast<u32>(order));
        return S_OK_;
    }
    case slot::ITfRange_AdjustForInsert: {
        const u32 count = m.arg32(2);
        const GuestAddr out = m.arg_ptr(3);
        if (out == 0) return E_INVALIDARG_;
        (void)m.write_u32(out, 0);
        if (const u32 hr = c.check_cookie(ec, false); hr != S_OK_) return hr;
        Scratch s(t, m, 8);
        if (!s.ok()) return E_OUTOFMEMORY_;
        if (const u32 hr = c.store_call(t, m, Store::QueryInsert, {sx(start), sx(end), count, s.at(), s.at(4)}); failed(hr)) return hr;
        const i32 from = static_cast<i32>(s.u32_at()), to = static_cast<i32>(s.u32_at(4));
        if (from < 0 || to < from) return S_OK_;  // the store takes no text there
        start = from;
        end = to;
        (void)m.write_u32(out, 1);
        return S_OK_;
    }
    case slot::ITfRange_GetGravity: {
        const GuestAddr a = m.arg_ptr(1), b = m.arg_ptr(2);
        if (a == 0 || b == 0) return E_INVALIDARG_;
        (void)m.write_u32(a, start_gravity);
        (void)m.write_u32(b, end_gravity);
        return S_OK_;
    }
    case slot::ITfRange_SetGravity: {
        const u32 a = m.arg32(2), b = m.arg32(3);
        if (const u32 hr = c.check_cookie(ec, false); hr != S_OK_) return hr;
        if (a > 1 || b > 1) return E_INVALIDARG_;
        start_gravity = a;
        end_gravity = b;
        return S_OK_;
    }
    case slot::ITfRange_Clone: {
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return E_INVALIDARG_;
        const u32 hr = c.create_range(t, m, start, end, out);
        if (hr == S_OK_) {
            const auto copy = t.find_as<Range>(static_cast<GuestAddr>(m.read_ptr(out).value_or(0)));
            if (copy) {
                copy->start_gravity = start_gravity;
                copy->end_gravity = end_gravity;
            }
        }
        return hr;
    }
    case slot::ITfRange_GetContext: {
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return E_INVALIDARG_;
        ++c.refs;
        return t.give(m, context, Iface::ITfContext, out);
    }
    case slot::ITfRangeACP_GetExtent: {
        const GuestAddr a = m.arg_ptr(1), b = m.arg_ptr(2);
        if (a == 0 || b == 0) return E_INVALIDARG_;
        (void)m.write_u32(a, static_cast<u32>(start));
        (void)m.write_u32(b, static_cast<u32>(end - start));
        return S_OK_;
    }
    case slot::ITfRangeACP_SetExtent: {
        const i32 a = static_cast<i32>(m.arg32(1)), n = static_cast<i32>(m.arg32(2));
        if (a < 0 || n < 0) return E_INVALIDARG_;
        start = a;
        end = a + n;
        return S_OK_;
    }
    case slot::ITfRange_InsertEmbedded:
        if (m.arg_ptr(3) == 0) return E_INVALIDARG_;
        [[fallthrough]];
    case slot::ITfRange_SetText: {
        if (const u32 hr = c.check_cookie(ec, true); hr != S_OK_) return hr;
        unimplemented("ITfRange: writing text");
        return E_FAIL_;
    }
    case slot::ITfRange_GetFormattedText:
    case slot::ITfRange_GetEmbedded: {
        const GuestAddr out = m.arg_ptr(slot == slot::ITfRange_GetFormattedText ? 2 : 4);
        if (out == 0) return E_INVALIDARG_;
        (void)m.write_ptr(out, 0);
        if (const u32 hr = c.check_cookie(ec, false); hr != S_OK_) return hr;
        unimplemented("ITfRange: formatted text and embedded objects");
        return E_FAIL_;
    }
    default: return E_NOTIMPL_;
    }
}

// ---- properties --------------------------------------------------------------

u32 Property::call(Tsf& t, Marshaler& m, Iface iface, u32 slot) {
    if (iface == Iface::ITfSource) {
        return slot == slot::ITfSource_AdviseSink ? sinks.advise(t, m, {}) : sinks.unadvise(t, m);
    }
    // Only text services set properties, so every one is empty.
    Context& c = *context;
    const u32 ec = m.arg32(1);
    switch (slot) {
    case slot::ITfReadOnlyProperty_GetType: {
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return E_INVALIDARG_;
        if (tracked) return E_NOTIMPL_;  // Windows' own answer
        write_guid(m, out, types.front());
        return S_OK_;
    }
    case slot::ITfReadOnlyProperty_EnumRanges: {
        const GuestAddr out = m.arg_ptr(2);
        if (out == 0) return E_INVALIDARG_;
        (void)m.write_ptr(out, 0);
        if (const u32 hr = c.check_cookie(ec, false); hr != S_OK_) return hr;
        return t.give_enumerator(m, Iface::IEnumTfRanges, {}, out);
    }
    case slot::ITfReadOnlyProperty_GetValue: {
        const auto range = t.find_as<Range>(m.arg_ptr(2));
        const GuestAddr out = m.arg_ptr(3);
        if (out == 0) return E_INVALIDARG_;
        write_empty_variant(m, out);
        if (!range) return E_INVALIDARG_;
        if (const u32 hr = c.check_cookie(ec, false); hr != S_OK_) return hr;
        if (!tracked) return S_FALSE_;
        // VT_UNKNOWN: an IEnumTfPropertyValue of TF_PROPERTYVAL {guidId, varValue}
        std::vector<std::vector<u8>> blocks;
        const u32 bytes = static_cast<u32>(sizeof(Guid) + variant_size(m));
        for (const Guid& id : types) {
            std::vector<u8> block(bytes);
            std::memcpy(block.data(), &id, sizeof(Guid));
            blocks.push_back(std::move(block));
        }
        const u32 hr = t.give_enumerator(m, Iface::IEnumTfPropertyValue, bytes, std::move(blocks), out + 8);
        if (hr == S_OK_) (void)m.write_u16(out, 13 /* VT_UNKNOWN */);
        return hr;
    }
    case slot::ITfReadOnlyProperty_GetContext: {
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return E_INVALIDARG_;
        ++c.refs;
        return t.give(m, context, Iface::ITfContext, out);
    }
    case slot::ITfProperty_FindRange: {
        const GuestAddr out = m.arg_ptr(3);
        if (out == 0) return E_INVALIDARG_;
        (void)m.write_ptr(out, 0);
        if (const u32 hr = c.check_cookie(ec, false); hr != S_OK_) return hr;
        return S_FALSE_;
    }
    case slot::ITfProperty_Clear:
        return c.check_cookie(ec, true);  // S_OK: nothing to clear
    default: {  // SetValueStore, SetValue
        if (const u32 hr = c.check_cookie(ec, true); hr != S_OK_) return hr;
        unimplemented("ITfProperty: setting a property");
        return E_FAIL_;
    }
    }
}

} // namespace tsf
} // namespace vitreo::winapi::msctf
