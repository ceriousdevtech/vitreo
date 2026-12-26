// SPDX-License-Identifier: LGPL-2.1-only
/// @file xmllite.cpp
/// @brief XmlLite.dll exports and the guest-facing IXmlReader, IXmlWriter,
/// IXmlWriterLite, input and output objects.
///
/// COM contract details measured on Windows 11 (xmllite_probe API / WAPI
/// lines): a NULL ppv is E_INVALIDARG; E_NOINTERFACE stores NULL in *ppv
/// (CreateXmlReader, CreateXmlWriter and QueryInterface alike); a writer
/// created for IXmlWriterLite is a separate object that does not answer
/// IXmlWriter, nor the other way round; SetInput asks the object for a
/// private input IID and then IStream, SetOutput for a private output IID
/// and then IStream; the input and output objects answer IUnknown only
/// (among the public IIDs) and hold a reference on their stream.

#include "winapi/system/xmllite/xmllite.hpp"

#include "winapi/core/marshaler.hpp"
#include "winapi/system/xmllite/xml_codec.hpp"
#include "winapi/system/xmllite/xml_reader.hpp"
#include "winapi/system/xmllite/xml_writer.hpp"
#include "winapi/system/xmllite/xmllite_constants.hpp"
#include "core/memory/guest_memory.hpp"

#include <array>
#include <cstdio>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace vitreo::winapi::xmllite {

namespace {

XmlLiteRuntime& runtime() {
    static auto* r = new XmlLiteRuntime();
    return *r;
}

ThunkRegistry* g_registry = nullptr;

void log_unimplemented_once(const char* api, const char* what) {
    static std::mutex mutex;
    static std::vector<std::string> seen;
    std::lock_guard lock(mutex);
    std::string key = std::string(api) + what;
    for (const auto& s : seen)
        if (s == key) return;
    seen.push_back(key);
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED xmllite.dll!%s: %s\n", api, what);
}

enum class Kind { Reader, Writer, Lite, Input, Output };

const char* kind_tag(Kind k) {
    switch (k) {
        case Kind::Reader: return "Reader";
        case Kind::Writer: return "Writer";
        case Kind::Lite: return "WriterLite";
        case Kind::Input: return "Input";
        case Kind::Output: return "Output";
    }
    return "?";
}

std::span<const XmlLiteMethod> methods_of(Kind k) {
    switch (k) {
        case Kind::Reader: return kIXmlReaderMethods;
        case Kind::Writer: return kIXmlWriterMethods;
        case Kind::Lite: return kIXmlWriterLiteMethods;
        case Kind::Input:
        case Kind::Output: break;
    }
    static constexpr XmlLiteMethod kUnknown[] = {{"QueryInterface", 12}, {"AddRef", 4}, {"Release", 4}};
    return kUnknown;
}

std::string thunk_name(Kind k, const char* method) {
    return std::string("XmlLite_") + kind_tag(k) + "_" + method;
}

// ------------------------------------------------------------ guest access

/// Guest memory and guest calls for one object's process and bitness.
struct Guest {
    GuestMemory* mem{nullptr};
    bool x64{false};

    [[nodiscard]] u32 ptr_size() const { return x64 ? 8u : 4u; }
    u64 read_ptr(GuestAddr a) const {
        if (x64) {
            const auto r = mem->read_u64(a);
            return r.is_ok() ? r.value() : 0;
        }
        const auto r = mem->read_u32(a);
        return r.is_ok() ? r.value() : 0;
    }
    void write_ptr(GuestAddr a, u64 v) const {
        if (x64) (void)mem->write_u64(a, v);
        else (void)mem->write_u32(a, static_cast<u32>(v));
    }
    u32 read_u32(GuestAddr a) const {
        const auto r = mem->read_u32(a);
        return r.is_ok() ? r.value() : 0;
    }
    void write_u32(GuestAddr a, u32 v) const { (void)mem->write_u32(a, v); }
    void write_guid(GuestAddr a, const Guid& g) const {
        const auto b = guid_to_le_bytes(g);
        (void)mem->write_bytes(a, b.data(), b.size());
    }
    Guid read_guid(GuestAddr a) const {
        std::array<u8, 16> b{};
        (void)mem->read_bytes(a, b.data(), b.size());
        return guid_from_le_bytes(b);
    }
    std::optional<std::u16string> read_wstr(GuestAddr a) const {
        if (a == 0) return std::nullopt;
        std::u16string s;
        for (GuestAddr p = a;; p += 2) {
            const auto c = mem->read_u16(p);
            if (!c.is_ok() || c.value() == 0) break;
            s.push_back(static_cast<char16_t>(c.value()));
            if (s.size() > (1u << 28)) break;
        }
        return s;
    }
    std::u16string read_wchars(GuestAddr a, u32 n) const {
        std::u16string s(n, u'\0');
        for (u32 i = 0; i < n; ++i) {
            const auto c = mem->read_u16(a + 2ull * i);
            s[i] = c.is_ok() ? static_cast<char16_t>(c.value()) : u'\0';
        }
        return s;
    }

