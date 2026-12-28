// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
/// @file tsf_internal.hpp
/// @brief Objects of msctf's text services manager (tsf*.cpp only).
///
/// Every object is a block of interface pointers in guest memory, one per
/// interface, each pointing at the interface's shared vtable. The first one is
/// the identity (IUnknown). A method finds its object by the `this` it gets.
/// Objects belong to the thread that made them, as on Windows; only the tables
/// that lead to them are locked, never a call into the guest.

#include "tsf.hpp"

#include "winapi/core/marshaler.hpp"

#include <array>
#include <atomic>
#include <functional>
#include <mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace vitreo::winapi::inline msctf {
namespace tsf {

constexpr u32 S_OK_ = 0, S_FALSE_ = 1;
constexpr u32 E_NOTIMPL_ = 0x80004001u, E_NOINTERFACE_ = 0x80004002u, E_POINTER_ = 0x80004003u,
              E_FAIL_ = 0x80004005u, E_UNEXPECTED_ = 0x8000FFFFu, E_OUTOFMEMORY_ = 0x8007000Eu,
              E_INVALIDARG_ = 0x80070057u, CLASS_E_NOAGGREGATION_ = 0x80040110u,
              CONNECT_E_NOCONNECTION_ = 0x80040200u, CONNECT_E_ADVISELIMIT_ = 0x80040201u,
              CONNECT_E_CANNOTCONNECT_ = 0x80040202u;
// msctf.h
constexpr u32 TF_E_NOLOCK_ = 0x80040201u, TF_E_READONLY_ = 0x80040209u, TF_S_ASYNC_ = 0x00040300u,
              TF_E_LOCKED_ = 0x80040500u, TF_E_STACKFULL_ = 0x80040501u, TF_E_NOPROVIDER_ = 0x80040503u,
              TF_E_DISCONNECTED_ = 0x80040504u;
constexpr bool failed(u32 hr) { return (hr & 0x80000000u) != 0; }

/// The interfaces msctf implements (tsf_interfaces.inc).
enum class Iface : u16 {
#define TSF_INTERFACE(name, base, ...) name,
#include "tsf_interfaces.inc"
#undef TSF_INTERFACE
    Count
};
/// Vtable slots: slot::<Interface>_<Method>.
namespace slot {
#define TSF_METHOD(iface, method, index, bytes) inline constexpr u32 iface##_##method = index;
#include "tsf_interfaces.inc"
#undef TSF_METHOD
} // namespace slot
/// The interfaces msctf only calls.
enum class Called : u16 {
#define TSF_CALLED(name, ...) name,
#include "tsf_interfaces.inc"
#undef TSF_CALLED
    Count
};

[[nodiscard]] const Guid& iid_of(Iface iface);
[[nodiscard]] const Guid& iid_of(Called iface);

inline constexpr Guid kGuidNull{};
inline constexpr Guid kTipKeyboard{0x34745c63u, 0xb2f0u, 0x4784u, {0x8b, 0x67, 0x5e, 0x12, 0xc8, 0x70, 0x1a, 0x31}};

class Object;
class ThreadMgr;
class Document;
class Context;
class Profiles;
using ObjectPtr = std::shared_ptr<Object>;

[[nodiscard]] inline GuestAddr pointer_size(Marshaler& m) { return m.cpu_is_64bit() ? 8u : 4u; }
[[nodiscard]] inline GuestAddr variant_size(Marshaler& m) { return m.cpu_is_64bit() ? 24u : 16u; }
void unimplemented(const char* what);  // one line per text and process
[[nodiscard]] std::optional<Guid> read_guid(Marshaler& m, GuestAddr at);
void write_guid(Marshaler& m, GuestAddr at, const Guid& g);
[[nodiscard]] bool same(const Guid& a, const Guid& b);
void write_empty_variant(Marshaler& m, GuestAddr at);

/// Guest memory for one call's out parameters, zeroed.
class Scratch {
public:
    Scratch(Tsf& t, Marshaler& m, u32 bytes);
    ~Scratch();
    Scratch(const Scratch&) = delete;
    Scratch& operator=(const Scratch&) = delete;
    [[nodiscard]] GuestAddr at(u32 offset = 0) const { return m_addr + offset; }
    [[nodiscard]] bool ok() const { return m_addr != 0; }
    [[nodiscard]] u32 u32_at(u32 offset = 0) const;
    [[nodiscard]] GuestAddr ptr_at(u32 offset = 0) const;

private:
    Tsf& m_tsf;
    Marshaler& m_marshaler;
    GuestAddr m_addr;
};

/// Stands for the class @p T (the build has no RTTI).
template <class T>
[[nodiscard]] const void* type_tag() {
    static const char tag = 0;
    return &tag;
}

class Object : public std::enable_shared_from_this<Object> {
public:
    virtual ~Object() = default;
    [[nodiscard]] virtual u32 call(Tsf& t, Marshaler& m, Iface iface, u32 slot) = 0;
    /// The last reference is gone; guest calls are still allowed.
    virtual void closing(Tsf&, Marshaler&) {}

