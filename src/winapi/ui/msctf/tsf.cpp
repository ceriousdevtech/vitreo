// SPDX-License-Identifier: LGPL-2.1-only
/// @file tsf.cpp
/// @brief msctf's text services objects: identity, references, sinks,
/// enumerators, compartments, class creation and the TF_* exports.
/// Measured rows: tests/oracle_data/msctf_tsf_probe{32,64}.expected.

#include "tsf_internal.hpp"

#include <cstdio>
#include <cstring>
#include <set>

namespace vitreo::winapi::inline msctf {

using namespace tsf;

namespace tsf {

namespace {

constexpr Guid kIids[] = {
#define TSF_INTERFACE(name, base, d1, d2, d3, ...) Guid{d1, d2, d3, {__VA_ARGS__}},
#include "tsf_interfaces.inc"
#undef TSF_INTERFACE
};
constexpr Iface kBases[] = {
#define TSF_INTERFACE(name, base, ...) Iface::base,
#include "tsf_interfaces.inc"
#undef TSF_INTERFACE
};
constexpr Guid kCalledIids[] = {
#define TSF_CALLED(name, d1, d2, d3, ...) Guid{d1, d2, d3, {__VA_ARGS__}},
#include "tsf_interfaces.inc"
#undef TSF_CALLED
};
struct MethodRow {
    Iface iface;
    const char* iface_name;
    const char* method;
    u32 slot;
    u16 stdcall_bytes;
};
constexpr MethodRow kMethods[] = {
#define TSF_METHOD(iface, method, index, bytes) {Iface::iface, #iface, #method, index, bytes},
#include "tsf_interfaces.inc"
#undef TSF_METHOD
};

/// How many slots @p iface's base has; those use the base's thunks.
u32 inherited_slots(Iface iface) {
    if (iface == Iface::IUnknown) return 0;
    const Iface base = kBases[static_cast<usize>(iface)];
    u32 n = 0;
    for (const auto& row : kMethods) n += row.iface == base;
    return n;
}

std::string method_export(const MethodRow& row) {
    return std::string("Vitreo_") + row.iface_name + "_" + row.method;
}

/// The thunk behind @p iface's slot: its own or an inherited one.
const MethodRow* row_of(Iface iface, u32 slot) {
    while (slot < inherited_slots(iface)) iface = kBases[static_cast<usize>(iface)];
    for (const auto& row : kMethods) {
        if (row.iface == iface && row.slot == slot) return &row;
    }
    return nullptr;
}

} // namespace

const Guid& iid_of(Iface iface) { return kIids[static_cast<usize>(iface)]; }
const Guid& iid_of(Called iface) { return kCalledIids[static_cast<usize>(iface)]; }

bool same(const Guid& a, const Guid& b) { return std::memcmp(&a, &b, sizeof(Guid)) == 0; }

void unimplemented(const char* what) {
    static std::mutex mutex;
    static std::set<std::string> reported;
    std::lock_guard lock(mutex);
    if (reported.insert(what).second) std::fprintf(stderr, "[vitreo] UNIMPLEMENTED msctf!%s\n", what);
}

std::optional<Guid> read_guid(Marshaler& m, GuestAddr at) {
    if (at == 0) return std::nullopt;
    auto g = m.read_struct<Guid>(at);
    if (g.is_err()) return std::nullopt;
    return g.value();
}
void write_guid(Marshaler& m, GuestAddr at, const Guid& g) { (void)m.write_struct(at, g); }

void write_empty_variant(Marshaler& m, GuestAddr at) {
    for (GuestAddr i = 0; i < variant_size(m); i += 4) (void)m.write_u32(at + i, 0);
}

Scratch::Scratch(Tsf& t, Marshaler& m, u32 bytes)
    : m_tsf(t), m_marshaler(m), m_addr(t.com.co_task_mem_alloc_guest(bytes)) {
    if (m_addr == 0) return;
    const std::vector<Byte> zeros(bytes);
    (void)m.memory().write_bytes(m_addr, zeros.data(), zeros.size());
}
Scratch::~Scratch() { if (m_addr != 0) m_tsf.com.co_task_mem_free_guest(m_addr); }
u32 Scratch::u32_at(u32 offset) const { return m_marshaler.read_u32(m_addr + offset).value_or(0); }
GuestAddr Scratch::ptr_at(u32 offset) const {
    return static_cast<GuestAddr>(m_marshaler.read_ptr(m_addr + offset).value_or(0));
}

// ---- sinks ------------------------------------------------------------------

u32 Sinks::advise(Tsf& t, Marshaler& m, std::span<const Called> accepted) {
    const auto iid = read_guid(m, m.arg_ptr(1));
    const GuestAddr punk = m.arg_ptr(2), cookie_out = m.arg_ptr(3);
    if (!iid || punk == 0 || cookie_out == 0) return E_INVALIDARG_;
    // Every refusal leaves TF_INVALID_COOKIE.
    (void)m.write_u32(cookie_out, 0xFFFFFFFFu);
    for (const Called kind : accepted) {
        if (!same(*iid, iid_of(kind))) continue;
        const GuestAddr sink = t.query_guest(m, punk, *iid);
        if (sink == 0) return E_FAIL_;
        const u32 cookie = t.next_id++;
        m_entries.push_back({cookie, kind, sink});
        (void)m.write_u32(cookie_out, cookie);
        return S_OK_;
    }
    return CONNECT_E_CANNOTCONNECT_;
}

u32 Sinks::unadvise(Tsf& t, Marshaler& m) {
    const u32 cookie = m.arg32(1);
    if (cookie == 0xFFFFFFFFu) return E_INVALIDARG_;
    for (auto it = m_entries.begin(); it != m_entries.end(); ++it) {
        if (it->cookie != cookie) continue;
        const GuestAddr sink = it->sink;
        m_entries.erase(it);
        t.release_ptr(m, sink);
        return S_OK_;
    }
    return CONNECT_E_NOCONNECTION_;
}

void Sinks::notify(Tsf& t, Marshaler& m, Called kind, u32 slot, std::vector<u64> args) {
    args.insert(args.begin(), 0);
    // A sink may advise or unadvise from inside the call.
    const auto entries = m_entries;
    for (const Entry& e : entries) {
        if (e.kind != kind) continue;
        bool still = false;
        for (const Entry& now : m_entries) still = still || now.cookie == e.cookie;
        if (!still) continue;
        t.add_ref(m, e.sink);
        args[0] = e.sink;
        (void)t.com.call_guest_slot(m, e.sink, slot, args.data(), args.size());
        t.release_ptr(m, e.sink);
    }
}

GuestAddr Sinks::first(Called kind) const {
    for (const Entry& e : m_entries) if (e.kind == kind) return e.sink;
    return 0;
}

void Sinks::clear(Tsf& t, Marshaler& m) {
    auto entries = std::move(m_entries);
    m_entries.clear();
    for (const Entry& e : entries) t.release_ptr(m, e.sink);
}

// ---- compartments -----------------------------------------------------------

u32 Compartments::call(Tsf& t, Marshaler& m, u32 slot) {
    const auto item = [&](const Guid& id) {
        for (auto it = m_items.begin(); it != m_items.end(); ++it) if (same((*it)->id, id)) return it;
        return m_items.end();
    };
    switch (slot) {
    case slot::ITfCompartmentMgr_GetCompartment: {
        const auto id = read_guid(m, m.arg_ptr(1));
        const GuestAddr out = m.arg_ptr(2);
        if (!id || out == 0) return E_INVALIDARG_;
        auto it = item(*id);
        if (it == m_items.end()) {
            auto fresh = t.make<Compartment>(m, {Iface::ITfCompartment, Iface::ITfSource});
            if (!fresh) return E_OUTOFMEMORY_;
            fresh->id = *id;
            fresh->global = m_global;
            it = m_items.insert(m_items.end(), fresh);  // the set keeps the first reference
        }
        ++(*it)->refs;
        return t.give(m, *it, Iface::ITfCompartment, out);
    }
    case slot::ITfCompartmentMgr_ClearCompartment: {
        // The client id is not checked.
        const auto id = read_guid(m, m.arg_ptr(2));
        if (!id) return E_INVALIDARG_;
        const auto it = item(*id);
        if (it == m_items.end()) return CONNECT_E_NOCONNECTION_;
        const auto gone = *it;
        m_items.erase(it);
        gone->cleared = true;
        gone->set_empty(t, m);
        (void)t.release(m, gone);
        return S_OK_;
    }
    case slot::ITfCompartmentMgr_EnumCompartments: {
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return E_INVALIDARG_;
        std::vector<std::vector<u8>> blocks;
        for (const auto& c : m_items) {
            if (!c->was_set) continue;  // one that was only fetched is not listed
            std::vector<u8> bytes(sizeof(Guid));
            std::memcpy(bytes.data(), &c->id, sizeof(Guid));
            blocks.push_back(std::move(bytes));
        }
        return t.give_enumerator(m, Iface::IEnumGUID, sizeof(Guid), std::move(blocks), out);
    }
    default: return E_NOTIMPL_;
    }
}

void Compartments::clear(Tsf& t, Marshaler& m) {
    auto items = std::move(m_items);
    m_items.clear();
    for (const auto& c : items) {
        c->cleared = true;
        (void)t.release(m, c);
    }
}

namespace {
constexpr u16 VT_EMPTY_ = 0, VT_I4_ = 3, VT_BSTR_ = 8, VT_UNKNOWN_ = 13;
}

void Compartment::set_empty(Tsf& t, Marshaler& m) {
    vt = VT_EMPTY_;
    text.clear();
    const GuestAddr held = std::exchange(object, 0);
    if (held != 0) t.release_ptr(m, held);
}

void Compartment::closing(Tsf& t, Marshaler& m) {
    set_empty(t, m);
    sinks.clear(t, m);
}

u32 Compartment::call(Tsf& t, Marshaler& m, Iface iface, u32 slot) {
    if (iface == Iface::ITfSource) {
        constexpr Called accepted[] = {Called::ITfCompartmentEventSink};
        return slot == slot::ITfSource_AdviseSink ? sinks.advise(t, m, accepted) : sinks.unadvise(t, m);
    }
    if (slot == slot::ITfCompartment_GetValue) {
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return E_INVALIDARG_;
        if (cleared) return E_UNEXPECTED_;
        write_empty_variant(m, out);
        if (vt == VT_EMPTY_) return S_FALSE_;
        if (vt == VT_BSTR_) {
            Scratch chars(t, m, static_cast<u32>(text.size() * 2 + 2));
            if (!chars.ok()) return E_OUTOFMEMORY_;
            for (u32 i = 0; i < text.size(); ++i) (void)m.write_u16(chars.at(i * 2), text[i]);
            const u64 bstr = t.com.call_oleaut32(m, "SysAllocStringLen", {chars.at(), text.size()});
            if (bstr == 0) return E_OUTOFMEMORY_;
            (void)m.write_ptr(out + 8, bstr);
        } else if (vt == VT_UNKNOWN_) {
            t.add_ref(m, object);
            (void)m.write_ptr(out + 8, object);
        } else {
            (void)m.write_u32(out + 8, static_cast<u32>(number));
        }
        (void)m.write_u16(out, vt);
        return S_OK_;
    }
    if (slot != slot::ITfCompartment_SetValue) return E_NOTIMPL_;
    const GuestAddr value = m.arg_ptr(2);
    if (value == 0) return E_INVALIDARG_;
    const auto type = m.read_u16(value);
    if (type.is_err()) return E_INVALIDARG_;
    const u16 vt_in = type.value();
    // Learn: SetValue from inside this compartment's OnChange is E_UNEXPECTED.
    if (cleared || notifying) return E_UNEXPECTED_;
    if (global) {
        // The global compartments hold numbers; a string or an object is
        // turned down with S_FALSE and the old value stays.
        if (vt_in == VT_BSTR_ || vt_in == VT_UNKNOWN_) return S_FALSE_;
        if (vt_in != VT_I4_ && vt_in != VT_EMPTY_) return E_INVALIDARG_;
        unimplemented("ITfCompartment::SetValue: a global compartment reaches this process only");
    } else if (vt_in != VT_I4_ && vt_in != VT_BSTR_ && vt_in != VT_UNKNOWN_) {
        return E_INVALIDARG_;
    }
    const GuestAddr pointer = vt_in == VT_BSTR_ || vt_in == VT_UNKNOWN_
        ? static_cast<GuestAddr>(m.read_ptr(value + 8).value_or(0)) : 0;
    std::vector<u16> chars;
    if (vt_in == VT_BSTR_ && pointer != 0) {
        chars.resize(m.read_u32(pointer - 4).value_or(0) / 2);
        for (usize i = 0; i < chars.size(); ++i) {
            const auto c = m.read_u16(pointer + i * 2);
            if (c.is_err()) return E_INVALIDARG_;
            chars[i] = c.value();
        }
    }
    const i32 n = vt_in == VT_I4_ ? static_cast<i32>(m.read_u32(value + 8).value_or(0)) : 0;
    if (vt_in == VT_UNKNOWN_ && pointer != 0) t.add_ref(m, pointer);
    set_empty(t, m);
    was_set = true;
    vt = vt_in;
    number = n;
    text = std::move(chars);
    if (vt_in == VT_UNKNOWN_) object = pointer;
    if (Scratch guid(t, m, sizeof(Guid)); guid.ok()) {
        write_guid(m, guid.at(), id);
        notifying = true;
        sinks.notify(t, m, Called::ITfCompartmentEventSink, 3 /* OnChange */, {guid.at()});
        notifying = false;
    }
    return S_OK_;
}

u32 CompartmentHolder::call(Tsf& t, Marshaler& m, Iface, u32 slot) {
    return t.global_compartments.call(t, m, slot);
}

// ---- enumerators ------------------------------------------------------------

void Enumerator::closing(Tsf& t, Marshaler& m) {
    for (const GuestAddr p : objects) t.release_ptr(m, p);
}

u32 Enumerator::call(Tsf& t, Marshaler& m, Iface iface, u32 slot) {
    // IEnumGUID is Next, Skip, Reset, Clone; the TSF enumerators are Clone,
    // Next, Reset, Skip.
    enum class Op { Clone, Next, Reset, Skip };
    constexpr Op guid_order[] = {Op::Next, Op::Skip, Op::Reset, Op::Clone};
    constexpr Op tsf_order[] = {Op::Clone, Op::Next, Op::Reset, Op::Skip};
    if (slot < 3 || slot > 6) return E_NOTIMPL_;
    const usize count = pointers ? objects.size() : blocks.size();
    switch (iface == Iface::IEnumGUID ? guid_order[slot - 3] : tsf_order[slot - 3]) {
    case Op::Reset:
        next = 0;
        return S_OK_;
    case Op::Skip: {
        const usize want = m.arg32(1), left = count - next;
        next += std::min(want, left);
        return want > left ? S_FALSE_ : S_OK_;
    }
    case Op::Clone: {
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return E_INVALIDARG_;
        auto copy = t.make<Enumerator>(m, {iface});
        if (!copy) return E_OUTOFMEMORY_;
        copy->pointers = pointers;
        copy->item_bytes = item_bytes;
        copy->objects = objects;
        copy->blocks = blocks;
        copy->next = next;
        for (const GuestAddr p : objects) t.add_ref(m, p);
        return t.give(m, copy, iface, out);
    }
    case Op::Next: {
        const u32 want = m.arg32(1);
        const GuestAddr items = m.arg_ptr(2), fetched = m.arg_ptr(3);
        if (items == 0 && want != 0) return E_INVALIDARG_;
        u32 got = 0;
        for (; got < want && next < count; ++got, ++next) {
            if (pointers) {
                t.add_ref(m, objects[next]);
                (void)m.write_ptr(items + got * pointer_size(m), objects[next]);
            } else {
                (void)m.memory().write_bytes(items + static_cast<GuestAddr>(got) * item_bytes,
                                             reinterpret_cast<const Byte*>(blocks[next].data()),
                                             blocks[next].size());
            }
        }
        if (fetched != 0) (void)m.write_u32(fetched, got);
        return got == want ? S_OK_ : S_FALSE_;
    }
    }
    return E_NOTIMPL_;
}

// ---- class factory ----------------------------------------------------------

u32 ClassFactory::call(Tsf& t, Marshaler& m, Iface, u32 slot) {
    if (slot == slot::IClassFactory_LockServer) return S_OK_;
    if (slot != slot::IClassFactory_CreateInstance) return E_NOTIMPL_;
    const GuestAddr outer = m.arg_ptr(1), out = m.arg_ptr(3);
    const auto iid = read_guid(m, m.arg_ptr(2));
    if (out == 0 || !iid) return E_INVALIDARG_;
    return tsf_create_instance(t, m, clsid, outer, *iid, out).value_or(E_NOINTERFACE_);
}

} // namespace tsf

// ---- Tsf --------------------------------------------------------------------

namespace {

constexpr Guid kClsidThreadMgr{0x529a9e6bu, 0x6587u, 0x4f23u, {0xab, 0x9e, 0x9c, 0x7d, 0x68, 0x3e, 0x3c, 0x50}};
constexpr Guid kClsidProfiles{0x33c53a50u, 0xf456u, 0x4884u, {0xb0, 0x49, 0x85, 0xfd, 0x64, 0x3e, 0xcf, 0xed}};
constexpr Guid kClsidLangBarMgr{0xebb08c45u, 0x6c4au, 0x4fdcu, {0xae, 0x53, 0x4e, 0xb8, 0xc4, 0xc7, 0xdb, 0x8e}};
constexpr Guid kClsidDisplayAttributeMgr{0x3ce74de4u, 0x53d3u, 0x4d74u, {0x8b, 0x83, 0x43, 0x1b, 0x38, 0x28, 0xba, 0x53}};
constexpr Guid kClsidCategoryMgr{0xa4b544a1u, 0x438du, 0x4b41u, {0x93, 0x25, 0x86, 0x95, 0x23, 0xe2, 0xd6, 0xc7}};
constexpr Guid kClsidLangBarItemMgr{0xb9931692u, 0xa2b3u, 0x4fabu, {0xbf, 0x33, 0x9e, 0xc6, 0xf9, 0xfb, 0x96, 0xac}};
constexpr const Guid* kClasses[] = {&kClsidThreadMgr, &kClsidProfiles, &kClsidLangBarMgr,
                                    &kClsidDisplayAttributeMgr, &kClsidCategoryMgr, &kClsidLangBarItemMgr};

bool is_class(const Guid& clsid) {
    for (const Guid* c : kClasses) if (same(*c, clsid)) return true;
    return false;
}

/// A number no other thread of this process ever had: thread ids are reused.
u64 thread_token() {
    static std::atomic<u64> next{1};
    thread_local const u64 token = next++;
    return token;
}

} // namespace

std::shared_ptr<Tsf> tsf_of(ComCoreManager& com) {
    static std::mutex mutex;
    std::lock_guard lock(mutex);
    auto& slot = com.tsf_state_slot();
    if (!slot) slot = std::make_shared<Tsf>(com);
    return std::static_pointer_cast<Tsf>(slot);
}

ThreadObjects& Tsf::thread() {
    std::lock_guard lock(m_mutex);
    return m_threads[thread_token()];
}

GuestAddr Tsf::vtable(Marshaler& m, Iface iface) {
    {
        std::lock_guard lock(m_mutex);
        if (const GuestAddr known = m_vtables[static_cast<usize>(iface)]; known != 0) return known;
    }
    ThunkRegistry* thunks = com.thunk_registry();
    if (thunks == nullptr) return 0;
    std::vector<GuestAddr> methods;
    for (u32 slot = 0; const MethodRow* row = row_of(iface, slot); ++slot) {
        const auto fn = thunks->get_thunk_address("msctf.dll", method_export(*row));
        if (fn.is_err()) return 0;
        methods.push_back(fn.value());
    }
    const GuestAddr p = pointer_size(m);
    const GuestAddr table = com.co_task_mem_alloc_guest(methods.size() * p);
    if (table == 0) return 0;
    for (usize i = 0; i < methods.size(); ++i) (void)m.write_ptr(table + i * p, methods[i]);
    std::lock_guard lock(m_mutex);
    auto& slot = m_vtables[static_cast<usize>(iface)];
    if (slot == 0) slot = table;  // another thread may have been faster; its table stays
    return slot;
}

bool Tsf::publish(Marshaler& m, const ObjectPtr& obj) {
    const GuestAddr p = pointer_size(m);
    std::vector<GuestAddr> tables;
    for (const Iface iface : obj->ifaces) {
        tables.push_back(vtable(m, iface));
        if (tables.back() == 0) return false;
    }
    obj->block = com.co_task_mem_alloc_guest(tables.size() * p);
    if (obj->block == 0) return false;
    for (usize i = 0; i < tables.size(); ++i) (void)m.write_ptr(obj->block + i * p, tables[i]);
    std::lock_guard lock(m_mutex);
    for (usize i = 0; i < tables.size(); ++i) m_pointers[obj->block + i * p] = {obj, obj->ifaces[i]};
    return true;
}

std::pair<ObjectPtr, Iface> Tsf::find(GuestAddr self) {
    std::lock_guard lock(m_mutex);
    const auto it = m_pointers.find(self);
    if (it == m_pointers.end()) return {nullptr, Iface::Count};
    return it->second;
}

/// The place of @p iface among @p obj's interfaces: its own, or that of an
/// interface derived from it.
static std::optional<usize> place_of(const Object& obj, Iface iface) {
    for (usize i = 0; i < obj.ifaces.size(); ++i) if (obj.ifaces[i] == iface) return i;
    for (usize i = 0; i < obj.ifaces.size(); ++i) {
        for (Iface base = obj.ifaces[i]; base != Iface::IUnknown;) {
            base = kBases[static_cast<usize>(base)];
            if (base == iface) return i;
        }
    }
    return std::nullopt;
}

GuestAddr Tsf::pointer(Marshaler& m, const Object& obj, Iface iface) const {
    return obj.block + place_of(obj, iface).value_or(0) * pointer_size(m);
}

u32 Tsf::give(Marshaler& m, const ObjectPtr& obj, Iface iface, GuestAddr out) {
    if (!obj) return E_OUTOFMEMORY_;
    if (m.write_ptr(out, pointer(m, *obj, iface)).is_err()) {
        (void)release(m, obj);
        return E_INVALIDARG_;
    }
    return S_OK_;
}

u32 Tsf::query(Marshaler& m, const ObjectPtr& obj, const Guid& iid, GuestAddr out) {
    if (out == 0) return E_POINTER_;
    GuestAddr answer = 0;
    for (usize i = 0; i < static_cast<usize>(Iface::Count) && answer == 0; ++i) {
        if (!same(iid, kIids[i])) continue;
        if (const auto place = place_of(*obj, static_cast<Iface>(i))) answer = obj->block + *place * pointer_size(m);
    }
    (void)m.write_ptr(out, answer);
    if (answer == 0) return E_NOINTERFACE_;
    ++obj->refs;
    return S_OK_;
}

u32 Tsf::release(Marshaler& m, const ObjectPtr& obj) {
    const ObjectPtr keep = obj;
    if (keep->refs == 0) return 0;  // already closing
    if (--keep->refs != 0) return keep->refs;
    keep->closing(*this, m);
    {
        std::lock_guard lock(m_mutex);
        for (usize i = 0; i < keep->ifaces.size(); ++i) m_pointers.erase(keep->block + i * pointer_size(m));
    }
    com.co_task_mem_free_guest(keep->block);
    return 0;
}

void Tsf::add_ref(Marshaler& m, GuestAddr p) {
    if (p == 0) return;
    if (const auto ours = find(p).first) ++ours->refs;
    else (void)com.guest_iunknown_addref(m, p);
}

void Tsf::release_ptr(Marshaler& m, GuestAddr p) {
    if (p == 0) return;
    if (const auto ours = find(p).first) (void)release(m, ours);
    else com.guest_iunknown_release(m, p);
}

GuestAddr Tsf::query_guest(Marshaler& m, GuestAddr punk, const Guid& iid) {
    Scratch s(*this, m, sizeof(Guid) + 8);
    if (punk == 0 || !s.ok()) return 0;
    write_guid(m, s.at(), iid);
    if (failed(call_slot(m, punk, 0 /* QueryInterface */, {s.at(), s.at(sizeof(Guid))}))) return 0;
    return s.ptr_at(sizeof(Guid));
}

u32 Tsf::call_slot(Marshaler& m, GuestAddr self, u32 slot, std::vector<u64> args) {
    args.insert(args.begin(), self);
    return com.call_guest_slot(m, self, slot, args.data(), args.size());
}

u32 Tsf::give_enumerator(Marshaler& m, Iface iface, std::vector<GuestAddr> objects, GuestAddr out) {
    auto e = make<Enumerator>(m, {iface});
    if (!e) return E_OUTOFMEMORY_;
    for (const GuestAddr p : objects) add_ref(m, p);
    e->objects = std::move(objects);
    return give(m, e, iface, out);
}

u32 Tsf::give_enumerator(Marshaler& m, Iface iface, u32 item_bytes,
                         std::vector<std::vector<u8>> blocks, GuestAddr out) {
    auto e = make<Enumerator>(m, {iface});
    if (!e) return E_OUTOFMEMORY_;
    e->pointers = false;
    e->item_bytes = item_bytes;
    e->blocks = std::move(blocks);
    return give(m, e, iface, out);
}

u32 Tsf::dispatch(Marshaler& m, u32 slot) {
    const auto [obj, iface] = find(m.arg_ptr(0));
    if (!obj) return slot == slot::IUnknown_AddRef || slot == slot::IUnknown_Release ? 0 : E_UNEXPECTED_;
    switch (slot) {
    case slot::IUnknown_QueryInterface: {
        const auto iid = read_guid(m, m.arg_ptr(1));
        if (!iid) return E_INVALIDARG_;
        return query(m, obj, *iid, m.arg_ptr(2));
    }
    case slot::IUnknown_AddRef: return ++obj->refs;
    case slot::IUnknown_Release: return release(m, obj);
    default: return obj->call(*this, m, iface, slot);
    }
}

ObjectPtr Tsf::create_class(Marshaler& m, const Guid& clsid) {
    if (same(clsid, kClsidCategoryMgr)) return make<Categories>(m, {Iface::ITfCategoryMgr});
    ThreadObjects& mine = thread();
    if (same(clsid, kClsidThreadMgr)) {
        if (auto have = mine.manager.lock()) {
            ++have->refs;
            return have;
        }
        auto tm = make<ThreadMgr>(m, {Iface::ITfThreadMgr, Iface::ITfThreadMgrEx, Iface::ITfThreadMgr2,
            Iface::ITfConfigureSystemKeystrokeFeed, Iface::ITfCompartmentMgr, Iface::ITfKeystrokeMgr,
            Iface::ITfMessagePump, Iface::ITfClientId, Iface::ITfDisplayAttributeMgr, Iface::ITfCategoryMgr,
            Iface::ITfSource, Iface::ITfSourceSingle, Iface::ITfUIElementMgr, Iface::ITfLangBarItemMgr});
        if (tm) {
            ++managers;
            tm->thread_id = static_cast<u32>(com.call_guest_export(m, "kernel32.dll", "GetCurrentThreadId", {}));
            mine.manager = tm;
        }
        return tm;
    }
    const auto single = [&](std::weak_ptr<Object>& kept, auto create) -> ObjectPtr {
        if (auto have = kept.lock()) {
            ++have->refs;
            return have;
        }
        ObjectPtr fresh = create();
        kept = fresh;
        return fresh;
    };
    if (same(clsid, kClsidProfiles)) {
        return single(mine.profiles, [&] {
            return make<Profiles>(m, {Iface::ITfInputProcessorProfilesEx,
                                      Iface::ITfInputProcessorProfileSubstituteLayout,
                                      Iface::ITfInputProcessorProfileMgr, Iface::ITfSource});
        });
    }
    if (same(clsid, kClsidDisplayAttributeMgr)) {
        return single(mine.display_attributes, [&] { return make<DisplayAttributes>(m, {Iface::ITfDisplayAttributeMgr}); });
    }
    if (same(clsid, kClsidLangBarMgr)) {
        return single(mine.lang_bar, [&] { return make<LangBar>(m, {Iface::ITfLangBarMgr}); });
    }
    if (same(clsid, kClsidLangBarItemMgr)) {
        return single(mine.lang_bar_items, [&] { return make<LangBarItems>(m, {Iface::ITfLangBarItemMgr}); });
    }
    return nullptr;
}

std::optional<u32> tsf_create_instance(Tsf& t, Marshaler& m, const Guid& clsid, GuestAddr outer,
                                       const Guid& iid, GuestAddr ppv) {
    if (!is_class(clsid)) return std::nullopt;
    if (ppv == 0) return E_INVALIDARG_;
    (void)m.write_ptr(ppv, 0);
    if (outer != 0) return CLASS_E_NOAGGREGATION_;
    const ObjectPtr obj = t.create_class(m, clsid);
    if (!obj) return E_OUTOFMEMORY_;
    const u32 hr = t.query(m, obj, iid, ppv);
    (void)t.release(m, obj);
    return hr;
}

std::optional<u32> tsf_get_class_object(Tsf& t, Marshaler& m, const Guid& clsid, const Guid& iid,
                                        GuestAddr ppv) {
    if (!is_class(clsid)) return std::nullopt;
    const auto factory = t.make<ClassFactory>(m, {Iface::IClassFactory});
    if (!factory) return E_OUTOFMEMORY_;
    factory->clsid = clsid;
    const u32 hr = t.query(m, factory, iid, ppv);
    (void)t.release(m, factory);
    return hr;
}

bool tsf_thread_has_manager(Tsf& t) {
    return t.managers.load(std::memory_order_relaxed) != 0 && t.thread_manager() != nullptr;
}

void append_tsf_thunks(DllExports& exports, ComCoreManager& com) {
    const std::shared_ptr<Tsf> tsf = tsf_of(com);
    for (const auto& row : kMethods) {
        if (row.slot < inherited_slots(row.iface)) continue;
        exports.entries.push_back(ExportEntry{
            method_export(row), 0,
            [t = tsf.get(), slot = row.slot](Marshaler& m) { m.set_return(t->dispatch(m, slot)); },
            row.stdcall_bytes});
    }
    exports.keepalive.push_back(tsf);
    exports.entries.push_back(ExportEntry{
        "Vitreo_Tsf_MarshalWindowProc", 0,
        [t = tsf.get()](Marshaler& m) { m.set_return(t->marshal_window_proc(m)); }, 16});

    // Learn: HRESULT TF_Create*(<interface>** out) hand out the same objects
    // as CoCreateInstance, without needing COM on the thread.
    struct Creator { const char* name; const Guid* clsid; };
    constexpr Creator creators[] = {
        {"TF_CreateThreadMgr", &kClsidThreadMgr},
        {"TF_CreateInputProcessorProfiles", &kClsidProfiles},
        {"TF_CreateDisplayAttributeMgr", &kClsidDisplayAttributeMgr},
        {"TF_CreateLangBarMgr", &kClsidLangBarMgr},
        {"TF_CreateLangBarItemMgr", &kClsidLangBarItemMgr},
        {"TF_CreateCategoryMgr", &kClsidCategoryMgr},
    };
    for (const Creator& c : creators) {
        exports.entries.push_back(ExportEntry{
            c.name, 0,
            [t = tsf.get(), clsid = c.clsid](Marshaler& m) {
                const GuestAddr out = m.arg_ptr(0);
                if (out == 0) { m.set_return(E_INVALIDARG_); return; }
                (void)m.write_ptr(out, 0);
                const ObjectPtr obj = t->create_class(m, *clsid);
                m.set_return(obj ? t->give(m, obj, obj->ifaces.front(), out) : E_OUTOFMEMORY_);
            },
            4});
    }
    // TF_GetThreadMgr: the thread's manager with a reference, E_FAIL and NULL
    // when it has none.
    exports.entries.push_back(ExportEntry{
        "TF_GetThreadMgr", 0,
        [t = tsf.get()](Marshaler& m) {
            const GuestAddr out = m.arg_ptr(0);
            if (out == 0) { m.set_return(E_INVALIDARG_); return; }
            (void)m.write_ptr(out, 0);
            const auto tm = t->thread_manager();
            if (!tm) { m.set_return(E_FAIL_); return; }
            ++tm->refs;
            m.set_return(t->give(m, tm, Iface::ITfThreadMgr, out));
        },
        4});
}

} // namespace vitreo::winapi::msctf
