// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_d3d11_capture_replay.cpp
/// @brief The deferred command-list capture (d3d11_capture.hpp): a round
///        trip through the file, and DISABLED_ReplayCapture, the offline
///        replay of a capture taken from a guest.
///
/// DISABLED_ReplayCapture: VITREO_REPLAY_FILE=<capture.bin>
/// [VITREO_REPLAY_REPS=n] [VITREO_REPLAY_SERIAL=1]. Recreates every object of
/// the capture on a fresh device, records each captured list on its own
/// deferred context -- one host thread per guest recording thread, as the
/// guest recorded them -- then executes them on the immediate context in the
/// captured order. Reports, per repetition, the recording wall time, the
/// recording CPU time per draw, and the execute time.

#include <gtest/gtest.h>

#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"
#include "graphics/contracts/backend_device.hpp"
#include "graphics/metal/metal_device.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/graphics/d3d11/d3d11.hpp"
#include "winapi/graphics/d3d11/d3d11_capture.hpp"
#include "winapi/graphics/d3d11/d3d11_internal.hpp"
#include "winapi/graphics/dxgi/dxgi.hpp"
#include "winapi/system/ntdll/object/handle.hpp"
#include "winapi/system/ntdll/object/shared_resource_handle.hpp"

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-const-variable"
#pragma clang diagnostic ignored "-Wunused-variable"
#include "vt_feedback_shaders.h"
#include "../../oracle_data/d3d11_array_window_shaders.h"
#pragma clang diagnostic pop

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <unistd.h>

namespace vitreo::winapi::d3d11_test {
namespace {

namespace cap = d3d11::capture;
using vitreo::u8;
using vitreo::u16;
using vitreo::u32;
using vitreo::u64;
using vitreo::usize;

constexpr u32 kUploadMappedBlock = 0xFFFFu;
constexpr u32 kDebugMarker = 0xFFFEu;
constexpr usize kStackBytes = 0x4000;

[[nodiscard]] bool is_draw(u16 slot) {
    return slot == 12 || slot == 13 || slot == 20 || slot == 21 ||
           (slot >= 38 && slot <= 40);
}

/// One host thread's guest CPU: its own registers, stack and marshaler.
struct Worker {
    cpu::CpuState cpu{};
    std::unique_ptr<Marshaler> marshaler;
    GuestAddr stack{0};
    GuestAddr scratch{0};
};

class CaptureReplayTest : public ::testing::Test {
protected:
    void SetUp() override {
        if (!::vitreo::graphics::MetalDevice::instance().available()) {
            GTEST_SKIP() << "no Metal device";
        }
        ::vitreo::graphics::set_active_backend_device(&::vitreo::graphics::MetalDevice::instance());
        handles.set_close_callback([](Handle, HandleType type, void* object) {
            if (type == HandleType::SharedResource) {
                release_shared_resource_handle_object(object);
            }
            return true;
        });
        dxgi = std::make_unique<DxgiManager>(
            memory, true,
            dxgi::AdapterInfo{
                .description = "Metal GPU",
                .vendor_id = dxgi::VENDOR_ID_APPLE,
                .dedicated_video_memory = 8ull * 1024 * 1024 * 1024,
            });
        d3d11 = std::make_unique<D3D11Manager>(
            memory, true, ::vitreo::graphics::MetalDevice::instance(), *dxgi);
        d3d11->set_handle_table(&handles);
        GuestAddr thunk = 0x70000010;
        DxgiManager::MethodThunks dxgi_thunks{};
        fill(dxgi_thunks, thunk);
        dxgi->set_method_thunks(dxgi_thunks);
        D3D11Manager::MethodThunks d3d11_thunks{};
        fill(d3d11_thunks, thunk);
        d3d11->set_method_thunks(d3d11_thunks);
        reserve(usize{64} << 20);
        main = make_worker();

        const GuestAddr device_out = out_slot();
        const GuestAddr level_out = out_slot();
        const GuestAddr context_out = out_slot();
        std::array<u64, 10> args{};
        args[1] = d3d11::DRIVER_TYPE_HARDWARE;
        args[6] = d3d11::SDK_VERSION;
        args[7] = device_out;
        args[8] = level_out;
        args[9] = context_out;
        set_args(*main, args, 10, {});
        d3d11->impl_D3D11CreateDevice(*main->marshaler);
        ASSERT_EQ(static_cast<u32>(main->cpu.gpr.rax), d3d11::S_OK);
        device = read_ptr(device_out);
        immediate = read_ptr(context_out);
        ASSERT_NE(device, 0u);
        ASSERT_NE(immediate, 0u);
    }
    void TearDown() override {
        if (d3d11 != nullptr) {
            (void)::vitreo::graphics::MetalDevice::instance().wait_idle();
        }
    }

