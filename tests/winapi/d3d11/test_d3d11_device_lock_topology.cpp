// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_d3d11_device_lock_topology.cpp
/// @brief The split device-lock topology, through the guest entries
///        create_d3d11_thunks registers.
///
/// Expected values are Windows' or Learn's, never Vitreo's:
///  - tests/oracle_data/d3d11_a12_refmodel_probe{32,64}.expected [mt]:
///      "protected=0, other thread while Enter held: CreateBuffer waited,
///       ClearState ran, IAGet waited"
///      "protected=1, other thread while Enter held: CreateBuffer waited,
///       ClearState waited, IAGet waited"
///      "Enter via context facet, protected: other thread ClearState
///       waited, CreateBuffer waited"
///  - Learn (Introduction to Multithreading in Direct3D 11; D3D11.3 6.2,
///    6.3.1): device methods are free-threaded and run concurrently with
///    a context; a context is single-threaded; Enter blocks device, DXGI and
///    child methods, not contexts (unless protected: C9-C11).
///  - Learn D3D11_CREATE_DEVICE_SINGLETHREADED: no critical section (C8).
///  - Learn "Multithreading and DXGI": DXGI methods are not used
///    concurrently with the immediate context; Present is the immediate
///    context's thread's (C12).

#include <gtest/gtest.h>

#include "d3d11_test_fixture.hpp"

#include "winapi/graphics/common/graphics_locks.hpp"
#include "winapi/graphics/d3d11/d3d11_internal.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace vitreo::winapi::d3d11_test {
namespace {

namespace gl = graphics_locks;
using Klass = D3D11Manager::EntryClass;
using namespace std::chrono_literals;

/// Forces a lock mode for one test.
class LockModeScope {
public:
    explicit LockModeScope(gl::DeviceLockMode mode)
        : m_saved(gl::device_lock_mode()) {
        gl::set_device_lock_mode_for_test(mode);
    }
    ~LockModeScope() { gl::set_device_lock_mode_for_test(m_saved); }

private:
    gl::DeviceLockMode m_saved;
};

class D3D11LockTopologyTest : public D3D11ManagerTest {
public:
    void SetUp() override {
        D3D11ManagerTest::SetUp();
        if (HasFatalFailure()) return;
        m_mode.emplace(gl::DeviceLockMode::Split);
        m_exports = create_d3d11_thunks(d3d11);
        create_default_device();
        if (HasFatalFailure()) return;
        device = memory.read_u64(DEVICE_OUT).value();
        context = memory.read_u64(CONTEXT_OUT).value();
        locks = d3d11.device_locks_for_test(device);
        ASSERT_NE(locks, nullptr);
    }
    void TearDown() override {
        D3D11Manager::EntryLocks::set_hook_for_test(nullptr, nullptr);
        m_mode.reset();
        D3D11ManagerTest::TearDown();
    }

    [[nodiscard]] DirectHandler entry(const std::string& name) const {
        for (const ExportEntry& candidate : m_exports.entries) {
            if (candidate.name == name) return candidate.direct;
        }
        ADD_FAILURE() << "no export " << name;
        return DirectHandler{};
    }
    DirectHandler device_entry(usize slot) const {
        return entry(d3d11_device_method_export_name(slot));
    }
    DirectHandler context_entry(usize slot) const {
        return entry(d3d11_context_method_export_name(slot));
    }

    /// One guest thread's registers and stack (own memory: several run at
    /// once).
    struct GuestThread {
        cpu::CpuState cpu{};
        Marshaler marshaler;
        GuestAddr base{0};
        explicit GuestThread(GuestMemory& memory) : marshaler(memory) {}
    };
    std::unique_ptr<GuestThread> guest_thread() {
        auto thread = std::make_unique<GuestThread>(memory);
        thread->base = memory.map_first_fit(0x30000000ull, 0x4000,
                                            MemoryProtection::ReadWrite);
        EXPECT_NE(thread->base, 0u);
        thread->cpu.mode = cpu::CpuMode::Long;
        thread->cpu.gpr.rsp = thread->base + 0x2000;
        thread->marshaler.attach_cpu(thread->cpu);
        return thread;
    }
    /// x64: this and three arguments in RCX, RDX, R8, R9, the rest on the
    /// stack past the home space.
    u64 call(GuestThread& thread, const DirectHandler& direct, GuestAddr self,
             std::initializer_list<u64> args = {}) {
        thread.cpu.gpr.rcx = self;
        usize index = 1;
        for (const u64 arg : args) {
            switch (index) {
            case 1: thread.cpu.gpr.rdx = arg; break;
            case 2: thread.cpu.gpr.r8 = arg; break;
            case 3: thread.cpu.gpr.r9 = arg; break;
            default:
                (void)memory.write_u64(
                    thread.cpu.gpr.rsp + 0x28 + (index - 4) * 8, arg);
                break;
            }
            ++index;
        }
        direct.fn(direct.context, thread.marshaler, direct.slot);
        return thread.cpu.gpr.rax;
    }