    const void* type = nullptr;  // type_tag of the class
    u32 refs = 1;
    GuestAddr block = 0;
    std::vector<Iface> ifaces;
};

/// Sinks advised through ITfSource.
class Sinks {
public:
    u32 advise(Tsf& t, Marshaler& m, std::span<const Called> accepted);  // ITfSource::AdviseSink
    u32 unadvise(Tsf& t, Marshaler& m);                                  // ITfSource::UnadviseSink
    /// Calls @p slot of every @p kind sink; args[0] is filled in.
    void notify(Tsf& t, Marshaler& m, Called kind, u32 slot, std::vector<u64> args = {});
    [[nodiscard]] GuestAddr first(Called kind) const;
    [[nodiscard]] bool any(Called kind) const { return first(kind) != 0; }
    void clear(Tsf& t, Marshaler& m);

private:
    struct Entry { u32 cookie; Called kind; GuestAddr sink; };
    std::vector<Entry> m_entries;
};

/// One compartment (ITfCompartment) and the set a manager keeps.
class Compartment final : public Object {
public:
    u32 call(Tsf& t, Marshaler& m, Iface iface, u32 slot) override;
    void closing(Tsf& t, Marshaler& m) override;
    void set_empty(Tsf& t, Marshaler& m);
    Guid id{};
    bool global = false;
    bool cleared = false;
    bool was_set = false;  // EnumCompartments lists it, emptied or not
    bool notifying = false;
    u16 vt = 0;  // 0 (none), VT_I4, VT_BSTR or VT_UNKNOWN
    i32 number = 0;
    std::vector<u16> text;
    GuestAddr object = 0;
    Sinks sinks;
};
class Compartments {
public:
    explicit Compartments(bool global = false) : m_global(global) {}
    u32 call(Tsf& t, Marshaler& m, u32 slot);  // ITfCompartmentMgr
    void clear(Tsf& t, Marshaler& m);

private:
    bool m_global;
    std::vector<std::shared_ptr<Compartment>> m_items;
};

/// Clone / Next / Reset / Skip over a fixed list; an item is an interface
/// pointer (counted) or a block of bytes.
class Enumerator final : public Object {
public:
    u32 call(Tsf& t, Marshaler& m, Iface iface, u32 slot) override;
    void closing(Tsf& t, Marshaler& m) override;
    bool pointers = true;
    u32 item_bytes = 0;
    std::vector<GuestAddr> objects;
    std::vector<std::vector<u8>> blocks;
    usize next = 0;
};

struct UiElement { u32 id; GuestAddr element; };

class ThreadMgr final : public Object {
public:
    u32 call(Tsf& t, Marshaler& m, Iface iface, u32 slot) override;
    void closing(Tsf& t, Marshaler& m) override;
    u32 set_focus(Tsf& t, Marshaler& m, const std::shared_ptr<Document>& doc, bool from_window);
    [[nodiscard]] bool thread_in_foreground(Tsf& t, Marshaler& m) const;
    [[nodiscard]] bool owns_client(u32 tid) const;
    /// Queues msctf's private message on this thread; the queued edit sessions
    /// of its contexts run when the thread dispatches it.
    void post_work(Tsf& t, Marshaler& m);