    template <typename Thunks>
    static void fill(Thunks& thunks, GuestAddr& next) {
        auto* fields = reinterpret_cast<GuestAddr*>(&thunks);
        for (usize i = 0; i < sizeof(Thunks) / sizeof(GuestAddr); ++i) {
            fields[i] = next;
            next += 0x10;
        }
    }

    /// Map @p bytes more of bump-allocated guest memory.
    void reserve(usize bytes) {
        bytes = (bytes + 0xFFFFu) & ~usize{0xFFFF};
        const GuestAddr base = memory.map_first_fit(
            0x10000000ull, bytes, MemoryProtection::ReadWrite);
        ASSERT_NE(base, 0u);
        m_next = base;
        m_end = base + bytes;
    }
    GuestAddr put(const void* bytes, usize size) {
        const usize rounded = (std::max<usize>(size, 1) + 15) & ~usize{15};
        if (m_next + rounded > m_end) reserve(std::max(rounded, usize{64} << 20));
        const GuestAddr at = m_next;
        m_next += rounded;
        if (size != 0 && bytes != nullptr) {
            EXPECT_TRUE(memory.write_bytes(at, static_cast<const Byte*>(bytes),
                                           size).is_ok());
        }
        return at;
    }
    GuestAddr out_slot() {
        const u64 zero = 0;
        return put(&zero, sizeof(zero));
    }
    [[nodiscard]] GuestAddr read_ptr(GuestAddr at) {
        return static_cast<GuestAddr>(memory.read_u64(at).value());
    }

    std::unique_ptr<Worker> make_worker() {
        auto w = std::make_unique<Worker>();
        w->stack = put(nullptr, kStackBytes);
        w->scratch = put(nullptr, 64);
        w->cpu.mode = cpu::CpuMode::Long;
        w->cpu.gpr.rsp = w->stack + kStackBytes / 2;
        w->marshaler = std::make_unique<Marshaler>(memory);
        w->marshaler->attach_cpu(w->cpu);
        return w;
    }
    /// x64: This and the first three arguments in RCX, RDX, R8, R9, the rest
    /// at RSP + 0x28 + 8(n-4); XMM0-3 low words.
    void set_args(Worker& w, const std::array<u64, 10>& args, usize count,
                  const std::array<u32, 4>& xmm) {
        w.cpu.gpr.rcx = args[0];
        w.cpu.gpr.rdx = count > 1 ? args[1] : 0;
        w.cpu.gpr.r8 = count > 2 ? args[2] : 0;
        w.cpu.gpr.r9 = count > 3 ? args[3] : 0;
        for (usize i = 4; i < count; ++i) {
            (void)memory.write_u64(w.cpu.gpr.rsp + 0x28 + (i - 4) * 8, args[i]);
        }
        for (usize i = 0; i < xmm.size(); ++i) w.cpu.sse.xmm[i].u32_[0] = xmm[i];
    }
    u32 device_call(Worker& w, usize slot, std::initializer_list<u64> list) {
        std::array<u64, 10> args{};
        args[0] = device;
        usize n = 1;
        for (const u64 a : list) args[n++] = a;
        set_args(w, args, n, {});
        d3d11->impl_DeviceMethod(*w.marshaler, slot);
        return static_cast<u32>(w.cpu.gpr.rax);
    }
    u32 context_call(Worker& w, GuestAddr self, usize slot,
                     const u64* call_args, usize count,
                     const std::array<u32, 4>& xmm = {}) {
        std::array<u64, 10> args{};
        args[0] = self;
        for (usize i = 0; i < count && i + 1 < args.size(); ++i) {
            args[i + 1] = call_args[i];
        }
        set_args(w, args, std::min<usize>(count + 1, 10), xmm);
        d3d11->impl_ContextMethod(*w.marshaler, slot);
        return static_cast<u32>(w.cpu.gpr.rax);
    }
    u32 context_call(Worker& w, GuestAddr self, usize slot,
                     std::initializer_list<u64> list) {
        return context_call(w, self, slot, list.begin(), list.size());
    }
    void release_list(Worker& w, GuestAddr list) {
        std::array<u64, 10> args{};
        args[0] = list;
        set_args(w, args, 1, {});
        d3d11->impl_CommandListMethod(*w.marshaler, 2);
    }