    /// QueryInterface on the device for @p iid.
    template <typename Iid>
    GuestAddr query(GuestThread& thread, GuestAddr self, const Iid& iid) {
        static_assert(sizeof(Iid) == 16);
        const GuestAddr iid_at = thread.base + 0x3800;
        const GuestAddr out = thread.base + 0x3820;
        EXPECT_TRUE(memory.write_bytes(iid_at,
            reinterpret_cast<const Byte*>(&iid), sizeof(iid)).is_ok());
        (void)memory.write_u64(out, 0);
        (void)call(thread, device_entry(0), self, {iid_at, out});
        return memory.read_u64(out).value();
    }
    /// A 256-byte buffer (DEFAULT, @p bind) of the fixture's device.
    GuestAddr make_buffer(GuestThread& thread, u32 bind = 0x4,
                          u32 usage = 0, u32 cpu_access = 0) {
        const GuestAddr desc = thread.base + 0x3900;
        const GuestAddr out = thread.base + 0x3940;
        const std::array<u32, 6> words{256, usage, bind, cpu_access, 0, 0};
        EXPECT_TRUE(memory.write_bytes(desc,
            reinterpret_cast<const Byte*>(words.data()), sizeof(words)).is_ok());
        EXPECT_EQ(static_cast<u32>(call(thread, device_entry(3), device,
                                        {desc, 0, out})), d3d11::S_OK);
        return memory.read_u64(out).value();
    }
    /// A 4x4 R8G8B8A8_UNORM shader-resource texture.
    GuestAddr make_texture(GuestThread& thread) {
        const GuestAddr desc = thread.base + 0x3980;
        const GuestAddr out = thread.base + 0x39C0;
        const std::array<u32, 11> words{4, 4, 1, 1, 28, 1, 0, 0, 0x8, 0, 0};
        EXPECT_TRUE(memory.write_bytes(desc,
            reinterpret_cast<const Byte*>(words.data()), sizeof(words)).is_ok());
        EXPECT_EQ(static_cast<u32>(call(thread, device_entry(5), device,
                                        {desc, 0, out})), d3d11::S_OK);
        return memory.read_u64(out).value();
    }
    GuestAddr make_deferred(GuestThread& thread) {
        const GuestAddr out = thread.base + 0x3A00;
        EXPECT_EQ(static_cast<u32>(call(thread, device_entry(27), device,
                                        {0, out})), d3d11::S_OK);
        return memory.read_u64(out).value();
    }

    /// Runs @p body on a new thread; true when it finished within @p wait.
    /// The thread is joined before returning only if it finished; otherwise
    /// it is handed back to be released and joined.
    struct Running {
        std::thread thread;
        std::shared_ptr<std::atomic<bool>> done;
        [[nodiscard]] bool finished_within(std::chrono::milliseconds wait) {
            const auto until = std::chrono::steady_clock::now() + wait;
            while (!done->load()) {
                if (std::chrono::steady_clock::now() >= until) return false;
                std::this_thread::sleep_for(1ms);
            }
            return true;
        }
        void join() {
            if (thread.joinable()) thread.join();
        }
    };
    template <typename F>
    Running run(F&& body) {
        Running r;
        r.done = std::make_shared<std::atomic<bool>>(false);
        r.thread = std::thread([body = std::forward<F>(body), done = r.done] {
            body();
            done->store(true);
        });
        return r;
    }

    /// Parks the first entry of class @p klass at @p slot inside its locks
    /// until release().
    struct Park {
        Klass klass;
        u32 slot;
        std::mutex mu;
        std::condition_variable cv;
        bool parked{false};
        bool released{false};
        std::atomic<bool> armed{true};
        void release() {
            std::lock_guard lock(mu);
            released = true;
            cv.notify_all();
        }
        void wait_parked() {
            std::unique_lock lock(mu);
            cv.wait(lock, [&] { return parked; });
        }
    };
    static void park_hook(void* p, Klass klass, u32 slot, GuestAddr) {
        auto& park = *static_cast<Park*>(p);
        if (klass != park.klass || slot != park.slot) return;
        bool expected = true;
        if (!park.armed.compare_exchange_strong(expected, false)) return;
        std::unique_lock lock(park.mu);
        park.parked = true;
        park.cv.notify_all();
        park.cv.wait(lock, [&] { return park.released; });
    }

