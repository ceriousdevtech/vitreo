// SPDX-License-Identifier: LGPL-2.1-only
//
// IDXGISwapChain::Present / Present1 against a foreign HWND owner: the wait
// for the owner to release a flip buffer gives up the D3D11/DXGI API lock
// (other threads' calls proceed; the present re-validates the chain after
// it), and FLIP_SEQUENTIAL carries a frame forward through only the pixels
// DXGI_PRESENT_PARAMETERS names, leaving exactly what a whole copy would.

#include <gtest/gtest.h>

#include "d3d11_test_fixture.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

namespace vitreo::winapi::d3d11_test {
namespace {

constexpr u32 kSwapEffectFlipSequential = 3;
constexpr u64 kForeignHwnd = 0xCAFE;
constexpr u32 kDxgiErrorInvalidCall = 0x887A0001u;

class D3D11PresentUnlockedWaitTest : public D3D11ManagerTest {
protected:
    GuestAddr factory = 0;
    GuestAddr device = 0;

    void create_factory_and_device() {
        create_default_device();
        device = memory.read_u64(DEVICE_OUT).value();
        ASSERT_TRUE(memory.write_bytes(
            IID_ADDRESS, reinterpret_cast<const Byte*>(&IID_IDXGIFACTORY1),
            sizeof(IID_IDXGIFACTORY1)).is_ok());
        set_arg(0, IID_ADDRESS);
        set_arg(1, FACTORY_OUT);
        Marshaler marshaler(memory);
        marshaler.attach_cpu(cpu);
        dxgi.impl_CreateDXGIFactory1(marshaler);
        ASSERT_EQ(cpu.gpr.rax, dxgi::S_OK);
        factory = memory.read_u64(FACTORY_OUT).value();
        ASSERT_NE(factory, 0u);
    }

    GuestAddr create_chain(u32 width, u32 height, u32 buffer_count,
                           u32 swap_effect) {
        // DXGI_SWAP_CHAIN_DESC: BufferDesc (w, h, refresh n/d, format 87 =
        // B8G8R8A8_UNORM, scanline, scaling), SampleDesc 1/0, BufferUsage
        // RENDER_TARGET_OUTPUT, BufferCount, OutputWindow, Windowed,
        // SwapEffect, Flags.
        const std::array<u32, 11> prefix{
            width, height, 60, 1, 87, 0, 0, 1, 0, 0x20, buffer_count,
        };
        EXPECT_TRUE(memory.write_bytes(
            SWAP_DESC, reinterpret_cast<const Byte*>(prefix.data()),
            sizeof(prefix)).is_ok());
        EXPECT_TRUE(memory.write_u32(SWAP_DESC + 44, 0).is_ok());
        EXPECT_TRUE(memory.write_u64(SWAP_DESC + 48, kForeignHwnd).is_ok());
        EXPECT_TRUE(memory.write_u32(SWAP_DESC + 56, 1).is_ok());
        EXPECT_TRUE(memory.write_u32(SWAP_DESC + 60, swap_effect).is_ok());
        EXPECT_TRUE(memory.write_u32(SWAP_DESC + 64, 0).is_ok());
        set_arg(0, factory);
        set_arg(1, device);
        set_arg(2, SWAP_DESC);
        set_arg(3, SWAP_OUT);
        Marshaler marshaler(memory);
        marshaler.attach_cpu(cpu);
        dxgi.impl_CreateSwapChain(marshaler);
        EXPECT_EQ(cpu.gpr.rax, d3d11::S_OK);
        return memory.read_u64(SWAP_OUT).value();
    }

    // The foreign owner: records each frame and holds the FIRST one (so its
    // allocation stays in flight) until released.
    struct Owner {
        std::mutex mutex;
        std::condition_variable cv;
        std::vector<std::array<u64, 3>> frames;  // handle, width, height
        bool release_first{false};
    };