    // --- Replay ------------------------------------------------------------------

    struct ReplayStats {
        usize objects_created{0};
        usize objects_failed{0};
        std::map<u16, usize> failed_slots;
        usize lists{0};
        usize calls{0};
        usize draws{0};
        usize translated_draws{0};
        usize skipped_nested{0};
        usize threads{0};
        double record_wall_ms{0};
        double record_cpu_us{0};
        double execute_ms{0};
    };

    /// Recreate the capture's objects on this device.
    void create_objects(const cap::File& file, ReplayStats& stats) {
        Worker& w = *main;
        // Version-1 captures taken before the length fix hold an input
        // layout's bytecode cut to NumElements bytes. Such a layout is
        // created against a captured vertex shader instead: one whose
        // bytecode starts with those bytes first, then any that accepts it.
        std::vector<const std::vector<u8>*> vertex_codes;
        for (const cap::Object& o : file.objects) {
            if (o.slot == 12 && o.args[0] != 0 && o.args[0] <= o.blobs.size()) {
                vertex_codes.push_back(&o.blobs[o.args[0] - 1]);
            }
        }
        for (const cap::Object& o : file.objects) {
            const cap::CreateSchema* schema = cap::create_schema(o.slot);
            if (schema == nullptr) continue;
            std::array<u64, 10> args{};
            GuestAddr out = 0;
            std::vector<u8> desc;
            bool desc_immutable = false;
            for (u8 i = 0; i < schema->arg_count; ++i) {
                const u64 v = o.args[i];
                const auto blob = [&](u64 index) -> const std::vector<u8>* {
                    return index != 0 && index <= o.blobs.size()
                               ? &o.blobs[index - 1] : nullptr;
                };
                switch (schema->roles[i]) {
                case cap::ArgRole::Scalar:
                    args[i] = v;
                    break;
                case cap::ArgRole::Object: {
                    const auto found = remap.find(v);
                    args[i] = found != remap.end() ? found->second : 0;
                    break;
                }
                case cap::ArgRole::Out:
                    out = out_slot();
                    args[i] = out;
                    break;
                case cap::ArgRole::Null:
                    args[i] = 0;
                    break;
                case cap::ArgRole::Desc: {
                    const auto* b = blob(v);
                    if (b == nullptr) break;
                    desc = *b;
                    // An IMMUTABLE resource needs initial data, which the
                    // journal keeps for buffers only: a texture is DEFAULT.
                    const usize usage_at = o.slot == 4 ? 16 : o.slot == 5 ? 28
                                           : o.slot == 6 ? 20 : o.slot == 3 ? 4
                                                                           : 0;
                    if (usage_at != 0 && desc.size() >= usage_at + 4) {
                        u32 usage = 0;
                        std::memcpy(&usage, desc.data() + usage_at, 4);
                        if (usage == 1) {  // D3D11_USAGE_IMMUTABLE
                            if (o.slot == 3) {
                                desc_immutable = true;
                            } else {
                                const u32 def = 0;
                                std::memcpy(desc.data() + usage_at, &def, 4);
                            }
                        }
                    }
                    args[i] = put(desc.data(), desc.size());
                    break;
                }
                case cap::ArgRole::BufferInit: {
                    const auto* b = blob(v);
                    if (b == nullptr) break;
                    const GuestAddr data = put(b->data(), b->size());
                    args[i] = put(std::array<u64, 2>{data, 0}.data(), 16);
                    break;
                }
                case cap::ArgRole::Elements: {
                    const auto* b = blob(v);
                    if (b == nullptr) break;
                    std::vector<u8> elements = *b;
                    const usize count = elements.size() / 32u;
                    for (usize e = 0; e < count; ++e) {
                        const auto* name = blob(v + 1 + e);
                        const GuestAddr at =
                            name != nullptr ? put(name->data(), name->size()) : 0;
                        const u64 wide = at;
                        std::memcpy(elements.data() + e * 32u, &wide, 8);
                    }
                    args[i] = put(elements.data(), elements.size());
                    break;
                }
                case cap::ArgRole::Bytecode: {
                    const auto* b = blob(v);
                    if (b != nullptr) args[i] = put(b->data(), b->size());
                    break;
                }
                }
            }
            if (o.slot == 3 && desc_immutable && args[1] == 0 && desc.size() >= 4) {
                u32 width = 0;
                std::memcpy(&width, desc.data(), 4);
                std::vector<u8> zeros(width);
                const GuestAddr data = put(zeros.data(), zeros.size());
                args[1] = put(std::array<u64, 2>{data, 0}.data(), 16);
            }
            std::array<u64, 10> full{};
            full[0] = device;
            for (u8 i = 0; i < schema->arg_count; ++i) full[i + 1] = args[i];
            const auto create = [&] {
                (void)memory.write_u64(out, 0);
                set_args(w, full, schema->arg_count + 1u, {});
                d3d11->impl_DeviceMethod(*w.marshaler, o.slot);
                return static_cast<u32>(w.cpu.gpr.rax);
            };
            u32 hr = 0;
            const std::vector<u8>* cut =
                o.slot == 11 && o.args[2] != 0 && o.args[2] <= o.blobs.size()
                    ? &o.blobs[o.args[2] - 1] : nullptr;
            if (cut != nullptr && cut->size() < 32 && cut->size() < o.args[3]) {
                hr = d3d11::E_INVALIDARG;
                for (int pass = 0; pass < 2 && hr != d3d11::S_OK; ++pass) {
                    for (const auto* code : vertex_codes) {
                        const bool prefix = code->size() >= cut->size() &&
                            std::equal(cut->begin(), cut->end(), code->begin());
                        if ((pass == 0) != prefix) continue;
                        full[3] = put(code->data(), code->size());
                        full[4] = code->size();
                        hr = create();
                        if (hr == d3d11::S_OK) break;
                    }
                }
            } else {
                hr = create();
            }
            const GuestAddr made = out != 0 ? read_ptr(out) : 0;
            if (hr == d3d11::S_OK && made != 0) {
                remap[o.address] = made;
                ++stats.objects_created;
            } else {
                ++stats.objects_failed;
                ++stats.failed_slots[o.slot];
            }
        }
    }

