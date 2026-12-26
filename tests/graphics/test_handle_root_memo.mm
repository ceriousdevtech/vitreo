// SPDX-License-Identifier: LGPL-2.1-only
//
// HandleRootMemo (metal_submit_queue_internal.hpp): the encode thread's
// memo of texture_resource_root() across lists. Its contract: the same
// answer as texture_resource_root, and an entry keeps its handle alive
// (so the address cannot name another object) until flush() releases it.

#include "graphics/metal/metal_submit_queue_internal.hpp"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <gtest/gtest.h>

#include <atomic>
#include <thread>
#include <vector>

#if __has_feature(objc_arc)
#error "test_handle_root_memo.mm counts retains explicitly (MRC)"
#endif

namespace {
std::atomic<int> g_memo_deallocs{0};
}  // namespace

@interface VitreoHandleRootMemoProbe : NSObject
@end

@implementation VitreoHandleRootMemoProbe
- (void)dealloc {
    g_memo_deallocs.fetch_add(1, std::memory_order_relaxed);
    [super dealloc];
}
@end

namespace vitreo::graphics {
namespace {

id<MTLTexture> make_texture(id<MTLDevice> device) {
    MTLTextureDescriptor* desc =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                           width:16
                                                          height:16
                                                       mipmapped:YES];
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
    desc.storageMode = MTLStorageModePrivate;
    return [device newTextureWithDescriptor:desc];
}

TEST(HandleRootMemo, AnswersAsTextureResourceRoot) {
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (device == nil) GTEST_SKIP() << "no Metal device";
    id<MTLTexture> parent = make_texture(device);
    id<MTLTexture> view = [parent newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                    textureType:MTLTextureType2D
                                                         levels:NSMakeRange(1, 1)
                                                         slices:NSMakeRange(0, 1)];
    id<MTLTexture> view_of_view = [view newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm];
    id<MTLBuffer> buffer = [device newBufferWithLength:64 options:MTLResourceStorageModeShared];
    ASSERT_NE(view, nil);
    ASSERT_NE(view_of_view, nil);
    ASSERT_NE(buffer, nil);

    HandleRootMemo memo;
    // Twice each: the second answer comes from the memo.
    for (int pass = 0; pass < 2; ++pass) {
        EXPECT_EQ(memo.root_of(nullptr), nullptr);
        EXPECT_EQ(memo.root_of((void*)parent), (void*)parent);
        EXPECT_EQ(memo.root_of((void*)view), (void*)parent);
        EXPECT_EQ(memo.root_of((void*)view_of_view), (void*)parent);
        EXPECT_EQ(memo.root_of((void*)buffer), nullptr) << "a buffer is not a texture";
    }
    EXPECT_EQ(memo.size(), 4u);
    memo.flush();
    EXPECT_EQ(memo.size(), 0u);

    [buffer release];
    [view_of_view release];
    [view release];
    [parent release];
    [device release];
}

// The memo is keyed by address: while an entry lives, the object it names must
// stay alive, or a new object at the same address would get its answer.
TEST(HandleRootMemo, KeepsEachHandleAliveUntilFlush) {
    g_memo_deallocs.store(0);
    HandleRootMemo memo;
    VitreoHandleRootMemoProbe* probe = [[VitreoHandleRootMemoProbe alloc] init];
    EXPECT_EQ(memo.root_of(probe), nullptr) << "a probe is not a texture";
    EXPECT_EQ(memo.root_of(probe), nullptr);
    EXPECT_EQ(memo.size(), 1u) << "one entry per handle";
    [probe release];
    EXPECT_EQ(g_memo_deallocs.load(), 0) << "the entry still holds the handle";
    memo.flush();
    EXPECT_EQ(g_memo_deallocs.load(), 1) << "flush releases it";
}

// More handles than the memo holds: full probe runs replace their home slot
// and the load limit flushes. No handle leaks or is released twice, and the
// memo never answers for a handle it no longer holds.
TEST(HandleRootMemo, OverflowNeitherLeaksNorOverReleases) {
    g_memo_deallocs.store(0);
    constexpr int kHandles = static_cast<int>(HandleRootMemo::kSlots) * 3;
    std::vector<VitreoHandleRootMemoProbe*> probes;
    probes.reserve(kHandles);
    {
        HandleRootMemo memo;
        for (int i = 0; i < kHandles; ++i) {
            VitreoHandleRootMemoProbe* probe = [[VitreoHandleRootMemoProbe alloc] init];
            probes.push_back(probe);
            EXPECT_EQ(memo.root_of(probe), nullptr);
            EXPECT_LE(memo.size(), HandleRootMemo::kSlots / 4 * 3);
        }
        // Look every handle up again while this test still holds all of them.
        for (VitreoHandleRootMemoProbe* probe : probes) {
            EXPECT_EQ(memo.root_of(probe), nullptr);
        }
        for (VitreoHandleRootMemoProbe* probe : probes) [probe release];
        EXPECT_EQ(g_memo_deallocs.load(), kHandles - static_cast<int>(memo.size()))
            << "exactly the handles the memo still holds are alive";
    }  // the destructor flushes
    EXPECT_EQ(g_memo_deallocs.load(), kHandles);
}

// A frame's distinct handles fit without a load-limit flush: the memo lives
// for a frame, and a flush in the middle of it resolves every handle again
// through the associated-object lookup. 8,192 is above the 3,072 a 4,096-slot
// memo held, and below the D3D12 replay bench's per-frame handle count.
TEST(HandleRootMemo, AFrameOfDistinctHandlesFitsWithoutAFlush) {
    g_memo_deallocs.store(0);
    constexpr int kHandles = 8192;
    static_assert(kHandles <= static_cast<int>(HandleRootMemo::kSlots / 4 * 3));
    std::vector<VitreoHandleRootMemoProbe*> probes;
    probes.reserve(kHandles);
    {
        HandleRootMemo memo;
        for (int i = 0; i < kHandles; ++i) {
            VitreoHandleRootMemoProbe* probe = [[VitreoHandleRootMemoProbe alloc] init];
            probes.push_back(probe);
            EXPECT_EQ(memo.root_of(probe), nullptr);
        }
        // A load-limit flush would leave at most kHandles - 3,072 entries; a
        // full probe run only replaces its home slot (a handful at half load).
        EXPECT_GE(memo.size(), static_cast<usize>(kHandles) * 99u / 100u)
            << "no flush within a frame";
        for (VitreoHandleRootMemoProbe* probe : probes) [probe release];
        EXPECT_EQ(g_memo_deallocs.load(), kHandles - static_cast<int>(memo.size()))
            << "exactly the handles the memo still holds are alive";
    }
    EXPECT_EQ(g_memo_deallocs.load(), kHandles);
}

TEST(HandleRootMemo, EachThreadHasItsOwn) {
    HandleRootMemo* here = &encode_root_memo();
    HandleRootMemo* there = nullptr;
    std::thread([&] { there = &encode_root_memo(); }).join();
    EXPECT_NE(here, there);
    EXPECT_EQ(here, &encode_root_memo());
}

}  // namespace
}  // namespace vitreo::graphics
