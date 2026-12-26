// SPDX-License-Identifier: LGPL-2.1-only
/// @file d3d11_capture.cpp
/// @brief DIAGNOSTIC: the deferred command-list capture (d3d11_capture.hpp).

#include "winapi/graphics/d3d11/d3d11_capture.hpp"

#include "core/memory/guest_memory.hpp"
#include "winapi/core/marshaler.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

#include <pthread.h>
#include <stdlib.h>
#include <unistd.h>

namespace vitreo::winapi::inline d3d11::capture {

namespace {

constexpr char kMagic[8] = {'V', 'T', 'D', '3', 'C', 'A', 'P', '1'};
constexpr const char* kNowMarker = "/tmp/vitreo-d3d11-capture-now";
constexpr i64 kPollMs = 250;
/// After the window: how long ExecuteCommandLists of its lists are still
/// collected before the file is written.
constexpr i64 kGraceMs = 750;
constexpr usize kMaxBytecode = usize{64} << 20;

constexpr CreateSchema make(std::initializer_list<ArgRole> roles, u32 desc = 0,
                            u32 fallback = 0, u8 size_arg = 0) {
    CreateSchema s{};
    s.arg_count = static_cast<u8>(roles.size());
    u8 i = 0;
    for (const ArgRole role : roles) {
        s.roles[i] = role;
        if (role == ArgRole::Out) s.out_arg = i;
        ++i;
    }
    s.desc_bytes = desc;
    s.desc_fallback = fallback != 0 ? fallback : desc;
    s.size_arg = size_arg;
    return s;
}

using R = ArgRole;
// Description sizes: d3d11.h / d3d11_1.h / d3d11_3.h structures.
constexpr CreateSchema kBuffer = make({R::Desc, R::BufferInit, R::Out}, 24);
constexpr CreateSchema kTexture1D = make({R::Desc, R::Null, R::Out}, 32);
constexpr CreateSchema kTexture2D = make({R::Desc, R::Null, R::Out}, 44);
constexpr CreateSchema kTexture3D = make({R::Desc, R::Null, R::Out}, 36);
// SRV/UAV/RTV: the larger *_DESC1 when readable (CreateShaderResourceView1
// and its kin forward here), else the D3D11.0 size.
constexpr CreateSchema kSrv = make({R::Object, R::Desc, R::Out}, 28, 24);
constexpr CreateSchema kUav = make({R::Object, R::Desc, R::Out}, 24, 20);
constexpr CreateSchema kRtv = make({R::Object, R::Desc, R::Out}, 24, 20);
constexpr CreateSchema kDsv = make({R::Object, R::Desc, R::Out}, 24);
constexpr CreateSchema kInputLayout =
    make({R::Elements, R::Scalar, R::Bytecode, R::Scalar, R::Out}, 0, 0, 1);
constexpr CreateSchema kShader =
    make({R::Bytecode, R::Scalar, R::Null, R::Out}, 0, 0, 1);
constexpr CreateSchema kBlend = make({R::Desc, R::Out}, 264);
constexpr CreateSchema kBlend1 = make({R::Desc, R::Out}, 328);
constexpr CreateSchema kDepthStencil = make({R::Desc, R::Out}, 52);
constexpr CreateSchema kRasterizer = make({R::Desc, R::Out}, 40);
constexpr CreateSchema kRasterizer1 = make({R::Desc, R::Out}, 44);
constexpr CreateSchema kRasterizer2 = make({R::Desc, R::Out}, 48);
constexpr CreateSchema kSampler = make({R::Desc, R::Out}, 52);
constexpr CreateSchema kQuery = make({R::Desc, R::Out}, 12, 8);
constexpr CreateSchema kPredicate = make({R::Desc, R::Out}, 8);

/// The guest's bitness, from the creates journaled (one per process).
std::atomic<bool> g_is_64bit{true};

i64 now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

struct Journal {
    std::mutex mutex;
    std::unordered_map<u64, Object> objects;
    u64 sequence{0};
};

Journal& journal() {
    static Journal* j = new Journal();
    return *j;
}

enum class Phase : u8 { Idle, Open, Grace };

struct Session {
    std::mutex mutex;
    std::atomic<Phase> phase{Phase::Idle};
    std::atomic<i64> next_poll{0};
    i64 start{0};
    std::vector<List> lists;
    std::unordered_set<u64> list_set;
    std::vector<Execute> executes;
    std::unordered_map<u64, Object> objects;
    u64 missing{0};
    u64 next_sequence{0};
};

Session& session() {
    static Session* s = new Session();
    return *s;
}

/// begin_for_test: journaling forced on, the window held open, the path.
std::atomic<bool> g_forced{false};
std::atomic<bool> g_held_open{false};
std::string& test_path() {
    static std::string* path = new std::string();
    return *path;
}

bool read_desc(GuestMemory& memory, GuestAddr at, const CreateSchema& schema,
               std::vector<u8>& out) {
    out.resize(schema.desc_bytes);
    if (memory.read_bytes(at, reinterpret_cast<Byte*>(out.data()), out.size())
            .is_ok()) {
        return true;
    }
    out.resize(schema.desc_fallback);
    return memory.read_bytes(at, reinterpret_cast<Byte*>(out.data()),
                             out.size()).is_ok();
}

u64 read_pointer(GuestMemory& memory, GuestAddr at, bool is_64bit) {
    if (is_64bit) {
        const auto v = memory.read_u64(at);
        return v.is_ok() ? v.value() : 0;
    }
    const auto v = memory.read_u32(at);
    return v.is_ok() ? v.value() : 0;
}

// --- File writing --------------------------------------------------------------

struct Writer {
    std::FILE* f;
    void bytes(const void* p, usize n) { (void)std::fwrite(p, 1, n, f); }
    void u8_(u8 v) { bytes(&v, 1); }
    void u16_(u16 v) { bytes(&v, 2); }
    void u32_(u32 v) { bytes(&v, 4); }
    void u64_(u64 v) { bytes(&v, 8); }
    void blob(const std::vector<u8>& b) {
        u32_(static_cast<u32>(b.size()));
        bytes(b.data(), b.size());
    }
};

int resource_rank(u16 slot) { return slot >= 3 && slot <= 6 ? 0 : 1; }

/// Write the session's capture (session mutex held) and reset it.
void write_locked(Session& s, bool is_64bit) {
    char path[1024];
    if (!test_path().empty()) {
        std::snprintf(path, sizeof(path), "%s", test_path().c_str());
    } else {
        std::snprintf(path, sizeof(path), "/tmp/vitreo-d3d11-capture.%d.bin",
                      static_cast<int>(::getpid()));
    }
    std::FILE* f = std::fopen(path, "wb");
    if (f == nullptr) {
        std::fprintf(stderr, "[d3d11-capture] cannot write %s\n", path);
    } else {
        Writer w{f};
        w.bytes(kMagic, sizeof(kMagic));
        w.u32_(kVersion);
        w.u32_(is_64bit ? 1u : 0u);
        std::vector<const Object*> objects;
        objects.reserve(s.objects.size());
        for (const auto& [address, object] : s.objects) objects.push_back(&object);
        std::sort(objects.begin(), objects.end(),
                  [](const Object* a, const Object* b) {
                      const int ra = resource_rank(a->slot);
                      const int rb = resource_rank(b->slot);
                      return ra != rb ? ra < rb : a->sequence < b->sequence;
                  });
        w.u32_(static_cast<u32>(objects.size()));
        for (const Object* o : objects) {
            w.u64_(o->address);
            w.u16_(o->slot);
            w.u8_(o->arg_count);
            for (u8 i = 0; i < o->arg_count; ++i) w.u64_(o->args[i]);
            w.u32_(static_cast<u32>(o->blobs.size()));
            for (const auto& b : o->blobs) w.blob(b);
        }
        u64 calls = 0;
        w.u32_(static_cast<u32>(s.lists.size()));
        for (const List& l : s.lists) {
            w.u64_(l.list);
            w.u64_(l.context);
            w.u64_(l.thread);
            w.u32_(l.restore);
            w.u32_(l.has_initial_state);
            w.u32_(static_cast<u32>(l.calls.size()));
            calls += l.calls.size();
            for (const Call& c : l.calls) {
                w.u16_(c.slot);
                w.u8_(c.arg_count);
                for (const u64 a : c.args) w.u64_(a);
                for (const u32 x : c.xmm) w.u32_(x);
            }
            w.u32_(static_cast<u32>(l.chunks.size()));
            for (const Chunk& c : l.chunks) {
                w.u64_(c.base);
                w.blob(c.bytes);
            }
        }
        w.u32_(static_cast<u32>(s.executes.size()));
        for (const Execute& e : s.executes) {
            w.u64_(e.context);
            w.u64_(e.list);
            w.u32_(e.restore);
        }
        std::fclose(f);
        std::fprintf(stderr,
                     "[d3d11-capture] wrote %s: %zu lists, %llu calls, %zu "
                     "executes, %zu objects, %llu objects not journaled\n",
                     path, s.lists.size(),
                     static_cast<unsigned long long>(calls),
                     s.executes.size(), objects.size(),
                     static_cast<unsigned long long>(s.missing));
    }
    s.lists.clear();
    s.list_set.clear();
    s.executes.clear();
    s.objects.clear();
    s.missing = 0;
    s.phase.store(Phase::Idle, std::memory_order_release);
}

/// Advance the session's phase by the clock (session mutex held). Writes
/// the file when the grace period ends.
void advance_locked(Session& s, i64 now) {
    if (g_held_open.load(std::memory_order_relaxed)) return;
    const Phase phase = s.phase.load(std::memory_order_relaxed);
    if (phase == Phase::Open && now >= s.start + kCaptureWindowMs) {
        s.phase.store(Phase::Grace, std::memory_order_release);
    }
    if (s.phase.load(std::memory_order_relaxed) == Phase::Grace &&
        now >= s.start + kCaptureWindowMs + kGraceMs) {
        write_locked(s, g_is_64bit.load(std::memory_order_relaxed));
    }
}

/// Copy @p address (and the objects it names) from the journal into the
/// session (both mutexes held, session's first).
void add_object(Session& s, Journal& j, u64 address, Synthesize synthesize,
                void* user) {
    if (address == 0 || s.objects.contains(address)) return;
    Object object;
    const auto found = j.objects.find(address);
    if (found != j.objects.end()) {
        object = found->second;
    } else if (synthesize == nullptr || !synthesize(user, address, object)) {
        ++s.missing;
        return;
    } else {
        object.address = address;
        object.sequence = ~u64{0} - (s.next_sequence++);
    }
    const CreateSchema* schema = create_schema(object.slot);
    s.objects.emplace(address, object);
    if (schema == nullptr) return;
    for (u8 i = 0; i < schema->arg_count; ++i) {
        if (schema->roles[i] == ArgRole::Object) {
            add_object(s, j, object.args[i], synthesize, user);
        }
    }
}

// --- File reading --------------------------------------------------------------

struct Reader {
    const u8* p;
    const u8* end;
    bool ok{true};
    void bytes(void* out, usize n) {
        if (!ok || static_cast<usize>(end - p) < n) {
            ok = false;
            std::memset(out, 0, n);
            return;
        }
        std::memcpy(out, p, n);
        p += n;
    }
    template <typename T>
    T get() {
        T v{};
        bytes(&v, sizeof(v));
        return v;
    }
    std::vector<u8> blob() {
        const u32 n = get<u32>();
        std::vector<u8> b;
        if (!ok || static_cast<usize>(end - p) < n) {
            ok = false;
            return b;
        }
        b.assign(p, p + n);
        p += n;
        return b;
    }
};

}  // namespace

const CreateSchema* create_schema(usize slot) {
    switch (slot) {
    case 3: return &kBuffer;
    case 4: return &kTexture1D;
    case 5: return &kTexture2D;
    case 6: return &kTexture3D;
    case 7: return &kSrv;
    case 8: return &kUav;
    case 9: return &kRtv;
    case 10: return &kDsv;
    case 11: return &kInputLayout;
    case 12: case 13: case 15: case 16: case 17: case 18: return &kShader;
    case 20: return &kBlend;
    case 21: return &kDepthStencil;
    case 22: return &kRasterizer;
    case 23: return &kSampler;
    case 24: return &kQuery;
    case 25: return &kPredicate;
    case 45: return &kBlend1;
    case 46: return &kRasterizer1;
    case 56: return &kRasterizer2;
    default: return nullptr;
    }
}

bool journaling() {
    if (g_forced.load(std::memory_order_relaxed)) return true;
    static const bool on = [] {
        const char* name = ::getprogname();
        if (name == nullptr || name[0] == '\0') return false;
        char marker[256];
        std::snprintf(marker, sizeof(marker), "/tmp/vitreo-d3d11-capture-%s",
                      name);
        const bool named = ::access(marker, F_OK) == 0;
        if (!named) {
            std::snprintf(marker, sizeof(marker), "/tmp/vitreo-d3d11-capture");
        }
        const bool present = named || ::access(marker, F_OK) == 0;
        if (present) {
            std::fprintf(stderr,
                         "[d3d11-capture] journaling D3D11 creates (%s); touch "
                         "%s to capture\n", marker, kNowMarker);
        }
        return present;
    }();
    return on;
}

void note_create(Marshaler& m, usize slot, GuestMemory& memory,
                 bool is_64bit) {
    const CreateSchema* schema = create_schema(slot);
    if (schema == nullptr || !journaling()) return;
    g_is_64bit.store(is_64bit, std::memory_order_relaxed);
    const u64 address =
        read_pointer(memory, m.arg_ptr(schema->out_arg + 1u), is_64bit);
    if (address == 0) return;
    Object object;
    object.address = address;
    object.slot = static_cast<u16>(slot);
    object.arg_count = schema->arg_count;
    const usize pointer = is_64bit ? 8u : 4u;
    for (u8 i = 0; i < schema->arg_count; ++i) {
        const u64 raw = m.arg(i + 1u);
        const GuestAddr at = static_cast<GuestAddr>(raw);
        u64& arg = object.args[i];
        switch (schema->roles[i]) {
        case ArgRole::Scalar:
        case ArgRole::Object:
            arg = raw;
            break;
        case ArgRole::Out:
        case ArgRole::Null:
            arg = 0;
            break;
        case ArgRole::Desc: {
            if (at == 0) break;
            std::vector<u8> desc;
            if (!read_desc(memory, at, *schema, desc)) break;
            object.blobs.push_back(std::move(desc));
            arg = object.blobs.size();
            break;
        }
        case ArgRole::BufferInit: {
            // D3D11_SUBRESOURCE_DATA.pSysMem of ByteWidth bytes (the buffer
            // description, argument 0, journaled first).
            if (at == 0 || object.blobs.empty() ||
                object.blobs[0].size() < 4) {
                break;
            }
            u32 width = 0;
            std::memcpy(&width, object.blobs[0].data(), 4);
            const GuestAddr data = static_cast<GuestAddr>(
                read_pointer(memory, at, is_64bit));
            if (data == 0 || width > kMaxInitialData) break;
            std::vector<u8> bytes(width);
            if (memory.read_bytes(data, reinterpret_cast<Byte*>(bytes.data()),
                                  bytes.size()).is_err()) {
                break;
            }
            object.blobs.push_back(std::move(bytes));
            arg = object.blobs.size();
            break;
        }
        case ArgRole::Elements: {
            const u32 count = static_cast<u32>(m.arg(schema->size_arg + 1u));
            const usize stride = pointer + 24u;
            if (at == 0 || count == 0 || count > 32) break;
            std::vector<u8> raw_elements(stride * count);
            if (memory.read_bytes(at, reinterpret_cast<Byte*>(raw_elements.data()),
                                  raw_elements.size()).is_err()) {
                break;
            }
            std::vector<std::vector<u8>> names;
            for (u32 e = 0; e < count; ++e) {
                u64 name = 0;
                std::memcpy(&name, raw_elements.data() + e * stride, pointer);
                std::memset(raw_elements.data() + e * stride, 0, pointer);
                std::vector<u8> text;
                for (usize k = 0; name != 0 && k < 256; ++k) {
                    const auto c = memory.read_u8(static_cast<GuestAddr>(name + k));
                    if (c.is_err() || c.value() == 0) break;
                    text.push_back(c.value());
                }
                text.push_back(0);
                names.push_back(std::move(text));
            }
            object.blobs.push_back(std::move(raw_elements));
            arg = object.blobs.size();
            for (auto& n : names) object.blobs.push_back(std::move(n));
            break;
        }
        case ArgRole::Bytecode: {
            // The length is the argument after the pointer (shaders:
            // pShaderBytecode, BytecodeLength; CreateInputLayout:
            // pShaderBytecodeWithInputSignature, BytecodeLength).
            const usize length = static_cast<usize>(m.arg(i + 2u));
            if (at == 0 || length == 0 || length > kMaxBytecode) break;
            std::vector<u8> code(length);
            if (memory.read_bytes(at, reinterpret_cast<Byte*>(code.data()),
                                  code.size()).is_err()) {
                break;
            }
            object.blobs.push_back(std::move(code));
            arg = object.blobs.size();
            break;
        }
        }
    }
    Journal& j = journal();
    const std::lock_guard lock(j.mutex);
    object.sequence = j.sequence++;
    j.objects[address] = std::move(object);
}

bool capture_open() {
    if (!journaling()) return false;
    Session& s = session();
    if (s.phase.load(std::memory_order_acquire) == Phase::Idle) return false;
    const std::lock_guard lock(s.mutex);
    advance_locked(s, now_ms());
    return s.phase.load(std::memory_order_relaxed) == Phase::Open;
}

bool capturing() {
    if (!journaling()) return false;
    Session& s = session();
    const i64 now = now_ms();
    if (s.phase.load(std::memory_order_acquire) == Phase::Idle) {
        i64 next = s.next_poll.load(std::memory_order_relaxed);
        if (now < next ||
            !s.next_poll.compare_exchange_strong(next, now + kPollMs)) {
            return false;
        }
        if (::access(kNowMarker, F_OK) != 0) return false;
        const std::lock_guard lock(s.mutex);
        if (s.phase.load(std::memory_order_relaxed) != Phase::Idle) {
            return s.phase.load(std::memory_order_relaxed) == Phase::Open;
        }
        (void)::unlink(kNowMarker);
        s.start = now;
        s.phase.store(Phase::Open, std::memory_order_release);
        std::fprintf(stderr, "[d3d11-capture] capture window open (%u ms)\n",
                     kCaptureWindowMs);
        return true;
    }
    const std::lock_guard lock(s.mutex);
    advance_locked(s, now);
    return s.phase.load(std::memory_order_relaxed) == Phase::Open;
}

void note_list(List list, Synthesize synthesize, void* user) {
    Session& s = session();
    const std::lock_guard lock(s.mutex);
    if (s.phase.load(std::memory_order_relaxed) != Phase::Open) return;
    list.thread = static_cast<u64>(::pthread_mach_thread_np(::pthread_self()));
    {
        Journal& j = journal();
        const std::lock_guard journal_lock(j.mutex);
        for (const u64 held : list.held) {
            add_object(s, j, held, synthesize, user);
        }
    }
    list.held.clear();
    s.list_set.insert(list.list);
    s.lists.push_back(std::move(list));
}

void note_execute(u64 context, u64 list, u32 restore) {
    Session& s = session();
    if (s.phase.load(std::memory_order_acquire) == Phase::Idle) return;
    const std::lock_guard lock(s.mutex);
    advance_locked(s, now_ms());
    if (s.phase.load(std::memory_order_relaxed) == Phase::Idle) return;
    if (!s.list_set.contains(list)) return;
    s.executes.push_back(Execute{context, list, restore});
}

void begin_for_test(const std::string& path) {
    g_forced.store(true);
    Session& s = session();
    const std::lock_guard lock(s.mutex);
    test_path() = path;
    g_held_open.store(true);
    s.start = now_ms();
    s.phase.store(Phase::Open, std::memory_order_release);
}

void write_for_test() {
    Session& s = session();
    const std::lock_guard lock(s.mutex);
    g_held_open.store(false);
    write_locked(s, g_is_64bit.load(std::memory_order_relaxed));
    test_path().clear();
    g_forced.store(false);
    Journal& j = journal();
    const std::lock_guard journal_lock(j.mutex);
    j.objects.clear();
}

bool read_file(const std::string& path, File& out, std::string& error) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (f == nullptr) {
        error = "cannot open " + path;
        return false;
    }
    std::vector<u8> data;
    std::array<u8, 1 << 16> buffer;
    for (;;) {
        const usize n = std::fread(buffer.data(), 1, buffer.size(), f);
        if (n == 0) break;
        data.insert(data.end(), buffer.begin(), buffer.begin() + n);
    }
    std::fclose(f);
    Reader r{data.data(), data.data() + data.size()};
    char magic[8];
    r.bytes(magic, sizeof(magic));
    if (!r.ok || std::memcmp(magic, kMagic, sizeof(kMagic)) != 0 ||
        r.get<u32>() != kVersion) {
        error = "not a version-1 capture";
        return false;
    }
    out.is_64bit = r.get<u32>();
    const u32 objects = r.get<u32>();
    for (u32 i = 0; r.ok && i < objects; ++i) {
        Object o;
        o.address = r.get<u64>();
        o.slot = r.get<u16>();
        o.arg_count = std::min<u8>(r.get<u8>(), 10);
        for (u8 a = 0; a < o.arg_count; ++a) o.args[a] = r.get<u64>();
        const u32 blobs = r.get<u32>();
        for (u32 b = 0; r.ok && b < blobs; ++b) o.blobs.push_back(r.blob());
        o.sequence = i;
        out.objects.push_back(std::move(o));
    }
    const u32 lists = r.get<u32>();
    for (u32 i = 0; r.ok && i < lists; ++i) {
        List l;
        l.list = r.get<u64>();
        l.context = r.get<u64>();
        l.thread = r.get<u64>();
        l.restore = r.get<u32>();
        l.has_initial_state = r.get<u32>();
        const u32 calls = r.get<u32>();
        for (u32 c = 0; r.ok && c < calls; ++c) {
            Call call;
            call.slot = r.get<u16>();
            call.arg_count = r.get<u8>();
            for (u64& a : call.args) a = r.get<u64>();
            for (u32& x : call.xmm) x = r.get<u32>();
            l.calls.push_back(call);
        }
        const u32 chunks = r.get<u32>();
        for (u32 c = 0; r.ok && c < chunks; ++c) {
            Chunk chunk;
            chunk.base = r.get<u64>();
            chunk.bytes = r.blob();
            l.chunks.push_back(std::move(chunk));
        }
        out.lists.push_back(std::move(l));
    }
    const u32 executes = r.get<u32>();
    for (u32 i = 0; r.ok && i < executes; ++i) {
        Execute e;
        e.context = r.get<u64>();
        e.list = r.get<u64>();
        e.restore = r.get<u32>();
        out.executes.push_back(e);
    }
    if (!r.ok) {
        error = "truncated capture";
        return false;
    }
    return true;
}

}  // namespace vitreo::winapi::d3d11::capture