    /// One captured list, relocated into this process: its arena chunks
    /// copied into guest memory with every object address in them remapped.
    struct PreparedList {
        const cap::List* list{nullptr};
        GuestAddr context{0};
        u32 worker{0};
        std::vector<std::pair<u64, u64>> chunk_from_size;
        std::vector<GuestAddr> chunk_to;
        GuestAddr made{0};
    };

    [[nodiscard]] u64 relocate(const PreparedList& p, u64 v) const {
        for (usize c = 0; c < p.chunk_from_size.size(); ++c) {
            const auto [from, size] = p.chunk_from_size[c];
            if (v >= from && v < from + size) return p.chunk_to[c] + (v - from);
        }
        const auto found = remap.find(v);
        return found != remap.end() ? found->second : v;
    }

    PreparedList prepare(const cap::List& list) {
        PreparedList p;
        p.list = &list;
        for (const cap::Chunk& chunk : list.chunks) {
            std::vector<u8> bytes = chunk.bytes;
            for (usize at = 0; at + 8 <= bytes.size(); at += 8) {
                u64 word = 0;
                std::memcpy(&word, bytes.data() + at, 8);
                if (word == 0) continue;
                const auto found = remap.find(word);
                if (found != remap.end()) {
                    const u64 to = found->second;
                    std::memcpy(bytes.data() + at, &to, 8);
                }
            }
            p.chunk_from_size.emplace_back(chunk.base, bytes.size());
            p.chunk_to.push_back(put(bytes.data(), bytes.size()));
        }
        return p;
    }