    u32 thread_id = 0;
    u32 activations = 0;
    u32 flags = 0;
    u32 client_id = 0;
    std::vector<std::pair<Guid, u32>> clients;
    std::vector<std::weak_ptr<Document>> documents;
    std::shared_ptr<Document> focus;
    bool focus_from_window = false;
    bool thread_focus = false;
    std::unordered_map<u32, std::weak_ptr<Document>> associations;
    Sinks sinks;
    GuestAddr function_provider = 0;  // ITfSourceSingle, ITfFunctionProvider
    u32 function_provider_client = 0;
    Compartments compartments;
    u32 feed_disabled = 0;
    u32 keys_suspended = 0;
    std::vector<UiElement> ui_elements;
    GuestAddr marshal_window = 0;
    bool work_posted = false;

private:
    u32 thread_mgr(Tsf& t, Marshaler& m, u32 slot);
    u32 activate(Tsf& t, Marshaler& m, u32 wanted);
    u32 deactivate(Tsf& t, Marshaler& m);
    u32 active_flags(Marshaler& m);
    u32 associate_focus(Tsf& t, Marshaler& m);
    u32 get_function_provider(Tsf& t, Marshaler& m);
    u32 thread_mgr2(Tsf& t, Marshaler& m, u32 slot);
    u32 keystroke_mgr(Tsf& t, Marshaler& m, u32 slot);
    u32 message_pump(Tsf& t, Marshaler& m, u32 slot);
    u32 ui_element_mgr(Tsf& t, Marshaler& m, u32 slot);
    u32 source_single(Tsf& t, Marshaler& m, u32 slot);
};

class Document final : public Object {
public:
    u32 call(Tsf& t, Marshaler& m, Iface iface, u32 slot) override;
    void closing(Tsf& t, Marshaler& m) override;
    u32 pop_all(Tsf& t, Marshaler& m, bool notify);
    std::weak_ptr<ThreadMgr> manager;
    std::vector<std::shared_ptr<Context>> stack;  // base first
    std::shared_ptr<Context> empty;               // what GetTop answers with no context pushed
    Compartments compartments;
    Sinks sinks;

private:
    u32 create_context(Tsf& t, Marshaler& m);
    u32 push(Tsf& t, Marshaler& m);
    void pop_top(Tsf& t, Marshaler& m, bool notify);
};

/// ITextStoreACPSink, what a pushed context gives its text store.
class StoreSink final : public Object {
public:
    u32 call(Tsf& t, Marshaler& m, Iface iface, u32 slot) override;
    std::weak_ptr<Context> context;
};

class Context final : public Object {
public:
    u32 call(Tsf& t, Marshaler& m, Iface iface, u32 slot) override;
    void closing(Tsf& t, Marshaler& m) override;
    void attach_store(Tsf& t, Marshaler& m);
    void detach_store(Tsf& t, Marshaler& m);
    /// ITextStoreACP method @p slot; args[0] is filled in.
    u32 store_call(Tsf& t, Marshaler& m, u32 slot, std::vector<u64> args);
    [[nodiscard]] u32 check_cookie(u32 cookie, bool write) const;
    u32 lock_granted(Tsf& t, Marshaler& m, u32 lock_flags);
    void run_queued(Tsf& t, Marshaler& m);
    u32 with_read_lock(Tsf& t, Marshaler& m, std::function<void()> work);
    u32 create_range(Tsf& t, Marshaler& m, i32 start, i32 end, GuestAddr out);
    [[nodiscard]] std::optional<u32> active_view(Tsf& t, Marshaler& m);
    /// Plain characters from @p start (up to @p end, -1 for the text's end):
    /// at most @p want of them. @p next is the position after the last one.
    u32 read_text(Tsf& t, Marshaler& m, i32 start, i32 end, u32 want, std::vector<u16>& out,
                  i32& next, bool stop_at_object = false);
    [[nodiscard]] bool store_ready() const { return store != 0 && advised; }