    /// Call vtable slot @p slot of guest interface @p obj.
    u64 call(GuestAddr obj, u32 slot, std::initializer_list<u64> extra) const {
        const GuestAddr vtbl = static_cast<GuestAddr>(read_ptr(obj));
        const GuestAddr fn = vtbl ? static_cast<GuestAddr>(read_ptr(vtbl + static_cast<u64>(slot) * ptr_size())) : 0;
        if (fn == 0 || !runtime().guest_call) return E_POINTER;
        std::vector<u64> args;
        args.push_back(obj);
        for (u64 v : extra) args.push_back(x64 ? v : (v & 0xFFFFFFFFull));
        return runtime().guest_call(fn, args.data(), args.size(), x64);
    }
    void add_ref(GuestAddr obj) const {
        if (obj) (void)call(obj, 1, {});
    }
    void release(GuestAddr obj) const {
        if (obj) (void)call(obj, 2, {});
    }
};

/// Guest scratch memory freed at scope end.
struct Scratch {
    GuestAddr addr{0};
    explicit Scratch(u64 size) {
        if (runtime().allocate) addr = runtime().allocate(size);
    }
    ~Scratch() {
        if (addr && runtime().free) runtime().free(addr);
    }
    Scratch(const Scratch&) = delete;
    Scratch& operator=(const Scratch&) = delete;
};

/// QueryInterface on a guest object; *out set on success.
u32 guest_qi(const Guest& g, GuestAddr obj, const Guid& iid, GuestAddr* out) {
    Scratch s(32);
    if (!s.addr) return E_OUTOFMEMORY;
    g.write_guid(s.addr, iid);
    g.write_ptr(s.addr + 16, 0);
    const u32 hr = static_cast<u32>(g.call(obj, 0, {s.addr, s.addr + 16}));
    *out = static_cast<GuestAddr>(g.read_ptr(s.addr + 16));
    if (static_cast<i32>(hr) < 0) *out = 0;
    return hr;
}

// ------------------------------------------------------------------ objects

struct Object {
    Kind kind{Kind::Reader};
    u32 refs{1};
    GuestAddr self{0};
    GuestAddr imalloc{0};  ///< the caller's IMalloc, held, or 0
    Guest g;
    virtual ~Object() = default;
};

struct InputObject final : Object {
    GuestAddr stream{0};
    bool by_name{false};
    u32 codepage{0};
    std::optional<std::u16string> name;
    bool hint{false};
    std::u16string base_uri;
};

struct OutputObject final : Object {
    GuestAddr stream{0};
    bool by_name{false};
    u32 codepage{kCpUtf8};
    std::optional<std::u16string> name;
};

struct ReaderObject final : Object {
    ReaderEngine engine;
    GuestAddr stream{0};      ///< held ISequentialStream / IStream
    GuestAddr read_buf{0};
    GuestAddr resolver{0};    ///< XmlReaderProperty_XmlResolver (not AddRef'ed by SetProperty)
    GuestAddr held_resolver{0};
    GuestAddr multi_language{0};
    u64 epoch{~0ull};
    std::map<std::pair<i32, std::u16string>, GuestAddr> strings;
    std::vector<GuestAddr> owned;
    std::vector<GuestAddr> io_bufs;
    std::vector<GuestAddr> resolved_streams;
};

struct WriterObject final : Object {
    std::unique_ptr<WriterEngine> engine;
    GuestAddr stream{0};
    GuestAddr write_buf{0};
    GuestAddr multi_language{0};
};

struct Registry {
    std::mutex mutex;
    std::unordered_map<GuestAddr, std::shared_ptr<Object>> objects;
    std::map<std::pair<int, bool>, GuestAddr> vtables;  // (kind, x64) -> vtable
};

Registry& reg() {
    static auto* r = new Registry();
    return *r;
}

std::shared_ptr<Object> find(GuestAddr addr) {
    std::lock_guard lock(reg().mutex);
    auto it = reg().objects.find(addr);
    return it == reg().objects.end() ? nullptr : it->second;
}

template <typename T>
std::shared_ptr<T> find_as(GuestAddr addr, Kind k) {
    auto o = find(addr);
    if (!o || o->kind != k) return nullptr;
    return std::static_pointer_cast<T>(o);
}

GuestAddr guest_alloc(const Object& o, u64 size) {
    if (o.imalloc) {
        // IMalloc::Alloc (slot 3).
        return static_cast<GuestAddr>(o.g.call(o.imalloc, 3, {size}));
    }
    return runtime().allocate ? runtime().allocate(size) : 0;
}

void guest_free(const Object& o, GuestAddr p) {
    if (!p) return;
    if (o.imalloc) {
        (void)o.g.call(o.imalloc, 5, {p});  // IMalloc::Free
        return;
    }
    if (runtime().free) runtime().free(p);
}

GuestAddr vtable_for(Kind k, const Guest& g) {
    std::lock_guard lock(reg().mutex);
    const auto key = std::make_pair(static_cast<int>(k), g.x64);
    auto it = reg().vtables.find(key);
    if (it != reg().vtables.end()) return it->second;
    if (!g_registry || !runtime().allocate) return 0;
    const auto methods = methods_of(k);
    const GuestAddr vt = runtime().allocate(static_cast<u64>(methods.size()) * g.ptr_size());
    if (!vt) return 0;
    for (usize i = 0; i < methods.size(); ++i) {
        const auto addr = g_registry->get_thunk_address("xmllite.dll", thunk_name(k, methods[i].name), true);
        if (addr.is_err()) return 0;
        g.write_ptr(vt + i * g.ptr_size(), addr.value());
    }
    reg().vtables.emplace(key, vt);
    return vt;
}

/// Allocate the guest side of @p obj and register it.
u32 publish(const std::shared_ptr<Object>& obj, Marshaler& m, GuestAddr malloc_iface) {
    obj->g = Guest{&m.memory(), m.cpu_is_64bit()};
    if (malloc_iface) {
        obj->imalloc = malloc_iface;
        obj->g.add_ref(malloc_iface);
    }
    const GuestAddr vt = vtable_for(obj->kind, obj->g);
    if (!vt) return E_OUTOFMEMORY;
    obj->self = guest_alloc(*obj, 16);
    if (!obj->self) {
        obj->g.release(obj->imalloc);
        return E_OUTOFMEMORY;
    }
    obj->g.write_ptr(obj->self, vt);
    std::lock_guard lock(reg().mutex);
    reg().objects[obj->self] = obj;
    return S_OK;
}

void destroy(const std::shared_ptr<Object>& obj) {
    {
        std::lock_guard lock(reg().mutex);
        reg().objects.erase(obj->self);
    }
    if (obj->kind == Kind::Writer || obj->kind == Kind::Lite) {
        auto& w = static_cast<WriterObject&>(*obj);
        w.engine->finish();
        w.g.release(w.stream);
        w.stream = 0;
        guest_free(w, w.write_buf);
    } else if (obj->kind == Kind::Reader) {
        auto& r = static_cast<ReaderObject&>(*obj);
        r.engine.clear_input();
        r.g.release(r.stream);
        r.g.release(r.held_resolver);
        for (GuestAddr s : r.resolved_streams) r.g.release(s);
        for (GuestAddr p : r.owned) guest_free(r, p);
        for (GuestAddr p : r.io_bufs) guest_free(r, p);
        guest_free(r, r.read_buf);
    } else if (obj->kind == Kind::Input) {
        obj->g.release(static_cast<InputObject&>(*obj).stream);
    } else if (obj->kind == Kind::Output) {
        obj->g.release(static_cast<OutputObject&>(*obj).stream);
    }
    guest_free(*obj, obj->self);
    const GuestAddr im = obj->imalloc;
    obj->imalloc = 0;
    obj->g.release(im);
}

// ------------------------------------------------------------------- IUnknown

bool answers(Kind k, const Guid& iid) {
    if (iid == kIID_IUnknown) return true;
    switch (k) {
        case Kind::Reader: return iid == kIID_IXmlReader;
        case Kind::Writer: return iid == kIID_IXmlWriter;
        case Kind::Lite: return iid == kIID_IXmlWriterLite;
        case Kind::Input: return iid == kIID_XmlReaderInputPrivate;
        case Kind::Output: return iid == kIID_XmlWriterOutputPrivate;
    }
    return false;
}

u32 query_interface(Marshaler& m, Object& o) {
    const GuestAddr riid = m.arg_ptr(1);
    const GuestAddr ppv = m.arg_ptr(2);
    if (!ppv || !riid) return E_INVALIDARG;  // "qi null=80070057"
    if (!answers(o.kind, o.g.read_guid(riid))) {
        o.g.write_ptr(ppv, 0);  // "API qi resolver ... out=NULL"
        return E_NOINTERFACE;
    }
    ++o.refs;
    o.g.write_ptr(ppv, o.self);
    return S_OK;
}

u32 release_object(GuestAddr self) {
    auto o = find(self);
    if (!o) return 0;
    if (o->refs > 1) return --o->refs;
    o->refs = 0;
    destroy(o);
    return 0;
}

// ------------------------------------------------------------ streams

/// The stream behind an IUnknown handed to SetInput / SetOutput: one of our
/// input/output objects, or a guest object asked for the private IID and
/// then IStream (falling back to ISequentialStream). Returns a held
/// reference.
u32 stream_from(const Guest& g, GuestAddr unk, const Guid& private_iid, GuestAddr* stream) {
    *stream = 0;
    if (auto own = find(unk)) {
        (void)own;
        return E_NOINTERFACE;  // one of our readers / writers (setinput-reader)
    }
    GuestAddr p = 0;
    if (guest_qi(g, unk, private_iid, &p) == S_OK && p) g.release(p);
    if (guest_qi(g, unk, kIID_IStream, &p) == S_OK && p) {
        *stream = p;
        return S_OK;
    }
    if (guest_qi(g, unk, kIID_ISequentialStream, &p) == S_OK && p) {
        *stream = p;
        return S_OK;
    }
    return E_NOINTERFACE;
}

constexpr u32 kIoChunk = 4096;

ByteSource guest_source(const Guest& g, GuestAddr stream, GuestAddr buf) {
    return [g, stream, buf](u8* out, u32 cb, u32* got) -> u32 {
        *got = 0;
        if (!buf) return E_OUTOFMEMORY;
        const u32 want = std::min(cb, kIoChunk);
        g.write_u32(buf + kIoChunk, 0);
        // ISequentialStream::Read (slot 3).
        const u32 hr = static_cast<u32>(g.call(stream, 3, {buf, want, buf + kIoChunk}));
        u32 n = g.read_u32(buf + kIoChunk);
        if (n > want) n = want;
        if (n) (void)g.mem->read_bytes(buf, out, n);
        *got = n;
        if (static_cast<i32>(hr) >= 0 && n < want) return S_FALSE;
        return hr;
    };
}

ByteSink guest_sink(const Guest& g, GuestAddr stream, GuestAddr buf) {
    return [g, stream, buf](const u8* data, u32 cb, u32* written) -> u32 {
        *written = 0;
        if (!buf) return E_OUTOFMEMORY;
        while (*written < cb) {
            const u32 n = std::min(cb - *written, kIoChunk);
            (void)g.mem->write_bytes(buf, data + *written, n);
            g.write_u32(buf + kIoChunk, 0);
            // ISequentialStream::Write (slot 4).
            const u32 hr = static_cast<u32>(g.call(stream, 4, {buf, n, buf + kIoChunk}));
            if (static_cast<i32>(hr) < 0) return hr;
            *written += n;
        }
        return S_OK;
    };
}

// ------------------------------------------------------------------ reader

GuestAddr out_string(ReaderObject& r, i32 slot_kind, std::u16string_view s) {
    if (r.epoch != r.engine.node_serial()) {
        r.epoch = r.engine.node_serial();
        for (GuestAddr p : r.owned) guest_free(r, p);
        r.owned.clear();
        r.strings.clear();
    }
    auto key = std::make_pair(slot_kind * 1000 + r.engine.attribute_index(), std::u16string(s));
    auto it = r.strings.find(key);
    if (it != r.strings.end()) return it->second;
    const GuestAddr p = guest_alloc(r, (s.size() + 1) * 2);
    if (!p) return 0;
    for (usize i = 0; i < s.size(); ++i) (void)r.g.mem->write_u16(p + 2 * i, s[i]);
    (void)r.g.mem->write_u16(p + 2 * s.size(), 0);
    r.owned.push_back(p);
    r.strings.emplace(std::move(key), p);
    return p;
}

/// The encoding options of a CreateXmlReaderInputWithEncoding* object (a
/// NULL name forces nothing: input-name-null succeeds).
ReaderInput input_options(const InputObject& input) {
    if (input.by_name && input.name) return reader_input_for_name({}, *input.name, input.hint, input.base_uri);
    return reader_input_for_codepage({}, input.by_name ? 0 : input.codepage, input.hint, input.base_uri);
}

void set_resolver(ReaderObject& r) {
    if (!r.held_resolver) {
        r.engine.set_resolver(nullptr);
        return;
    }
    ReaderObject* rp = &r;
    r.engine.set_resolver([rp](std::u16string_view base, std::u16string_view pub, std::u16string_view sys,
                               std::optional<ReaderInput>* out) -> u32 {
        const Guest& g = rp->g;
        auto put = [&](std::u16string_view s, GuestAddr at) {
            for (usize i = 0; i < s.size(); ++i) (void)g.mem->write_u16(at + 2 * i, s[i]);
            (void)g.mem->write_u16(at + 2 * s.size(), 0);
        };
        const u64 total = 2 * (base.size() + pub.size() + sys.size() + 3) + 16;
        Scratch s(total);
        if (!s.addr) return E_OUTOFMEMORY;
        const GuestAddr b = s.addr + 16;
        const GuestAddr p = b + 2 * (base.size() + 1);
        const GuestAddr y = p + 2 * (pub.size() + 1);
        put(base, b);
        put(pub, p);
        put(sys, y);
        g.write_ptr(s.addr, 0);
        // IXmlResolver::ResolveUri (slot 3): empty strings, never NULL (RCASE resolve lines).
        const u32 hr = static_cast<u32>(g.call(rp->held_resolver, 3, {b, p, y, s.addr}));
        if (static_cast<i32>(hr) < 0) return hr;
        const GuestAddr unk = static_cast<GuestAddr>(g.read_ptr(s.addr));
        if (!unk) return S_OK;  // ext_null
        GuestAddr stream = 0;
        ReaderInput in;
        if (auto input = find_as<InputObject>(unk, Kind::Input)) {
            if (stream_from(g, input->stream, kIID_XmlReaderInputPrivate, &stream) != S_OK) {
                g.release(unk);
                return E_NOINTERFACE;
            }
            in = input_options(*input);
        } else if (stream_from(g, unk, kIID_XmlReaderInputPrivate, &stream) != S_OK) {
            g.release(unk);
            return E_NOINTERFACE;
        }
        g.release(unk);
        const GuestAddr buf = guest_alloc(*rp, kIoChunk + 16);
        rp->io_bufs.push_back(buf);
        rp->resolved_streams.push_back(stream);
        in.source = guest_source(g, stream, buf);
        *out = std::move(in);
        return S_OK;
    });
}

u32 reader_set_input(Marshaler& m, ReaderObject& r) {
    const GuestAddr unk = m.arg_ptr(1);
    // Drop the previous input.
    r.engine.clear_input();
    r.g.release(r.stream);
    r.stream = 0;
    for (GuestAddr s : r.resolved_streams) r.g.release(s);
    r.resolved_streams.clear();
    r.g.release(r.held_resolver);
    r.held_resolver = 0;
    if (!unk) return S_OK;
    ReaderInput in;
    GuestAddr stream = 0;
    if (auto input = find_as<InputObject>(unk, Kind::Input)) {
        if (u32 hr = stream_from(r.g, input->stream, kIID_XmlReaderInputPrivate, &stream)) return hr;
        in = input_options(*input);
    } else {
        if (u32 hr = stream_from(r.g, unk, kIID_XmlReaderInputPrivate, &stream)) return hr;  // setinput-reader
    }
    if (!r.read_buf) r.read_buf = guest_alloc(r, kIoChunk + 16);
    r.stream = stream;
    if (r.resolver) {
        r.held_resolver = r.resolver;
        r.g.add_ref(r.held_resolver);
    }
    set_resolver(r);
    in.source = guest_source(r.g, stream, r.read_buf);
    if (r.multi_language && in.bad_encoding)
        log_unimplemented_once("IXmlReader::SetInput", "encodings through IMultiLanguage2 (MX_E_ENCODINGSIGNATURE)");
    r.engine.set_input(std::move(in));
    return S_OK;
}

i64 arg_long_ptr(Marshaler& m, usize i) {
    return m.cpu_is_64bit() ? static_cast<i64>(m.arg(i)) : static_cast<i64>(static_cast<i32>(m.arg32(i)));
}

u32 reader_get_property(Marshaler& m, ReaderObject& r) {
    const u32 prop = m.arg32(1);
    const GuestAddr out = m.arg_ptr(2);
    if (!out) return E_INVALIDARG;  // "getprop null"
    i64 v = 0;
    if (prop == XmlReaderProperty_MultiLanguage) v = static_cast<i64>(r.multi_language);
    else if (prop == XmlReaderProperty_XmlResolver) v = static_cast<i64>(r.resolver);
    else if (u32 hr = r.engine.get_property(prop, &v)) return hr;  // E_NOTIMPL, out untouched
    r.g.write_ptr(out, static_cast<u64>(v));
    return S_OK;
}

u32 reader_set_property(Marshaler& m, ReaderObject& r) {
    const u32 prop = m.arg32(1);
    const i64 value = arg_long_ptr(m, 2);
    if (prop == XmlReaderProperty_MultiLanguage || prop == XmlReaderProperty_XmlResolver) {
        if (r.engine.has_input()) return E_ACCESSDENIED;
        if (prop == XmlReaderProperty_MultiLanguage) r.multi_language = static_cast<GuestAddr>(value);
        else r.resolver = static_cast<GuestAddr>(value);
        return S_OK;
    }
    return r.engine.set_property(prop, value);
}

u32 reader_string(Marshaler& m, ReaderObject& r, int which) {
    const GuestAddr pp = m.arg_ptr(1);
    const GuestAddr pcch = m.arg_ptr(2);
    if (!pp) return E_INVALIDARG;  // getlocal-nullptr, getvalue-null
    std::u16string_view v;
    const bool was_error = r.engine.in_error_state();
    u32 hr = S_OK;
    switch (which) {
        case 0: hr = r.engine.get_qualified_name(&v); break;
        case 1: hr = r.engine.get_namespace_uri(&v); break;
        case 2: hr = r.engine.get_local_name(&v); break;
        case 3: hr = r.engine.get_prefix(&v); break;
        case 4: hr = r.engine.get_value(&v); break;
        default: hr = r.engine.get_base_uri(&v); break;
    }
    if (hr != S_OK && !was_error) {
        // A value found malformed by this call: no string (err_amp_alone).
        r.g.write_ptr(pp, 0);
        if (pcch) r.g.write_u32(pcch, 0);
        return hr;
    }
    const GuestAddr s = out_string(r, which, v);
    if (!s) return E_OUTOFMEMORY;
    r.g.write_ptr(pp, s);
    if (pcch) r.g.write_u32(pcch, static_cast<u32>(v.size()));
    return hr;
}

u32 reader_out_u32(Marshaler& m, ReaderObject& r, u32 (ReaderEngine::*fn)(u32*)) {
    const GuestAddr out = m.arg_ptr(1);
    if (!out) return E_INVALIDARG;  // gettype-null, getdepth-null, getline-null, getac-null
    u32 v = 0;
    const u32 hr = (r.engine.*fn)(&v);
    r.g.write_u32(out, v);
    return hr;
}

u32 reader_read_value_chunk(Marshaler& m, ReaderObject& r) {
    const GuestAddr buf = m.arg_ptr(1);
    const u32 cap = m.arg32(2);
    const GuestAddr pread = m.arg_ptr(3);
    if (!buf || !pread) return E_INVALIDARG;  // chunk-null-buf, chunk-null-read
    std::u16string tmp(cap, u'\0');
    u32 got = 0;
    bool wrote = false;
    const u32 hr = r.engine.read_value_chunk(tmp.data(), cap, &got, &wrote);
    if (wrote) {
        for (u32 i = 0; i < got; ++i) (void)r.g.mem->write_u16(buf + 2ull * i, tmp[i]);
        r.g.write_u32(pread, got);
    }
    return hr;
}

/// IXmlReader implemented by the guest, for WriteNode / WriteAttributes.
class GuestReaderView final : public ReaderView {
public:
    GuestReaderView(const Guest& g, GuestAddr reader) : m_g(g), m_reader(reader), m_scratch(32) {}
    u32 read(u32* type) override { return out_u32(6, type); }
    u32 node_type(u32* type) override { return out_u32(7, type); }
    u32 move_to_first_attribute() override { return static_cast<u32>(m_g.call(m_reader, 8, {})); }
    u32 move_to_next_attribute() override { return static_cast<u32>(m_g.call(m_reader, 9, {})); }
    u32 move_to_element() override { return static_cast<u32>(m_g.call(m_reader, 11, {})); }
    u32 qualified_name(std::u16string* out) override { return str(12, out); }
    u32 namespace_uri(std::u16string* out) override { return str(13, out); }
    u32 local_name(std::u16string* out) override { return str(14, out); }
    u32 prefix(std::u16string* out) override { return str(15, out); }
    u32 value(std::u16string* out) override { return str(16, out); }
    bool is_default() override { return static_cast<u32>(m_g.call(m_reader, 19, {})) != 0; }
    bool is_empty_element() override { return static_cast<u32>(m_g.call(m_reader, 20, {})) != 0; }
    u32 depth(u32* out) override { return out_u32(24, out); }

private:
    u32 out_u32(u32 slot, u32* out) {
        if (!m_scratch.addr) return E_OUTOFMEMORY;
        m_g.write_u32(m_scratch.addr, 0);
        const u32 hr = static_cast<u32>(m_g.call(m_reader, slot, {m_scratch.addr}));
        *out = m_g.read_u32(m_scratch.addr);
        return hr;
    }
    u32 str(u32 slot, std::u16string* out) {
        if (!m_scratch.addr) return E_OUTOFMEMORY;
        m_g.write_ptr(m_scratch.addr, 0);
        m_g.write_u32(m_scratch.addr + 8, 0);
        const u32 hr = static_cast<u32>(m_g.call(m_reader, slot, {m_scratch.addr, m_scratch.addr + 8}));
        const GuestAddr p = static_cast<GuestAddr>(m_g.read_ptr(m_scratch.addr));
        const u32 n = m_g.read_u32(m_scratch.addr + 8);
        *out = p ? m_g.read_wchars(p, n) : std::u16string();
        return hr;
    }
    Guest m_g;
    GuestAddr m_reader;
    Scratch m_scratch;
};

u32 dispatch_reader(const std::string& method, Marshaler& m, ReaderObject& r) {
    if (method == "SetInput") return reader_set_input(m, r);
    if (method == "GetProperty") return reader_get_property(m, r);
    if (method == "SetProperty") return reader_set_property(m, r);
    if (method == "Read") {
        const GuestAddr out = m.arg_ptr(1);
        u32 t = 0xFFFFFFFFu;
        const u32 hr = r.engine.read(&t);
        if (out && t != 0xFFFFFFFFu) r.g.write_u32(out, t);
        return hr;
    }
    if (method == "GetNodeType") return reader_out_u32(m, r, &ReaderEngine::node_type);
    if (method == "MoveToFirstAttribute") return r.engine.move_to_first_attribute();
    if (method == "MoveToNextAttribute") return r.engine.move_to_next_attribute();
    if (method == "MoveToAttributeByName") {
        const auto local = r.g.read_wstr(m.arg_ptr(1));
        if (!local) return E_INVALIDARG;  // "byname null"
        const auto ns = r.g.read_wstr(m.arg_ptr(2));
        return r.engine.move_to_attribute_by_name(*local, ns.value_or(u""));
    }
    if (method == "MoveToElement") return r.engine.move_to_element();
    if (method == "GetQualifiedName") return reader_string(m, r, 0);
    if (method == "GetNamespaceUri") return reader_string(m, r, 1);
    if (method == "GetLocalName") return reader_string(m, r, 2);
    if (method == "GetPrefix") return reader_string(m, r, 3);
    if (method == "GetValue") return reader_string(m, r, 4);
    if (method == "ReadValueChunk") return reader_read_value_chunk(m, r);
    if (method == "GetBaseUri") return reader_string(m, r, 5);
    if (method == "IsDefault") return r.engine.is_default() ? 1u : 0u;
    if (method == "IsEmptyElement") return r.engine.is_empty_element() ? 1u : 0u;
    if (method == "GetLineNumber") return reader_out_u32(m, r, &ReaderEngine::line_number);
    if (method == "GetLinePosition") return reader_out_u32(m, r, &ReaderEngine::line_position);
    if (method == "GetAttributeCount") return reader_out_u32(m, r, &ReaderEngine::attribute_count);
    if (method == "GetDepth") return reader_out_u32(m, r, &ReaderEngine::depth);
    if (method == "IsEOF") return r.engine.is_eof() ? 1u : 0u;
    return E_NOTIMPL;
}

// ------------------------------------------------------------------ writer

u32 writer_set_output(Marshaler& m, WriterObject& w) {
    const GuestAddr unk = m.arg_ptr(1);
    if (!unk) {
        w.engine->set_output(std::nullopt);  // completes the document (output_null)
        w.g.release(w.stream);
        w.stream = 0;
        return S_OK;
    }
    GuestAddr stream = 0;
    std::optional<WriterOutput> out;
    if (auto output = find_as<OutputObject>(unk, Kind::Output)) {
        if (u32 hr = stream_from(w.g, output->stream, kIID_XmlWriterOutputPrivate, &stream)) return hr;
        if (!w.write_buf) w.write_buf = guest_alloc(w, kIoChunk + 16);
        ByteSink sink = guest_sink(w.g, stream, w.write_buf);
        if (output->by_name && output->name) out = writer_output_for_name(sink, *output->name);
        else if (output->by_name) out = writer_output_for_codepage(sink, kCpUtf8);
        else out = writer_output_for_codepage(sink, output->codepage);
    } else {
        if (u32 hr = stream_from(w.g, unk, kIID_XmlWriterOutputPrivate, &stream)) return hr;  // setoutput-reader
        if (!w.write_buf) w.write_buf = guest_alloc(w, kIoChunk + 16);
        out = writer_output_for_codepage(guest_sink(w.g, stream, w.write_buf), kCpUtf8);
    }
    w.engine->set_output(std::move(out));
    w.g.release(w.stream);
    w.stream = stream;
    return S_OK;
}

WStr wstr_arg(const std::optional<std::u16string>& s) { return s ? WStr(std::u16string_view(*s)) : WStr(); }

struct ReaderArg {
    std::shared_ptr<ReaderObject> own;
    std::unique_ptr<GuestReaderView> guest;
    ReaderView* view{nullptr};
};

ReaderArg reader_arg(const Guest& g, GuestAddr p) {
    ReaderArg a;
    if (!p) return a;
    if ((a.own = find_as<ReaderObject>(p, Kind::Reader))) {
        a.view = &a.own->engine;
        return a;
    }
    a.guest = std::make_unique<GuestReaderView>(g, p);
    a.view = a.guest.get();
    return a;
}

u32 dispatch_writer(const std::string& method, Marshaler& m, WriterObject& w) {
    const Guest& g = w.g;
    WriterEngine& e = *w.engine;
    auto s = [&](usize i) { return g.read_wstr(m.arg_ptr(i)); };
    if (method == "SetOutput") return writer_set_output(m, w);
    if (method == "GetProperty") {
        const u32 prop = m.arg32(1);
        const GuestAddr out = m.arg_ptr(2);
        if (!out) return E_INVALIDARG;  // "WAPI getprop null"
        i64 v = 0;
        if (prop == XmlWriterProperty_MultiLanguage) v = static_cast<i64>(w.multi_language);
        else if (u32 hr = e.get_property(prop, &v)) return hr;
        g.write_ptr(out, static_cast<u64>(v));
        return S_OK;
    }
    if (method == "SetProperty") {
        const u32 prop = m.arg32(1);
        const i64 value = arg_long_ptr(m, 2);
        const u32 hr = e.set_property(prop, value);
        if (hr == S_OK && prop == XmlWriterProperty_MultiLanguage) w.multi_language = static_cast<GuestAddr>(value);
        return hr;
    }
    if (method == "WriteAttributes" || method == "WriteNode" || method == "WriteNodeShallow") {
        ReaderArg r = reader_arg(g, m.arg_ptr(1));
        const bool defaults = m.arg32(2) != 0;
        if (method == "WriteAttributes") return e.write_attributes(r.view, defaults);
        if (method == "WriteNode") return e.write_node(r.view, defaults);
        return e.write_node_shallow(r.view, defaults);
    }
    if (method == "WriteCData") return e.write_cdata(wstr_arg(s(1)));
    if (method == "WriteCharEntity") return e.write_char_entity(static_cast<char16_t>(m.arg32(1)));
    if (method == "WriteChars" || method == "WriteRawChars") {
        const GuestAddr p = m.arg_ptr(1);
        const u32 n = m.arg32(2);
        const std::u16string chars = p ? g.read_wchars(p, n) : std::u16string();
        const char16_t* cp = p ? chars.data() : nullptr;
        return method == "WriteChars" ? e.write_chars(cp, n) : e.write_raw_chars(cp, n);
    }
    if (method == "WriteComment") return e.write_comment(wstr_arg(s(1)));
    if (method == "WriteDocType") return e.write_doc_type(wstr_arg(s(1)), wstr_arg(s(2)), wstr_arg(s(3)), wstr_arg(s(4)));
    if (method == "WriteEndDocument") return e.write_end_document();
    if (method == "WriteEntityRef") return e.write_entity_ref(wstr_arg(s(1)));
    if (method == "WriteName") return e.write_name(wstr_arg(s(1)));
    if (method == "WriteNmToken") return e.write_nm_token(wstr_arg(s(1)));
    if (method == "WriteProcessingInstruction") return e.write_processing_instruction(wstr_arg(s(1)), wstr_arg(s(2)));
    if (method == "WriteQualifiedName") return e.write_qualified_name(wstr_arg(s(1)), wstr_arg(s(2)));
    if (method == "WriteRaw") return e.write_raw(wstr_arg(s(1)));
    if (method == "WriteStartDocument") return e.write_start_document(m.arg32(1));
    if (method == "WriteString") return e.write_string(wstr_arg(s(1)));
    if (method == "WriteSurrogateCharEntity")
        return e.write_surrogate_char_entity(static_cast<char16_t>(m.arg32(1)), static_cast<char16_t>(m.arg32(2)));
    if (method == "WriteWhitespace") return e.write_whitespace(wstr_arg(s(1)));
    if (method == "Flush") return e.flush();
    if (w.kind == Kind::Lite) {
        auto counted = [&](usize pi, usize ni) { return g.read_wchars(m.arg_ptr(pi), m.arg32(ni)); };
        if (method == "WriteAttributeString") {
            const GuestAddr v = m.arg_ptr(3);
            const std::u16string value = v ? counted(3, 4) : std::u16string();
            return e.lite_write_attribute_string(counted(1, 2), v ? WStr(std::u16string_view(value)) : WStr());
        }
        if (method == "WriteElementString") return e.lite_write_element_string(counted(1, 2), wstr_arg(s(3)));
        if (method == "WriteEndElement") return e.lite_write_end_element(counted(1, 2));
        if (method == "WriteFullEndElement") return e.lite_write_full_end_element(counted(1, 2));
        if (method == "WriteStartElement") return e.lite_write_start_element(counted(1, 2));
        return E_NOTIMPL;
    }
    if (method == "WriteAttributeString")
        return e.write_attribute_string(wstr_arg(s(1)), wstr_arg(s(2)), wstr_arg(s(3)), wstr_arg(s(4)));
    if (method == "WriteElementString")
        return e.write_element_string(wstr_arg(s(1)), wstr_arg(s(2)), wstr_arg(s(3)), wstr_arg(s(4)));
    if (method == "WriteEndElement") return e.write_end_element();
    if (method == "WriteFullEndElement") return e.write_full_end_element();
    if (method == "WriteStartElement") return e.write_start_element(wstr_arg(s(1)), wstr_arg(s(2)), wstr_arg(s(3)));
    return E_NOTIMPL;
}

// ---------------------------------------------------------------- dispatch

u32 dispatch(Kind k, const std::string& method, Marshaler& m) {
    const GuestAddr self = m.arg_ptr(0);
    auto obj = find(self);
    if (!obj || obj->kind != k) return E_POINTER;
    if (method == "QueryInterface") return query_interface(m, *obj);
    if (method == "AddRef") return ++obj->refs;
    if (method == "Release") return release_object(self);
    if (k == Kind::Reader) return dispatch_reader(method, m, static_cast<ReaderObject&>(*obj));
    if (k == Kind::Writer || k == Kind::Lite) return dispatch_writer(method, m, static_cast<WriterObject&>(*obj));
    return E_NOTIMPL;
}

// ----------------------------------------------------------------- exports

u32 create_reader(Marshaler& m) {
    const GuestAddr riid = m.arg_ptr(0);
    const GuestAddr ppv = m.arg_ptr(1);
    const GuestAddr malloc_iface = m.arg_ptr(2);
    if (!ppv || !riid) return E_INVALIDARG;  // "API create null ppv"
    Guest g{&m.memory(), m.cpu_is_64bit()};
    const Guid iid = g.read_guid(riid);
    if (iid != kIID_IUnknown && iid != kIID_IXmlReader) {
        g.write_ptr(ppv, 0);  // "API create writer-iid ... out=NULL"
        return E_NOINTERFACE;
    }
    auto r = std::make_shared<ReaderObject>();
    r->kind = Kind::Reader;
    if (u32 hr = publish(r, m, malloc_iface)) return hr;
    g.write_ptr(ppv, r->self);
    return S_OK;
}

u32 create_writer(Marshaler& m) {
    const GuestAddr riid = m.arg_ptr(0);
    const GuestAddr ppv = m.arg_ptr(1);
    const GuestAddr malloc_iface = m.arg_ptr(2);
    if (!ppv || !riid) return E_INVALIDARG;  // "WAPI create null ppv"
    Guest g{&m.memory(), m.cpu_is_64bit()};
    const Guid iid = g.read_guid(riid);
    Kind k;
    if (iid == kIID_IUnknown || iid == kIID_IXmlWriter) k = Kind::Writer;
    else if (iid == kIID_IXmlWriterLite) k = Kind::Lite;  // "WAPI create lite"
    else {
        g.write_ptr(ppv, 0);  // "WAPI create reader-iid ... out=NULL"
        return E_NOINTERFACE;
    }
    auto w = std::make_shared<WriterObject>();
    w->kind = k;
    w->engine = std::make_unique<WriterEngine>(k == Kind::Lite);
    if (u32 hr = publish(w, m, malloc_iface)) return hr;
    g.write_ptr(ppv, w->self);
    return S_OK;
}

u32 create_input(Marshaler& m, bool by_name) {
    const GuestAddr stream = m.arg_ptr(0);
    const GuestAddr malloc_iface = m.arg_ptr(1);
    const GuestAddr pp = m.arg_ptr(5);
    if (!pp || !stream) return E_INVALIDARG;  // input-cp-null-out, input-cp-null-stream
    Guest g{&m.memory(), m.cpu_is_64bit()};
    auto in = std::make_shared<InputObject>();
    in->kind = Kind::Input;
    in->by_name = by_name;
    if (by_name) in->name = g.read_wstr(m.arg_ptr(2));
    else in->codepage = m.arg32(2);
    in->hint = m.arg32(3) != 0;
    in->base_uri = g.read_wstr(m.arg_ptr(4)).value_or(u"");
    if (u32 hr = publish(in, m, malloc_iface)) return hr;
    in->stream = stream;
    g.add_ref(stream);
    g.write_ptr(pp, in->self);
    return S_OK;
}

u32 create_output(Marshaler& m, bool by_name) {
    const GuestAddr stream = m.arg_ptr(0);
    const GuestAddr malloc_iface = m.arg_ptr(1);
    const GuestAddr pp = m.arg_ptr(3);
    if (!pp || !stream) return E_INVALIDARG;  // output-cp-null-out, output-cp-null-stream
    Guest g{&m.memory(), m.cpu_is_64bit()};
    auto out = std::make_shared<OutputObject>();
    out->kind = Kind::Output;
    out->by_name = by_name;
    if (by_name) out->name = g.read_wstr(m.arg_ptr(2));
    else out->codepage = m.arg32(2);
    if (u32 hr = publish(out, m, malloc_iface)) return hr;
    out->stream = stream;
    g.add_ref(stream);
    g.write_ptr(pp, out->self);
    return S_OK;
}

} // namespace