    /// Record @p p on worker @p w; returns the recording time in us.
    double record(Worker& w, PreparedList& p, ReplayStats& stats,
                  std::atomic<usize>& nested) {
        const auto start = std::chrono::steady_clock::now();
        for (const cap::Call& call : p.list->calls) {
            if (call.slot == kDebugMarker) continue;
            if (call.slot == 58) {
                nested.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            if (call.slot == kUploadMappedBlock) {
                const GuestAddr resource =
                    static_cast<GuestAddr>(relocate(p, call.args[0]));
                const u64 sub = call.args[1];
                const GuestAddr block =
                    static_cast<GuestAddr>(relocate(p, call.args[2]));
                const usize bytes = static_cast<usize>(call.args[3]);
                const u64 map_args[5] = {resource, sub, 4, 0, w.scratch};
                if (context_call(w, p.context, 14, map_args, 5) == d3d11::S_OK) {
                    const GuestAddr data = read_ptr(w.scratch);
                    Byte* to = memory.host_ptr_mut(data, bytes);
                    const Byte* from = memory.host_ptr(block, bytes);
                    if (to != nullptr && from != nullptr) std::memcpy(to, from, bytes);
                    const u64 unmap_args[2] = {resource, sub};
                    (void)context_call(w, p.context, 15, unmap_args, 2);
                }
                continue;
            }
            std::array<u64, 10> args{};
            for (u8 i = 0; i < call.arg_count && i < args.size(); ++i) {
                args[i] = relocate(p, call.args[i]);
            }
            (void)context_call(w, p.context, call.slot, args.data(),
                               call.arg_count, call.xmm);
        }
        (void)memory.write_u64(w.scratch, 0);
        const u64 finish_args[2] = {p.list->restore, w.scratch};
        (void)context_call(w, p.context, 114, finish_args, 2);
        p.made = read_ptr(w.scratch);
        (void)stats;
        return std::chrono::duration<double, std::micro>(
                   std::chrono::steady_clock::now() - start).count();
    }

    ReplayStats replay(const cap::File& file, int reps, bool serial,
                       bool print) {
        ReplayStats stats;
        create_objects(file, stats);
        // One deferred context per captured one; one worker per guest
        // recording thread (a context stays on the thread of its first list).
        std::unordered_map<u64, GuestAddr> contexts;
        std::unordered_map<u64, u32> context_worker;
        std::unordered_map<u64, u32> thread_worker;
        std::vector<PreparedList> prepared;
        for (const cap::List& list : file.lists) {
            if (!contexts.contains(list.context)) {
                const GuestAddr out = out_slot();
                EXPECT_EQ(device_call(*main, 27, {0, out}), d3d11::S_OK);
                contexts[list.context] = read_ptr(out);
                const auto t = thread_worker.try_emplace(
                    list.thread, static_cast<u32>(thread_worker.size()));
                context_worker[list.context] = serial ? 0u : t.first->second;
            }
            PreparedList p = prepare(list);
            p.context = contexts[list.context];
            p.worker = context_worker[list.context];
            prepared.push_back(std::move(p));
            stats.calls += list.calls.size();
            for (const cap::Call& c : list.calls) stats.draws += is_draw(c.slot);
        }
        stats.lists = prepared.size();
        const u32 worker_count =
            serial ? 1u : std::max<u32>(1, static_cast<u32>(thread_worker.size()));
        stats.threads = worker_count;
        std::vector<std::unique_ptr<Worker>> workers;
        for (u32 k = 0; k < worker_count; ++k) workers.push_back(make_worker());
        std::unordered_map<u64, usize> by_list;
        for (usize i = 0; i < prepared.size(); ++i) by_list[prepared[i].list->list] = i;

        for (int rep = 0; rep < reps; ++rep) {
            std::atomic<usize> nested{0};
            std::vector<double> cpu_us(worker_count, 0.0);
            const auto wall_start = std::chrono::steady_clock::now();
            std::vector<std::thread> threads;
            for (u32 k = 0; k < worker_count; ++k) {
                threads.emplace_back([&, k] {
                    for (PreparedList& p : prepared) {
                        if (p.worker != k) continue;
                        cpu_us[k] += record(*workers[k], p, stats, nested);
                    }
                });
            }
            for (auto& t : threads) t.join();
            const double wall_ms = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - wall_start).count();
            usize translated = 0;
            for (const PreparedList& p : prepared) {
                if (p.made != 0) translated += d3d11->translated_list_for_test(p.made).draws;
            }
            const auto thread_cpu_ms = [] {
                timespec ts{};
                (void)clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
                return static_cast<double>(ts.tv_sec) * 1e3 +
                       static_cast<double>(ts.tv_nsec) / 1e6;
            };
            const double exec_cpu_start = thread_cpu_ms();
            const auto exec_start = std::chrono::steady_clock::now();
            std::vector<bool> executed(prepared.size(), false);
            const auto execute = [&](usize i, u32 restore) {
                if (prepared[i].made == 0 || executed[i]) return;
                executed[i] = true;
                (void)context_call(*main, immediate, 58,
                                   std::initializer_list<u64>{prepared[i].made, restore});
            };
            for (const cap::Execute& e : file.executes) {
                const auto found = by_list.find(e.list);
                if (found != by_list.end()) execute(found->second, e.restore);
            }
            for (usize i = 0; i < prepared.size(); ++i) execute(i, 0);
            const double exec_ms = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - exec_start).count();
            const double exec_cpu_ms = thread_cpu_ms() - exec_cpu_start;
            for (PreparedList& p : prepared) {
                if (p.made != 0) release_list(*main, p.made);
                p.made = 0;
            }
            (void)::vitreo::graphics::MetalDevice::instance().wait_idle();
            double cpu_total = 0;
            for (const double v : cpu_us) cpu_total += v;
            stats.record_wall_ms = wall_ms;
            stats.record_cpu_us = cpu_total;
            stats.execute_ms = exec_ms;
            stats.translated_draws = translated;
            stats.skipped_nested = nested.load();
            if (print) {
                std::fprintf(stderr,
                             "[replay] rep %d: record wall %.2f ms on %u threads, "
                             "cpu %.2f us/draw (%zu draws, %zu translated); "
                             "execute %.2f ms (cpu %.2f ms)\n",
                             rep, wall_ms, worker_count,
                             stats.draws != 0 ? cpu_total / stats.draws : 0.0,
                             stats.draws, translated, exec_ms, exec_cpu_ms);
            }
        }
        return stats;
    }