    void install_owner(Owner& owner) {
        backend.state.force_shared_handle = true;
        backend.state.unique_shared_handles = true;
        backend.state.wait_idle_ok = true;
        d3d11.set_foreign_window_presenter(
            [](u64 hwnd) { return hwnd == kForeignHwnd; },
            [](u64, const std::vector<u8>&, u32, u32) { return false; },
            [&owner](u64, u64 shared_handle, u32 width, u32 height, u32, u32,
                     u32) {
                std::unique_lock<std::mutex> lock(owner.mutex);
                owner.frames.push_back({shared_handle, width, height});
                owner.cv.notify_all();
                if (owner.frames.size() == 1) {
                    owner.cv.wait(lock, [&] { return owner.release_first; });
                }
                return true;
            });
    }

    static bool wait_frames(Owner& owner, usize count) {
        std::unique_lock<std::mutex> lock(owner.mutex);
        return owner.cv.wait_for(lock, std::chrono::seconds(2), [&] {
            return owner.frames.size() >= count;
        });
    }

    static void release_owner(Owner& owner) {
        {
            std::lock_guard<std::mutex> lock(owner.mutex);
            owner.release_first = true;
        }
        owner.cv.notify_all();
    }

    // Present on its own thread and CPU state, holding the API lock the way
    // every guest D3D11/DXGI entry does (d3d11_com_method).
    std::thread present_locked(GuestAddr chain, std::atomic<bool>& done,
                               std::atomic<u64>& result) {
        return std::thread([this, chain, &done, &result] {
            cpu::CpuState own = cpu;
            own.gpr.rcx = chain;
            own.gpr.rdx = 0;
            own.gpr.r8 = 0;
            Marshaler marshaler(memory);
            marshaler.attach_cpu(own);
            {
                DxgiManager::ApiLock lock(dxgi);
                d3d11.impl_SwapChainMethod(marshaler, 8);
            }
            result.store(own.gpr.rax, std::memory_order_release);
            done.store(true, std::memory_order_release);
        });
    }