void set_xmllite_runtime(XmlLiteRuntime rt) { runtime() = std::move(rt); }

DllExports create_xmllite_thunks(ThunkRegistry& registry) {
    // The vtables hold this registry's thunk addresses: registering the DLL
    // again (a new registry and guest memory) starts with none.
    {
        std::lock_guard lock(reg().mutex);
        reg().vtables.clear();
        reg().objects.clear();
    }
    g_registry = &registry;
    DllExports exports;
    const auto add = [&](const char* name, u16 ordinal, u16 bytes, u32 (*fn)(Marshaler&)) {
        exports.entries.push_back(ExportEntry{name, ordinal, [fn](Marshaler& m) { m.set_return(fn(m)); }, bytes});
    };
    add("CreateXmlReader", 1, 12, create_reader);
    add("CreateXmlReaderInputWithEncodingCodePage", 2, 24, [](Marshaler& m) { return create_input(m, false); });
    add("CreateXmlReaderInputWithEncodingName", 3, 24, [](Marshaler& m) { return create_input(m, true); });
    add("CreateXmlWriter", 4, 12, create_writer);
    add("CreateXmlWriterOutputWithEncodingCodePage", 5, 16, [](Marshaler& m) { return create_output(m, false); });
    add("CreateXmlWriterOutputWithEncodingName", 6, 16, [](Marshaler& m) { return create_output(m, true); });
    for (Kind k : {Kind::Reader, Kind::Writer, Kind::Lite, Kind::Input, Kind::Output}) {
        for (const XmlLiteMethod& meth : methods_of(k)) {
            ExportEntry e{thunk_name(k, meth.name), 0,
                          [k, method = std::string(meth.name)](Marshaler& m) { m.set_return(dispatch(k, method, m)); },
                          meth.stdcall_bytes};
            e.internal = true;
            exports.entries.push_back(std::move(e));
        }
    }
    return exports;
}

} // namespace vitreo::winapi::xmllite