    std::weak_ptr<ThreadMgr> manager;
    std::weak_ptr<Document> document;  // where it was pushed first
    u32 pushes = 0;
    GuestAddr store = 0;             // ITextStoreACP or ITextStoreACP2
    bool store_has_window = true;    // ITextStoreACP2 has no GetWnd
    GuestAddr composition_sink = 0;  // ITfContextOwnerCompositionSink
    GuestAddr cleanup_sink = 0;      // ITfSourceSingle, ITfCleanupContextSink
    bool advised = false;
    bool disconnected = false;  // popped from its last document
    u32 store_cookie = 0;
    u32 lock = 0;    // TF_ES_READ / TF_ES_READWRITE bits while a session runs
    u32 cookie = 0;  // the running session's edit cookie
    Sinks sinks;
    Compartments compartments;
    std::vector<Guid> properties;
    std::shared_ptr<StoreSink> store_sink;

private:
    struct Session {
        u32 flags;
        GuestAddr session;            // ITfEditSession (counted), or
        std::function<void()> work;   // msctf's own work under the lock
    };
    u32 context(Tsf& t, Marshaler& m, u32 slot);
    u32 request_edit_session(Tsf& t, Marshaler& m);
    u32 run(Tsf& t, Marshaler& m, Session s, u32 lock_flags);
    u32 request_lock(Tsf& t, Marshaler& m, Session s, u32& session_hr);
    u32 get_selection(Tsf& t, Marshaler& m);
    u32 get_status(Tsf& t, Marshaler& m);
    u32 app_property(Tsf& t, Marshaler& m);
    u32 track_properties(Tsf& t, Marshaler& m);
    u32 composition(Tsf& t, Marshaler& m, u32 slot);
    u32 insert_at_selection(Tsf& t, Marshaler& m, u32 slot);
    u32 source_single(Tsf& t, Marshaler& m, u32 slot);
    std::vector<Session> m_queue;
    std::optional<Session> m_immediate;
    u32 m_immediate_result = 0;
};
/// The read-only record ITfTextEditSink::OnEndEdit gets.
class EditRecord final : public Object {
public:
    u32 call(Tsf& t, Marshaler& m, Iface iface, u32 slot) override;
    bool selection_changed = false;
};
/// Runs @p c's layout / status / edit sinks under a read lock, as msctf does
/// when the owner of the text reports a change.
void notify_layout(Tsf& t, Marshaler& m, Context& c);
void notify_status(Tsf& t, Marshaler& m, Context& c, u32 flags);
void notify_edit(Tsf& t, Marshaler& m, Context& c, bool selection);
/// ITfContextOwnerServices / ITextStoreACPServices share four methods.
[[nodiscard]] u32 context_services(Tsf& t, Marshaler& m, Context& c, u32 slot_from_serialize);

/// Objects that keep their context alive.
class ContextPart : public Object {
public:
    void closing(Tsf& t, Marshaler& m) override;
    std::shared_ptr<Context> context;
};
class View final : public ContextPart {
public:
    u32 call(Tsf& t, Marshaler& m, Iface iface, u32 slot) override;
    u32 view_cookie = 0;
};
class Range final : public ContextPart {
public:
    u32 call(Tsf& t, Marshaler& m, Iface iface, u32 slot) override;
    i32 start = 0, end = 0;
    u32 start_gravity = 0, end_gravity = 1;  // TF_GRAVITY_BACKWARD, TF_GRAVITY_FORWARD
    Sinks sinks;

private:
    u32 shift(Tsf& t, Marshaler& m, bool move_start);
    u32 get_text(Tsf& t, Marshaler& m);
};
class Property final : public ContextPart {
public:
    u32 call(Tsf& t, Marshaler& m, Iface iface, u32 slot) override;
    std::vector<Guid> types;  // one, or the tracked ones
    bool tracked = false;
    Sinks sinks;
};

class FunctionProvider final : public Object {
public:
    u32 call(Tsf& t, Marshaler& m, Iface iface, u32 slot) override;
};
class CompartmentHolder final : public Object {
public:
    u32 call(Tsf& t, Marshaler& m, Iface iface, u32 slot) override;
};
class ClassFactory final : public Object {
public:
    u32 call(Tsf& t, Marshaler& m, Iface iface, u32 slot) override;
    Guid clsid{};
};
class Profiles final : public Object {
public:
    u32 call(Tsf& t, Marshaler& m, Iface iface, u32 slot) override;
    void closing(Tsf& t, Marshaler& m) override;
    Sinks sinks;
};
class DisplayAttributes final : public Object {
public:
    u32 call(Tsf& t, Marshaler& m, Iface iface, u32 slot) override;
};
class Categories final : public Object {
public:
    u32 call(Tsf& t, Marshaler& m, Iface iface, u32 slot) override;
};
class LangBar final : public Object {
public:
    u32 call(Tsf& t, Marshaler& m, Iface iface, u32 slot) override;
};
class LangBarItems final : public Object {
public:
    u32 call(Tsf& t, Marshaler& m, Iface iface, u32 slot) override;
};
// The thread manager answers these three interfaces as well.
[[nodiscard]] u32 display_attribute_call(Tsf& t, Marshaler& m, u32 slot);
[[nodiscard]] u32 category_call(Tsf& t, Marshaler& m, u32 slot);
[[nodiscard]] u32 lang_bar_item_call(Tsf& t, Marshaler& m, u32 slot);

/// What one thread has: Windows keeps these objects per thread.
struct ThreadObjects {
    std::weak_ptr<ThreadMgr> manager;
    std::weak_ptr<Object> profiles, display_attributes, lang_bar, lang_bar_items;
};

} // namespace tsf