    std::optional<LockModeScope> m_mode;
    DllExports m_exports;
    GuestAddr device{0};
    GuestAddr context{0};
    d3d11::DeviceLocks* locks{nullptr};
};

// ---- §5 test 17: EveryGuestEntryFollowsTheLockTable -------------------------

/// What one entry held when its method started.
struct Held {
    u64 cs_requests{0};
    u64 lane_requests{0};
    u32 cs_shared{0};
    bool cs_exclusive{false};
    u32 immediate_lane{0};
    int dxgi_depth{0};
    bool seen{false};
};

struct Recorder {
    D3D11Manager* d3d11;
    d3d11::DeviceLocks* locks;
    u64 cs_before{0};
    u64 lane_before{0};
    Held held;
};

void record_hook(void* p, Klass, u32, GuestAddr) {
    auto& r = *static_cast<Recorder*>(p);
    if (r.held.seen) return;  // the outermost entry only
    r.held.seen = true;
    r.held.cs_requests = gl::thread_cs_requests() - r.cs_before;
    r.held.lane_requests = gl::thread_lane_requests() - r.lane_before;
    r.held.cs_shared = gl::cs_shared_depth(r.locks->cs);
    r.held.cs_exclusive = gl::cs_held_exclusive(r.locks->cs);
    r.held.immediate_lane = gl::lane_depth(r.locks->immediate);
    r.held.dxgi_depth = r.d3d11->api_lock_depth();
}

TEST_F(D3D11LockTopologyTest, EveryGuestEntryFollowsTheLockTable) {
    auto t = guest_thread();
    const GuestAddr buffer = make_buffer(*t);
    const GuestAddr deferred = make_deferred(*t);
    const GuestAddr dxgi_device = query(*t, device, IID_IDXGIDEVICE);
    const GuestAddr device_mt = query(*t, device, IID_ID3D11MULTITHREAD);
    ASSERT_NE(buffer, 0u);
    ASSERT_NE(deferred, 0u);
    ASSERT_NE(dxgi_device, 0u);
    ASSERT_NE(device_mt, 0u);
    const GuestAddr out = t->base + 0x3C00;

    struct Expect {
        u32 cs;      // shared CS holds
        u32 lane;    // lane requests (immediate or deferred)
        u32 imm;     // of which the immediate lane
        int dxgi;    // DXGI lock depth
    };
    struct Case {
        const char* name;
        DirectHandler handler;
        GuestAddr self;
        std::vector<u64> args;
        Expect unprotected;
        Expect protected_;
    };
    const std::vector<Case> cases{
        // C13: IUnknown takes nothing.
        {"Device::AddRef", device_entry(1), device, {}, {0, 0, 0, 0},
         {0, 0, 0, 0}},
        {"Buffer::AddRef", entry(d3d11_buffer_method_export_name(1)), buffer,
         {}, {0, 0, 0, 0}, {0, 0, 0, 0}},
        // C1-C3 + measured "CreateBuffer waited": device and child methods
        // share the CS.
        {"Device::GetFeatureLevel", device_entry(37), device, {},
         {1, 0, 0, 0}, {1, 0, 0, 0}},
        {"Buffer::GetEvictionPriority",
         entry(d3d11_buffer_method_export_name(9)), buffer, {}, {1, 0, 0, 0},
         {1, 0, 0, 0}},
        // Measured "ClearState ran" / "waited": the immediate context's
        // mutators share the CS only while protected; its lane always.
        {"Immediate::ClearState", context_entry(110), context, {},
         {0, 1, 1, 0}, {1, 1, 1, 0}},
        // Measured "IAGet waited" either way.
        {"Immediate::IAGetPrimitiveTopology", context_entry(83), context,
         {out}, {1, 1, 1, 0}, {1, 1, 1, 0}},
        // L1/L7: a deferred context takes nothing unprotected; protected,
        // its own lane (not the immediate one) and the shared CS.
        {"Deferred::ClearState", context_entry(110), deferred, {},
         {0, 0, 0, 0}, {1, 1, 0, 0}},
        {"Deferred::IAGetPrimitiveTopology", context_entry(83), deferred,
         {out}, {1, 0, 0, 0}, {1, 1, 0, 0}},
        // C12: a DXGI method of the device holds the CS shared, the
        // immediate lane and the DXGI lock.
        {"IDXGIDevice::GetGPUThreadPriority",
         entry(d3d11_dxgi_device_method_export_name(11)), dxgi_device,
         {out}, {1, 1, 1, 1}, {1, 1, 1, 1}},
        // D1-0: an unmeasured class waits (GetMultithreadProtected).
        {"Multithread::GetMultithreadProtected",
         entry(d3d11_multithread_method_export_name(6)), device_mt, {},
         {1, 0, 0, 0}, {1, 0, 0, 0}},
    };
    for (const bool protect : {false, true}) {
        locks->multithread_protected.store(protect);
        for (const Case& c : cases) {
            SCOPED_TRACE(std::string(c.name) +
                         (protect ? " protected" : " unprotected"));
            Recorder r{&d3d11, locks, gl::thread_cs_requests(),
                       gl::thread_lane_requests(), {}};
            D3D11Manager::EntryLocks::set_hook_for_test(&record_hook, &r);
            std::vector<u64> args = c.args;
            switch (args.size()) {
            case 0: (void)call(*t, c.handler, c.self); break;
            case 1: (void)call(*t, c.handler, c.self, {args[0]}); break;
            default: FAIL();
            }
            D3D11Manager::EntryLocks::set_hook_for_test(nullptr, nullptr);
            if (std::string(c.name).find("AddRef") != std::string::npos) {
                const DirectHandler release{c.handler.fn, c.handler.context,
                                            2};
                (void)call(*t, release, c.self);
            }
            ASSERT_TRUE(r.held.seen);
            const Expect& e = protect ? c.protected_ : c.unprotected;
            EXPECT_EQ(r.held.cs_shared, e.cs);
            EXPECT_EQ(r.held.cs_requests, e.cs);
            EXPECT_FALSE(r.held.cs_exclusive);
            EXPECT_EQ(r.held.lane_requests, e.lane);
            EXPECT_EQ(r.held.immediate_lane, e.imm);
            EXPECT_EQ(r.held.dxgi_depth, e.dxgi);
        }
    }
    locks->multithread_protected.store(false);
    EXPECT_FALSE(gl::thread_holds_any());
}

// ---- §5 test 1: the measured Enter matrix -----------------------------------

/// A thread that calls ID3D11Multithread::Enter through the guest entry,
/// holds it, and Leaves on leave().
class EnterHolder {
public:
    EnterHolder(D3D11LockTopologyTest& test, DirectHandler enter,
                DirectHandler leave, GuestAddr facet)
        : m_guest(test.guest_thread()) {
        m_thread = std::thread([this, &test, enter, leave, facet] {
            (void)test.call(*m_guest, enter, facet);
            {
                std::unique_lock lock(m_mu);
                m_entered = true;
                m_cv.notify_all();
                m_cv.wait(lock, [&] { return m_leave; });
            }
            (void)test.call(*m_guest, leave, facet);
        });
        std::unique_lock lock(m_mu);
        m_cv.wait(lock, [&] { return m_entered; });
    }
    void leave() {
        {
            std::lock_guard lock(m_mu);
            m_leave = true;
            m_cv.notify_all();
        }
        if (m_thread.joinable()) m_thread.join();
    }
    ~EnterHolder() { leave(); }

private:
    std::unique_ptr<D3D11LockTopologyTest::GuestThread> m_guest;
    std::mutex m_mu;
    std::condition_variable m_cv;
    bool m_entered{false};
    bool m_leave{false};
    std::thread m_thread;
};

/// "waited" (true) or "ran" (false) for @p body while @p holder holds
/// Enter; a body that waited is let through by the holder's Leave.
template <typename F>
bool waited(D3D11LockTopologyTest& test, EnterHolder& holder, F&& body) {
    auto r = test.run(std::forward<F>(body));
    const bool finished = r.finished_within(60ms);
    holder.leave();
    EXPECT_TRUE(r.finished_within(5000ms)) << "never completed";
    r.join();
    return !finished;
}

TEST_F(D3D11LockTopologyTest, MtMatrixUnprotectedEnter) {
    auto t = guest_thread();
    const GuestAddr device_mt = query(*t, device, IID_ID3D11MULTITHREAD);
    ASSERT_NE(device_mt, 0u);
    const DirectHandler enter = entry(d3d11_multithread_method_export_name(3));
    const DirectHandler leave = entry(d3d11_multithread_method_export_name(4));
    // "protected=0, other thread while Enter held: CreateBuffer waited,
    //  ClearState ran, IAGet waited"
    {
        EnterHolder holder(*this, enter, leave, device_mt);
        EXPECT_TRUE(waited(*this, holder, [&, u = std::shared_ptr<GuestThread>(guest_thread())] { (void)make_buffer(*u); }))
            << "CreateBuffer";
    }
    {
        EnterHolder holder(*this, enter, leave, device_mt);
        EXPECT_FALSE(waited(*this, holder, [&, u = std::shared_ptr<GuestThread>(guest_thread())] {
            (void)call(*u, context_entry(110), context);
        })) << "ClearState";
    }
    {
        EnterHolder holder(*this, enter, leave, device_mt);
        EXPECT_TRUE(waited(*this, holder, [&, u = std::shared_ptr<GuestThread>(guest_thread())] {
            // IAGetVertexBuffers(0, 0, NULL, NULL, NULL)
            (void)call(*u, context_entry(79), context, {0, 0, 0, 0, 0});
        })) << "IAGetVertexBuffers";
    }
}

TEST_F(D3D11LockTopologyTest, MtMatrixProtectedEnter) {
    auto t = guest_thread();
    const GuestAddr device_mt = query(*t, device, IID_ID3D11MULTITHREAD);
    ASSERT_NE(device_mt, 0u);
    const DirectHandler set = entry(d3d11_multithread_method_export_name(5));
    EXPECT_EQ(static_cast<u32>(call(*t, set, device_mt, {1})), 0u);
    const DirectHandler enter = entry(d3d11_multithread_method_export_name(3));
    const DirectHandler leave = entry(d3d11_multithread_method_export_name(4));
    // "protected=1, other thread while Enter held: CreateBuffer waited,
    //  ClearState waited, IAGet waited"
    {
        EnterHolder holder(*this, enter, leave, device_mt);
        EXPECT_TRUE(waited(*this, holder, [&, u = std::shared_ptr<GuestThread>(guest_thread())] { (void)make_buffer(*u); }))
            << "CreateBuffer";
    }
    {
        EnterHolder holder(*this, enter, leave, device_mt);
        EXPECT_TRUE(waited(*this, holder, [&, u = std::shared_ptr<GuestThread>(guest_thread())] {
            (void)call(*u, context_entry(110), context);
        })) << "ClearState";
    }
    {
        EnterHolder holder(*this, enter, leave, device_mt);
        EXPECT_TRUE(waited(*this, holder, [&, u = std::shared_ptr<GuestThread>(guest_thread())] {
            (void)call(*u, context_entry(79), context, {0, 0, 0, 0, 0});
        })) << "IAGetVertexBuffers";
    }
}

TEST_F(D3D11LockTopologyTest, MtMatrixEnterThroughTheContextFacet) {
    auto t = guest_thread();
    const GuestAddr device_mt = query(*t, device, IID_ID3D11MULTITHREAD);
    const GuestAddr context_mt = [&] {
        const GuestAddr iid_at = t->base + 0x3800;
        const GuestAddr out = t->base + 0x3820;
        EXPECT_TRUE(memory.write_bytes(iid_at,
            reinterpret_cast<const Byte*>(&IID_ID3D11MULTITHREAD),
            sizeof(IID_ID3D11MULTITHREAD)).is_ok());
        (void)call(*t, context_entry(0), context, {iid_at, out});
        return memory.read_u64(out).value();
    }();
    ASSERT_NE(context_mt, 0u);
    ASSERT_NE(context_mt, device_mt);
    const DirectHandler set = entry(d3d11_multithread_method_export_name(5));
    (void)call(*t, set, context_mt, {1});
    const DirectHandler enter = entry(d3d11_multithread_method_export_name(3));
    const DirectHandler leave = entry(d3d11_multithread_method_export_name(4));
    // "Enter via context facet, protected: other thread ClearState waited,
    //  CreateBuffer waited"
    {
        EnterHolder holder(*this, enter, leave, context_mt);
        EXPECT_TRUE(waited(*this, holder, [&, u = std::shared_ptr<GuestThread>(guest_thread())] {
            (void)call(*u, context_entry(110), context);
        })) << "ClearState";
    }
    {
        EnterHolder holder(*this, enter, leave, context_mt);
        EXPECT_TRUE(waited(*this, holder, [&, u = std::shared_ptr<GuestThread>(guest_thread())] { (void)make_buffer(*u); }))
            << "CreateBuffer";
    }
}

// ---- §5 tests 2-4 -----------------------------------------------------------

// C1/C3: "one thread [can] be rendering ... while another thread is calling
// CreateShader". A thread parked inside an unprotected immediate-context call
// does not hold up another thread's CreateBuffer or CreateShaderResourceView.
TEST_F(D3D11LockTopologyTest, CreateDoesNotWaitForAnUnprotectedContextCall) {
    auto t = guest_thread();
    const GuestAddr texture = make_texture(*t);
    ASSERT_NE(texture, 0u);
    Park park{Klass::Context, 110};
    D3D11Manager::EntryLocks::set_hook_for_test(&park_hook, &park);
    Running context_call = run([&, u = std::shared_ptr<GuestThread>(guest_thread())] {
        (void)call(*u, context_entry(110), context);  // ClearState
    });
    park.wait_parked();
    Running create = run([&, u = std::shared_ptr<GuestThread>(guest_thread())] {
        EXPECT_NE(make_buffer(*u), 0u);
        const GuestAddr out = u->base + 0x3B00;
        EXPECT_EQ(static_cast<u32>(call(*u, device_entry(7), device,
                                        {texture, 0, out})), d3d11::S_OK);
        EXPECT_NE(memory.read_u64(out).value(), 0u);
    });
    EXPECT_TRUE(create.finished_within(5000ms))
        << "a create waited for a context call";
    park.release();
    create.join();
    EXPECT_TRUE(context_call.finished_within(5000ms));
    context_call.join();
}

// C3 again, the other way: a thread parked inside CreateBuffer does not hold
// up the immediate context's Draw, Map/Unmap and setters on another thread.
TEST_F(D3D11LockTopologyTest, ContextCallDoesNotWaitForCreate) {
    auto t = guest_thread();
    // DYNAMIC (2) vertex buffer (bind 1), CPU write (0x10000).
    const GuestAddr dynamic = make_buffer(*t, 0x1, 2, 0x10000);
    ASSERT_NE(dynamic, 0u);
    Park park{Klass::Device, 3};
    D3D11Manager::EntryLocks::set_hook_for_test(&park_hook, &park);
    Running create = run([&, u = std::shared_ptr<GuestThread>(guest_thread())] {
        (void)make_buffer(*u);
    });
    park.wait_parked();
    Running draws = run([&, u = std::shared_ptr<GuestThread>(guest_thread())] {
        (void)call(*u, context_entry(24), context, {4});  // IASetPrimitiveTopology
        (void)call(*u, context_entry(13), context, {3, 0});  // Draw
        const GuestAddr mapped = u->base + 0x3B00;
        // Map(resource, 0, WRITE_DISCARD, 0, &mapped)
        EXPECT_EQ(static_cast<u32>(call(*u, context_entry(14), context,
                                        {dynamic, 0, 4, 0, mapped})),
                  d3d11::S_OK);
        (void)call(*u, context_entry(15), context, {dynamic, 0});  // Unmap
    });
    EXPECT_TRUE(draws.finished_within(5000ms))
        << "a context call waited for a create";
    park.release();
    draws.join();
    EXPECT_TRUE(create.finished_within(5000ms));
    create.join();
}

// C9-C11: with protection on, each context call is atomic -- a second
// thread's call on the same context waits for the first to return.
TEST_F(D3D11LockTopologyTest, ProtectedContextCallsAreAtomic) {
    locks->multithread_protected.store(true);
    Park park{Klass::Context, 110};
    D3D11Manager::EntryLocks::set_hook_for_test(&park_hook, &park);
    Running first = run([&, u = std::shared_ptr<GuestThread>(guest_thread())] {
        (void)call(*u, context_entry(110), context);
    });
    park.wait_parked();
    Running second = run([&, u = std::shared_ptr<GuestThread>(guest_thread())] {
        (void)call(*u, context_entry(24), context, {4});
    });
    EXPECT_FALSE(second.finished_within(60ms))
        << "a protected context call interleaved with another";
    park.release();
    EXPECT_TRUE(second.finished_within(5000ms));
    second.join();
    first.join();
    locks->multithread_protected.store(false);
}

// ---- §5 test 5: Enter / Leave ----------------------------------------------

TEST_F(D3D11LockTopologyTest, RecursiveEnterLeaveAndLeaveWithoutEnter) {
    auto t = guest_thread();
    const GuestAddr device_mt = query(*t, device, IID_ID3D11MULTITHREAD);
    const DirectHandler enter = entry(d3d11_multithread_method_export_name(3));
    const DirectHandler leave = entry(d3d11_multithread_method_export_name(4));
    const auto held_elsewhere = [&] {
        bool acquired = false;
        std::thread probe([&] {
            acquired = locks->cs.try_lock();
            if (acquired) locks->cs.unlock();
        });
        probe.join();
        return !acquired;
    };
    (void)call(*t, leave, device_mt);  // no Enter: a no-op
    EXPECT_FALSE(held_elsewhere());
    (void)call(*t, enter, device_mt);
    (void)call(*t, enter, device_mt);
    EXPECT_TRUE(held_elsewhere());
    // This thread's own device calls pass under its Enter.
    EXPECT_NE(make_buffer(*t), 0u);
    (void)call(*t, leave, device_mt);
    EXPECT_TRUE(held_elsewhere());
    (void)call(*t, leave, device_mt);
    EXPECT_FALSE(held_elsewhere());
    (void)call(*t, leave, device_mt);
    EXPECT_FALSE(held_elsewhere());
    EXPECT_FALSE(gl::thread_holds_any());
}

// §3.3: an Enter from inside a device method (a guest callback while the
// thread holds the CS shared) upgrades instead of deadlocking, and the
// shared hold comes back at the Leave.
TEST_F(D3D11LockTopologyTest, EnterInsideCreateCallbackDoesNotDeadlock) {
    auto t = guest_thread();
    const GuestAddr device_mt = query(*t, device, IID_ID3D11MULTITHREAD);
    struct Inner {
        D3D11LockTopologyTest* test;
        GuestMemory* memory;
        GuestThread* thread;
        GuestAddr facet;
        DirectHandler enter, leave;
        bool ran{false};
        bool exclusive_inside{false};
        bool others_excluded{false};
        u32 shared_after{0};
    } inner{this, &memory, t.get(), device_mt,
            entry(d3d11_multithread_method_export_name(3)),
            entry(d3d11_multithread_method_export_name(4))};
    const auto hook = [](void* p, Klass klass, u32 slot, GuestAddr) {
        auto& in = *static_cast<Inner*>(p);
        if (klass != Klass::Device || slot != 3 || in.ran) return;
        in.ran = true;
        // A nested guest call on this thread, as a callback would make.
        D3D11Manager::EntryLocks::set_hook_for_test(nullptr, nullptr);
        GuestThread nested(*in.memory);
        nested.cpu = in.thread->cpu;
        nested.cpu.gpr.rsp -= 0x400;
        nested.marshaler.attach_cpu(nested.cpu);
        (void)in.test->call(nested, in.enter, in.facet);
        in.exclusive_inside = gl::cs_held_exclusive(in.test->locks->cs);
        bool acquired = false;
        std::thread probe([&] {
            acquired = in.test->locks->cs.try_lock_shared();
            if (acquired) in.test->locks->cs.unlock_shared();
        });
        probe.join();
        in.others_excluded = !acquired;
        (void)in.test->call(nested, in.leave, in.facet);
        in.shared_after = gl::cs_shared_depth(in.test->locks->cs);
    };
    D3D11Manager::EntryLocks::set_hook_for_test(hook, &inner);
    Running create = run([&] { EXPECT_NE(make_buffer(*t), 0u); });
    EXPECT_TRUE(create.finished_within(5000ms)) << "deadlocked";
    create.join();
    EXPECT_TRUE(inner.ran);
    EXPECT_TRUE(inner.exclusive_inside);
    EXPECT_TRUE(inner.others_excluded);
    EXPECT_EQ(inner.shared_after, 1u) << "the shared hold did not come back";
}

// §3.2: a blocking wait (IDXGIKeyedMutex::AcquireSync waits inside a
// DxgiManager::ApiUnlock) gives up the thread's Enter hold, and takes it back
// afterwards.
TEST_F(D3D11LockTopologyTest, KeyedMutexWaitGivesUpEnterHold) {
    auto t = guest_thread();
    const GuestAddr device_mt = query(*t, device, IID_ID3D11MULTITHREAD);
    const DirectHandler enter = entry(d3d11_multithread_method_export_name(3));
    const DirectHandler leave = entry(d3d11_multithread_method_export_name(4));
    const auto free_elsewhere = [&] {
        bool acquired = false;
        std::thread probe([&] {
            acquired = locks->cs.try_lock();
            if (acquired) locks->cs.unlock();
        });
        probe.join();
        return acquired;
    };
    (void)call(*t, enter, device_mt);
    EXPECT_FALSE(free_elsewhere());
    {
        DxgiManager::ApiUnlock waiting(dxgi);
        EXPECT_TRUE(free_elsewhere()) << "the wait kept the Enter hold";
        EXPECT_FALSE(gl::thread_holds_any());
    }
    EXPECT_TRUE(gl::cs_held_exclusive(locks->cs));
    EXPECT_FALSE(free_elsewhere());
    (void)call(*t, leave, device_mt);
    EXPECT_TRUE(free_elsewhere());
}

// ---- §5 test 6: SINGLETHREADED ---------------------------------------------

TEST_F(D3D11LockTopologyTest, SingleThreadedTakesNoDeviceCS) {
    prepare_create();
    set_arg(3, d3d11::CREATE_DEVICE_SINGLETHREADED);
    {
        Marshaler marshaler(memory);
        marshaler.attach_cpu(cpu);
        d3d11.impl_D3D11CreateDevice(marshaler);
    }
    ASSERT_EQ(cpu.gpr.rax, d3d11::S_OK);
    device = memory.read_u64(DEVICE_OUT).value();
    context = memory.read_u64(CONTEXT_OUT).value();
    auto t = guest_thread();
    // A swap chain on the device (DXGI factory, as an application makes it).
    ASSERT_TRUE(memory.write_bytes(
        IID_ADDRESS, reinterpret_cast<const Byte*>(&IID_IDXGIFACTORY1),
        sizeof(IID_IDXGIFACTORY1)).is_ok());
    set_arg(0, IID_ADDRESS);
    set_arg(1, FACTORY_OUT);
    Marshaler marshaler(memory);
    marshaler.attach_cpu(cpu);
    dxgi.impl_CreateDXGIFactory1(marshaler);
    const GuestAddr factory = memory.read_u64(FACTORY_OUT).value();
    ASSERT_NE(factory, 0u);
    const std::array<u32, 11> prefix{64, 64, 60, 1, 87, 0, 0, 1, 0, 0x20, 2};
    ASSERT_TRUE(memory.write_bytes(
        SWAP_DESC, reinterpret_cast<const Byte*>(prefix.data()),
        sizeof(prefix)).is_ok());
    ASSERT_TRUE(memory.write_u32(SWAP_DESC + 44, 0).is_ok());
    ASSERT_TRUE(memory.write_u64(SWAP_DESC + 48, 0xCAFE).is_ok());
    ASSERT_TRUE(memory.write_u32(SWAP_DESC + 56, 1).is_ok());
    ASSERT_TRUE(memory.write_u32(SWAP_DESC + 60, 0).is_ok());
    ASSERT_TRUE(memory.write_u32(SWAP_DESC + 64, 0).is_ok());
    set_arg(0, factory);
    set_arg(1, device);
    set_arg(2, SWAP_DESC);
    set_arg(3, SWAP_OUT);
    dxgi.impl_CreateSwapChain(marshaler);
    ASSERT_EQ(cpu.gpr.rax, d3d11::S_OK);
    const GuestAddr swap_chain = memory.read_u64(SWAP_OUT).value();
    ASSERT_NE(swap_chain, 0u);

    const u64 before = gl::thread_cs_requests();
    for (int frame = 0; frame < 3; ++frame) {
        EXPECT_NE(make_buffer(*t), 0u);
        (void)call(*t, context_entry(24), context, {4});
        (void)call(*t, context_entry(13), context, {3, 0});
        (void)call(*t, context_entry(83), context, {t->base + 0x3C00});
        (void)call(*t, context_entry(111), context);  // Flush
        (void)call(*t, entry(d3d11_swap_chain_method_export_name(8)),
                   swap_chain, {0, 0});  // Present(0, 0)
    }
    EXPECT_EQ(gl::thread_cs_requests(), before)
        << "a SINGLETHREADED device took its critical section";
    // C8 / measured: no ID3D11Multithread on such a device.
    EXPECT_EQ(query(*t, device, IID_ID3D11MULTITHREAD), 0u);
}

// ---- §5 test 16 ------------------------------------------------------------

TEST(D3D11LockOrder, InversionAsserts) {
    static std::atomic<int> violations{0};
    static gl::Rank last_held{};
    static gl::Rank last_acquiring{};
    violations = 0;
    gl::set_rank_check_for_test(true, [](gl::Rank held, gl::Rank acquiring) {
        last_held = held;
        last_acquiring = acquiring;
        ++violations;
    });
    gl::DeviceCS cs;
    gl::ContextLane lane;
    d3d11::LeafLock leaf;
    // In order: DeviceCS -> ContextLane -> leaf.
    gl::cs_acquire_shared(cs);
    gl::lane_acquire(lane);
    leaf.lock();
    leaf.unlock();
    gl::lane_release(lane);
    gl::cs_release_shared(cs);
    EXPECT_EQ(violations.load(), 0);
    // A deliberate inversion seam: a lane under a leaf lock.
    leaf.lock();
    gl::lane_acquire(lane);
    gl::lane_release(lane);
    leaf.unlock();
    EXPECT_EQ(violations.load(), 1);
    EXPECT_EQ(last_held, gl::Rank::Leaf);
    EXPECT_EQ(last_acquiring, gl::Rank::ContextLane);
    gl::reset_rank_check_for_test();
}

}  // namespace
}  // namespace vitreo::winapi::d3d11_test