    GuestMemory memory;
    HandleTable handles;
    std::unique_ptr<DxgiManager> dxgi;
    std::unique_ptr<D3D11Manager> d3d11;
    std::unique_ptr<Worker> main;
    GuestAddr device{0};
    GuestAddr immediate{0};
    std::unordered_map<u64, GuestAddr> remap;
    GuestAddr m_next{0};
    GuestAddr m_end{0};
};

// The capture of one list with a draw: the file holds the list's calls, the
// objects it names (the shaders, the constant buffer, the target and its
// view, the rasterizer state), and its execute; replaying it records the
// same draws on a fresh device, translated as the original was.
TEST_F(CaptureReplayTest, RoundTripRecordsTheSameDraws) {
    char path[] = "/tmp/vitreo-capture-test-XXXXXX";
    const int fd = ::mkstemp(path);
    ASSERT_GE(fd, 0);
    ::close(fd);
    cap::begin_for_test(path);
    Worker& w = *main;

    const GuestAddr code_vs = put(vtfb_vs_fullscreen, sizeof(vtfb_vs_fullscreen));
    const GuestAddr code_ps = put(g_ps_cbcol, sizeof(g_ps_cbcol));
    const GuestAddr vs_out = out_slot();
    const GuestAddr ps_out = out_slot();
    ASSERT_EQ(device_call(w, 12, {code_vs, sizeof(vtfb_vs_fullscreen), 0, vs_out}), d3d11::S_OK);
    ASSERT_EQ(device_call(w, 15, {code_ps, sizeof(g_ps_cbcol), 0, ps_out}), d3d11::S_OK);
    const GuestAddr vs = read_ptr(vs_out);
    const GuestAddr ps = read_ptr(ps_out);
    // D3D11_RASTERIZER_DESC: SOLID, CULL_NONE, depth clip on.
    const std::array<u32, 10> rs{3, 1, 0, 0, 0, 0, 1, 0, 0, 0};
    const GuestAddr rs_out = out_slot();
    ASSERT_EQ(device_call(w, 22, {put(rs.data(), sizeof(rs)), rs_out}), d3d11::S_OK);
    const GuestAddr rasterizer = read_ptr(rs_out);
    // 4x4 R8G8B8A8_UNORM render target, DEFAULT.
    const std::array<u32, 11> td{4, 4, 1, 1, 28, 1, 0, 0, 0x20, 0, 0};
    const GuestAddr tex_out = out_slot();
    ASSERT_EQ(device_call(w, 5, {put(td.data(), sizeof(td)), 0, tex_out}), d3d11::S_OK);
    const GuestAddr texture = read_ptr(tex_out);
    const GuestAddr rtv_out = out_slot();
    ASSERT_EQ(device_call(w, 9, {texture, 0, rtv_out}), d3d11::S_OK);
    const GuestAddr rtv = read_ptr(rtv_out);
    // g_ps_cbcol's 64-byte b0: DYNAMIC, CPU write.
    const std::array<u32, 6> bd{64, 2, 0x4, 0x10000, 0, 0};
    const GuestAddr cb_out = out_slot();
    ASSERT_EQ(device_call(w, 3, {put(bd.data(), sizeof(bd)), 0, cb_out}), d3d11::S_OK);
    const GuestAddr cb = read_ptr(cb_out);

    const GuestAddr ctx_out = out_slot();
    ASSERT_EQ(device_call(w, 27, {0, ctx_out}), d3d11::S_OK);
    const GuestAddr deferred = read_ptr(ctx_out);
    const auto ptrs = [&](GuestAddr v) { const u64 wide = v; return put(&wide, 8); };
    const std::array<float, 6> vp{0, 0, 4, 4, 0, 1};
    context_call(w, deferred, 43, {rasterizer});
    context_call(w, deferred, 44, {1, put(vp.data(), sizeof(vp))});
    context_call(w, deferred, 11, {vs, 0, 0});
    context_call(w, deferred, 9, {ps, 0, 0});
    context_call(w, deferred, 24, {4});
    context_call(w, deferred, 33, {1, ptrs(rtv), 0});
    const u64 map_args[5] = {cb, 0, 4, 0, w.scratch};
    ASSERT_EQ(context_call(w, deferred, 14, map_args, 5), d3d11::S_OK);
    const std::array<float, 16> green{0, 1, 0, 1};
    ASSERT_TRUE(memory.write_bytes(read_ptr(w.scratch),
                                   reinterpret_cast<const Byte*>(green.data()),
                                   sizeof(green)).is_ok());
    context_call(w, deferred, 15, {cb, 0});
    context_call(w, deferred, 16, {0, 1, ptrs(cb)});
    context_call(w, deferred, 13, {3, 0});
    context_call(w, deferred, 13, {3, 0});
    const GuestAddr list_out = out_slot();
    ASSERT_EQ(context_call(w, deferred, 114, {0, list_out}), d3d11::S_OK);
    const GuestAddr list = read_ptr(list_out);
    const u32 original_translated = d3d11->translated_list_for_test(list).draws;
    if (d3d11->deferred_translate_enabled()) {
        EXPECT_EQ(original_translated, 2u) << "the draws were not translated";
    }
    context_call(w, immediate, 58, {list, 0});
    cap::write_for_test();

    cap::File file;
    std::string error;
    ASSERT_TRUE(cap::read_file(path, file, error)) << error;
    ::unlink(path);
    EXPECT_EQ(file.is_64bit, 1u);
    ASSERT_EQ(file.lists.size(), 1u);
    EXPECT_EQ(file.lists[0].list, list);
    EXPECT_EQ(file.lists[0].context, deferred);
    ASSERT_EQ(file.executes.size(), 1u);
    EXPECT_EQ(file.executes[0].list, list);
    EXPECT_EQ(file.executes[0].context, immediate);
    std::map<u64, u16> slots;
    for (const cap::Object& o : file.objects) slots[o.address] = o.slot;
    EXPECT_EQ(slots[vs], 12u);
    EXPECT_EQ(slots[ps], 15u);
    EXPECT_EQ(slots[rasterizer], 22u);
    EXPECT_EQ(slots[texture], 5u) << "a view's resource is in the closure";
    EXPECT_EQ(slots[rtv], 9u);
    EXPECT_EQ(slots[cb], 3u);
    usize uploads = 0, draws = 0;
    for (const cap::Call& c : file.lists[0].calls) {
        uploads += c.slot == kUploadMappedBlock;
        draws += is_draw(c.slot);
    }
    EXPECT_EQ(uploads, 1u);
    EXPECT_EQ(draws, 2u);

    remap.clear();
    const ReplayStats stats = replay(file, 1, false, false);
    EXPECT_EQ(stats.objects_failed, 0u);
    EXPECT_EQ(stats.objects_created, file.objects.size());
    EXPECT_EQ(stats.draws, 2u);
    EXPECT_EQ(stats.translated_draws, original_translated);
}

TEST_F(CaptureReplayTest, DISABLED_ReplayCapture) {
    const char* path = std::getenv("VITREO_REPLAY_FILE");
    if (path == nullptr) GTEST_SKIP() << "VITREO_REPLAY_FILE not set";
    cap::File file;
    std::string error;
    ASSERT_TRUE(cap::read_file(path, file, error)) << error;
    if (file.is_64bit == 0) GTEST_SKIP() << "x86 captures are not replayed";
    const char* reps_text = std::getenv("VITREO_REPLAY_REPS");
    const int reps = reps_text != nullptr ? std::max(1, std::atoi(reps_text)) : 5;
    const bool serial = std::getenv("VITREO_REPLAY_SERIAL") != nullptr;
    std::fprintf(stderr, "[replay] %zu objects, %zu lists, %zu executes\n",
                 file.objects.size(), file.lists.size(), file.executes.size());
    const ReplayStats stats = replay(file, reps, serial, true);
    std::fprintf(stderr,
                 "[replay] objects created %zu, failed %zu; nested executes "
                 "skipped %zu\n",
                 stats.objects_created, stats.objects_failed, stats.skipped_nested);
    for (const auto& [slot, count] : stats.failed_slots) {
        std::fprintf(stderr, "[replay]   create slot %u failed %zu\n", slot, count);
    }
}

}  // namespace
}  // namespace vitreo::winapi::d3d11_test