class Tsf {
public:
    explicit Tsf(ComCoreManager& mgr) : com(mgr), global_compartments(true) {}

    /// A new object with one reference, or null without guest memory.
    template <class T>
    [[nodiscard]] std::shared_ptr<T> make(Marshaler& m, std::vector<tsf::Iface> ifaces) {
        auto obj = std::make_shared<T>();
        obj->type = tsf::type_tag<T>();
        obj->ifaces = std::move(ifaces);
        return publish(m, obj) ? obj : nullptr;
    }
    [[nodiscard]] std::pair<tsf::ObjectPtr, tsf::Iface> find(GuestAddr self);
    template <class T>
    [[nodiscard]] std::shared_ptr<T> find_as(GuestAddr self) {
        const auto obj = find(self).first;
        return obj && obj->type == tsf::type_tag<T>() ? std::static_pointer_cast<T>(obj) : nullptr;
    }
    /// @p obj's pointer for @p iface (its first interface when it has none).
    [[nodiscard]] GuestAddr pointer(Marshaler& m, const tsf::Object& obj, tsf::Iface iface) const;
    /// Writes @p obj's @p iface pointer to @p out, handing over the caller's reference.
    u32 give(Marshaler& m, const tsf::ObjectPtr& obj, tsf::Iface iface, GuestAddr out);
    [[nodiscard]] u32 query(Marshaler& m, const tsf::ObjectPtr& obj, const Guid& iid, GuestAddr out);
    u32 release(Marshaler& m, const tsf::ObjectPtr& obj);
    /// AddRef / Release of any interface pointer, msctf's or the guest's.
    void add_ref(Marshaler& m, GuestAddr p);
    void release_ptr(Marshaler& m, GuestAddr p);
    /// QueryInterface of a guest object; 0 when it refuses.
    [[nodiscard]] GuestAddr query_guest(Marshaler& m, GuestAddr punk, const Guid& iid);
    u32 call_slot(Marshaler& m, GuestAddr self, u32 slot, std::vector<u64> args);
    u64 user32(Marshaler& m, const char* name, std::initializer_list<u64> args) {
        return com.call_guest_export(m, "user32.dll", name, args);
    }
    u32 give_enumerator(Marshaler& m, tsf::Iface iface, std::vector<GuestAddr> objects, GuestAddr out);
    u32 give_enumerator(Marshaler& m, tsf::Iface iface, u32 item_bytes,
                        std::vector<std::vector<u8>> blocks, GuestAddr out);

    [[nodiscard]] tsf::ThreadObjects& thread();
    [[nodiscard]] std::shared_ptr<tsf::ThreadMgr> thread_manager() { return thread().manager.lock(); }
    [[nodiscard]] u32 dispatch(Marshaler& m, u32 slot);  // any interface method
    [[nodiscard]] u64 marshal_window_proc(Marshaler& m);
    /// One of the classes, with a reference for the caller; null for another CLSID.
    [[nodiscard]] tsf::ObjectPtr create_class(Marshaler& m, const Guid& clsid);

    ComCoreManager& com;
    std::atomic<u32> next_id{1};  // cookies, client ids, edit cookies
    std::atomic<u32> managers{0};
    tsf::Compartments global_compartments;
    std::mutex atoms_mutex;
    std::vector<Guid> atoms;  // TfGuidAtom - 1

private:
    [[nodiscard]] bool publish(Marshaler& m, const tsf::ObjectPtr& obj);
    [[nodiscard]] GuestAddr vtable(Marshaler& m, tsf::Iface iface);
    std::mutex m_mutex;
    std::unordered_map<GuestAddr, std::pair<tsf::ObjectPtr, tsf::Iface>> m_pointers;
    std::array<GuestAddr, static_cast<usize>(tsf::Iface::Count)> m_vtables{};
    std::unordered_map<u64, tsf::ThreadObjects> m_threads;
};

} // namespace vitreo::winapi::msctf