    // Present #1 hands buffer A to the owner, which holds it; Present #2 then
    // has to wait before A can become buffer zero again.
    void first_present_held(GuestAddr chain, Owner& owner) {
        set_arg(0, chain);
        set_arg(1, 0);
        set_arg(2, 0);
        Marshaler marshaler(memory);
        marshaler.attach_cpu(cpu);
        {
            DxgiManager::ApiLock lock(dxgi);
            d3d11.impl_SwapChainMethod(marshaler, 8);
        }
        ASSERT_EQ(cpu.gpr.rax, d3d11::S_OK);
        ASSERT_TRUE(wait_frames(owner, 1));
    }
};

TEST_F(D3D11PresentUnlockedWaitTest, ReuseWaitDoesNotHoldTheApiLock) {
    create_factory_and_device();
    const GuestAddr chain =
        create_chain(320, 180, 2, kSwapEffectFlipSequential);
    ASSERT_NE(chain, 0u);
    Owner owner;
    install_owner(owner);
    first_present_held(chain, owner);

    std::atomic<bool> done{false};
    std::atomic<u64> result{0};
    std::thread second = present_locked(chain, done, result);
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    // Flip-model back-pressure still holds: the present waits for A ...
    EXPECT_FALSE(done.load(std::memory_order_acquire));
    // ... but not with the API lock: another thread's D3D11/DXGI call gets
    // in (and sees the chain as it was: nothing of Present #2 happened yet).
    const auto started = std::chrono::steady_clock::now();
    bool entered = false;
    while (std::chrono::steady_clock::now() - started <
           std::chrono::milliseconds(500)) {
        if (dxgi.api_mutex().try_lock()) {
            entered = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_TRUE(entered) << "Present held the API lock across the reuse wait";
    if (entered) {
        {
            DxgiManager::ApiLock lock(dxgi);
            Marshaler marshaler(memory);
            marshaler.attach_cpu(cpu);
            set_arg(0, chain);
            set_arg(1, BUFFER_OUT);
            d3d11.impl_SwapChainMethod(marshaler, 17);  // GetLastPresentCount
            EXPECT_EQ(cpu.gpr.rax, d3d11::S_OK);
            EXPECT_EQ(memory.read_u32(BUFFER_OUT).value(), 1u);
        }
        dxgi.api_mutex().unlock();
    }
    EXPECT_FALSE(done.load(std::memory_order_acquire));

    release_owner(owner);
    second.join();
    EXPECT_EQ(result.load(), d3d11::S_OK);
    ASSERT_TRUE(wait_frames(owner, 2));
    EXPECT_NE(owner.frames[0][0], owner.frames[1][0]);
}

TEST_F(D3D11PresentUnlockedWaitTest, ResizeBuffersDuringTheWaitIsSeenByPresent) {
    create_factory_and_device();
    const GuestAddr chain =
        create_chain(320, 180, 2, kSwapEffectFlipSequential);
    ASSERT_NE(chain, 0u);
    Owner owner;
    install_owner(owner);
    first_present_held(chain, owner);

    std::atomic<bool> done{false};
    std::atomic<u64> result{0};
    std::thread second = present_locked(chain, done, result);
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    ASSERT_FALSE(done.load(std::memory_order_acquire));
    {
        // ResizeBuffers(0, 160, 90, UNKNOWN, 0) from another thread while the
        // present waits: it must get the lock and replace the ring.
        DxgiManager::ApiLock lock(dxgi);
        Marshaler marshaler(memory);
        marshaler.attach_cpu(cpu);
        set_arg(0, chain);
        set_arg(1, 0);
        set_arg(2, 160);
        set_arg(3, 90);
        set_arg(4, 0);
        set_arg(5, 0);
        d3d11.impl_SwapChainMethod(marshaler, 13);
        EXPECT_EQ(cpu.gpr.rax, d3d11::S_OK);
    }
    // Once the owner lets go, the waiting present re-validates and presents
    // the RESIZED chain, as a Present called after ResizeBuffers would.
    release_owner(owner);
    second.join();
    EXPECT_EQ(result.load(), d3d11::S_OK);
    ASSERT_TRUE(wait_frames(owner, 2));
    EXPECT_EQ(owner.frames[1][1], 160u);
    EXPECT_EQ(owner.frames[1][2], 90u);
}

TEST_F(D3D11PresentUnlockedWaitTest, ReleaseDuringTheWaitFailsThePresentCleanly) {
    create_factory_and_device();
    const GuestAddr chain =
        create_chain(320, 180, 2, kSwapEffectFlipSequential);
    ASSERT_NE(chain, 0u);
    Owner owner;
    install_owner(owner);
    first_present_held(chain, owner);

    std::atomic<bool> done{false};
    std::atomic<u64> result{0};
    std::thread second = present_locked(chain, done, result);
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    ASSERT_FALSE(done.load(std::memory_order_acquire));
    {
        DxgiManager::ApiLock lock(dxgi);
        Marshaler marshaler(memory);
        marshaler.attach_cpu(cpu);
        set_arg(0, chain);
        d3d11.impl_SwapChainMethod(marshaler, 2);  // Release: the last one
        EXPECT_EQ(cpu.gpr.rax, 0u);
    }
    release_owner(owner);
    second.join();
    // The chain is gone by the time the present re-validates: it touches
    // nothing of it and fails instead of presenting freed state.
    EXPECT_EQ(result.load(), kDxgiErrorInvalidCall);
    ASSERT_TRUE(wait_frames(owner, 1));
}

TEST_F(D3D11PresentUnlockedWaitTest, MultithreadEnterKeepsTheLockAcrossTheWait) {
    create_factory_and_device();
    const GuestAddr chain =
        create_chain(320, 180, 2, kSwapEffectFlipSequential);
    ASSERT_NE(chain, 0u);
    // The device's ID3D11Multithread facet.
    ASSERT_TRUE(memory.write_bytes(
        IID_ADDRESS,
        reinterpret_cast<const Byte*>(winapi::IID_ID3D11MULTITHREAD.data()),
        winapi::IID_ID3D11MULTITHREAD.size()).is_ok());
    {
        Marshaler marshaler(memory);
        marshaler.attach_cpu(cpu);
        set_arg(0, device);
        set_arg(1, IID_ADDRESS);
        set_arg(2, INTERFACE_OUT);
        d3d11.impl_DeviceMethod(marshaler, 0);
        ASSERT_EQ(cpu.gpr.rax, d3d11::S_OK);
    }
    const GuestAddr multithread = memory.read_u64(INTERFACE_OUT).value();
    ASSERT_NE(multithread, 0u);
    Owner owner;
    install_owner(owner);
    first_present_held(chain, owner);

    // Learn ID3D11Multithread::Enter: the application holds the device's
    // critical section until Leave. A Present inside it that waits for the
    // owner must not give that hold up to other threads.
    std::atomic<bool> entered{false};
    std::atomic<bool> done{false};
    std::atomic<u64> result{0};
    std::thread second([&] {
        cpu::CpuState own = cpu;
        Marshaler marshaler(memory);
        marshaler.attach_cpu(own);
        own.gpr.rcx = multithread;
        {
            DxgiManager::ApiLock lock(dxgi);
            d3d11.impl_MultithreadMethod(marshaler, 3);  // Enter
        }
        entered.store(true, std::memory_order_release);
        own.gpr.rcx = chain;
        own.gpr.rdx = 0;
        own.gpr.r8 = 0;
        {
            DxgiManager::ApiLock lock(dxgi);
            d3d11.impl_SwapChainMethod(marshaler, 8);
        }
        result.store(own.gpr.rax, std::memory_order_release);
        own.gpr.rcx = multithread;
        {
            DxgiManager::ApiLock lock(dxgi);
            d3d11.impl_MultithreadMethod(marshaler, 4);  // Leave
        }
        done.store(true, std::memory_order_release);
    });
    while (!entered.load(std::memory_order_acquire)) std::this_thread::yield();
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    bool got_lock = false;
    const auto started = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - started <
           std::chrono::milliseconds(100)) {
        if (dxgi.api_mutex().try_lock()) {
            got_lock = true;
            dxgi.api_mutex().unlock();
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_FALSE(got_lock)
        << "Present gave up an ID3D11Multithread::Enter hold while waiting";
    EXPECT_FALSE(done.load(std::memory_order_acquire));
    release_owner(owner);
    second.join();
    EXPECT_EQ(result.load(), d3d11::S_OK);
    ASSERT_TRUE(wait_frames(owner, 2));
}

TEST_F(D3D11PresentUnlockedWaitTest, DoNotWaitReturnsWasStillDrawingOnReuse) {
    create_factory_and_device();
    const GuestAddr chain =
        create_chain(320, 180, 2, kSwapEffectFlipSequential);
    ASSERT_NE(chain, 0u);
    Owner owner;
    install_owner(owner);
    first_present_held(chain, owner);
    const u32 copies_before = backend.state.texture_copies;

    Marshaler marshaler(memory);
    marshaler.attach_cpu(cpu);
    // Learn DXGI_PRESENT_DO_NOT_WAIT: a present that would block returns
    // DXGI_ERROR_WAS_STILL_DRAWING instead, and presents nothing.
    constexpr u32 kDoNotWait = 0x8;
    constexpr u32 kWasStillDrawing = 0x887A000Au;
    const auto started = std::chrono::steady_clock::now();
    {
        DxgiManager::ApiLock lock(dxgi);
        set_arg(0, chain);
        set_arg(1, 0);
        set_arg(2, kDoNotWait);
        d3d11.impl_SwapChainMethod(marshaler, 8);
    }
    EXPECT_LT(std::chrono::steady_clock::now() - started,
              std::chrono::milliseconds(100));
    EXPECT_EQ(cpu.gpr.rax, kWasStillDrawing);
    // No side effect of the present: not counted, not rotated, not handed on.
    set_arg(0, chain);
    set_arg(1, BUFFER_OUT);
    d3d11.impl_SwapChainMethod(marshaler, 17);  // GetLastPresentCount
    EXPECT_EQ(cpu.gpr.rax, d3d11::S_OK);
    EXPECT_EQ(memory.read_u32(BUFFER_OUT).value(), 1u);
    EXPECT_EQ(backend.state.texture_copies, copies_before);
    {
        std::lock_guard<std::mutex> lock(owner.mutex);
        EXPECT_EQ(owner.frames.size(), 1u);
    }

    release_owner(owner);
    // Once the owner has let go, nothing blocks and DO_NOT_WAIT presents.
    bool presented = false;
    for (int attempt = 0; attempt < 200 && !presented; ++attempt) {
        set_arg(0, chain);
        set_arg(1, 0);
        set_arg(2, kDoNotWait);
        d3d11.impl_SwapChainMethod(marshaler, 8);
        presented = cpu.gpr.rax == d3d11::S_OK;
        if (!presented) {
            ASSERT_EQ(cpu.gpr.rax, kWasStillDrawing);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    EXPECT_TRUE(presented);
    ASSERT_TRUE(wait_frames(owner, 2));
}

// FLIP_SEQUENTIAL with dirty / scroll rectangles: replay every copy the
// backend was asked for against a pixel model of each allocation, and check
// that buffer zero always holds exactly the previously presented frame --
// the same as the whole-frame copy -- while region copies are used.
TEST_F(D3D11PresentUnlockedWaitTest, DirtyRectCarryForwardKeepsExactContents) {
    create_factory_and_device();
    constexpr u32 W = 64;
    constexpr u32 H = 32;
    const GuestAddr chain = create_chain(W, H, 3, kSwapEffectFlipSequential);
    ASSERT_NE(chain, 0u);

    constexpr GuestAddr PARAMS = DATA_BASE + 0x800;
    constexpr GuestAddr RECTS = DATA_BASE + 0x840;
    constexpr GuestAddr SCROLL = DATA_BASE + 0x900;
    constexpr GuestAddr OFFSET = DATA_BASE + 0x920;
    using Rect = std::array<i32, 4>;
    struct Frame {
        bool present1;
        std::vector<Rect> dirty;
        bool scroll;
    };
    const std::vector<Frame> frames{
        {false, {}, false},                                // whole frame
        {true, {{0, 0, 8, 8}}, false},
        {true, {{10, 4, 20, 30}, {12, 6, 40, 10}}, false},  // overlapping
        {true, {{60, 28, 64, 32}}, false},
        {true, {{0, 20, 64, 22}}, true},                    // + scroll dest
        {true, {}, true},                                   // scroll only
        {false, {}, false},                                 // Present: whole
        {true, {{5, 5, 6, 6}}, false},
        {true, {{30, 0, 31, 32}}, false},
        {true, {{1, 1, 2, 2}, {3, 3, 4, 4}}, false},
        {true, {{16, 16, 48, 24}}, false},
    };
    const Rect scroll_dest{0, 0, 64, 12};
    const std::array<i32, 2> scroll_offset{0, -4};

    using Image = std::vector<int>;
    std::map<const void*, Image> images;
    const auto image = [&](const void* texture) -> Image& {
        auto [it, inserted] = images.try_emplace(texture);
        if (inserted) it->second.assign(W * H, -1);  // never written
        return it->second;
    };
    Image reference(W * H, -1);
    const auto paint = [&](Image& target, const Rect& r, int value) {
        for (i32 y = r[1]; y < r[3]; ++y) {
            for (i32 x = r[0]; x < r[2]; ++x) target[y * W + x] = value;
        }
    };

    usize consumed = 0;
    Marshaler marshaler(memory);
    marshaler.attach_cpu(cpu);
    for (usize k = 0; k < frames.size(); ++k) {
        const Frame& frame = frames[k];
        const int value = static_cast<int>(k) + 1;
        std::vector<Rect> changed = frame.dirty;
        if (frame.scroll) changed.push_back(scroll_dest);
        if (!frame.present1 || changed.empty()) {
            changed = {Rect{0, 0, static_cast<i32>(W), static_cast<i32>(H)}};
        }
        set_arg(0, chain);
        set_arg(1, 0);
        set_arg(2, 0);
        if (frame.present1) {
            ASSERT_TRUE(memory.write_u32(PARAMS, static_cast<u32>(
                frame.dirty.size())).is_ok());
            ASSERT_TRUE(memory.write_u64(
                PARAMS + 8, frame.dirty.empty() ? 0 : RECTS).is_ok());
            ASSERT_TRUE(memory.write_u64(
                PARAMS + 16, frame.scroll ? SCROLL : 0).is_ok());
            ASSERT_TRUE(memory.write_u64(
                PARAMS + 24, frame.scroll ? OFFSET : 0).is_ok());
            for (usize i = 0; i < frame.dirty.size(); ++i) {
                ASSERT_TRUE(memory.write_bytes(
                    RECTS + i * 16,
                    reinterpret_cast<const Byte*>(frame.dirty[i].data()),
                    16).is_ok());
            }
            ASSERT_TRUE(memory.write_bytes(
                SCROLL, reinterpret_cast<const Byte*>(scroll_dest.data()),
                16).is_ok());
            ASSERT_TRUE(memory.write_bytes(
                OFFSET, reinterpret_cast<const Byte*>(scroll_offset.data()),
                8).is_ok());
            set_arg(3, PARAMS);
            d3d11.impl_SwapChainMethod(marshaler, 22);
        } else {
            d3d11.impl_SwapChainMethod(marshaler, 8);
        }
        ASSERT_EQ(cpu.gpr.rax, d3d11::S_OK) << "frame " << k;

        // Every copy of this present reads the buffer the frame was drawn
        // in. Before the frame was drawn it must have held the previous
        // frame exactly (from the second frame on).
        const auto& log = backend.state.texture_copy_log;
        ASSERT_GT(log.size(), consumed) << "frame " << k;
        const void* drawn = log[consumed].src;
        Image& buffer = image(drawn);
        if (k > 0) {
            EXPECT_EQ(buffer, reference)
                << "buffer zero of frame " << k
                << " did not hold the previously presented frame";
        }
        // The application draws exactly the pixels it names.
        for (const Rect& r : changed) {
            paint(buffer, r, value);
            paint(reference, r, value);
        }
        for (; consumed < log.size(); ++consumed) {
            const auto& copy = log[consumed];
            ASSERT_EQ(copy.src, drawn);
            const Image source = image(copy.src);
            Image& target = image(copy.dst);
            if (copy.whole) {
                target = source;
                continue;
            }
            for (u32 y = copy.box[1]; y < copy.box[1] + copy.box[3]; ++y) {
                for (u32 x = copy.box[0]; x < copy.box[0] + copy.box[2];
                     ++x) {
                    target[y * W + x] = source[y * W + x];
                }
            }
        }
    }
    // One more plain present checks the last frame's carry too.
    set_arg(0, chain);
    set_arg(1, 0);
    set_arg(2, 0);
    d3d11.impl_SwapChainMethod(marshaler, 8);
    ASSERT_EQ(cpu.gpr.rax, d3d11::S_OK);
    ASSERT_GT(backend.state.texture_copy_log.size(), consumed);
    EXPECT_EQ(image(backend.state.texture_copy_log[consumed].src), reference);

    // The fresh ring (the first BufferCount - 1 rotations) and the frames
    // presented whole were carried whole; the rest by region.
    EXPECT_GT(backend.state.texture_region_copies, 0u);
    EXPECT_LT(backend.state.texture_copies, frames.size());
}

}  // namespace
}  // namespace vitreo::winapi::d3d11_test
