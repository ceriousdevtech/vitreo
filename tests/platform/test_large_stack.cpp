// SPDX-License-Identifier: LGPL-2.1-only
#include "platform/large_stack.hpp"

#include <gtest/gtest.h>

#include <pthread.h>
#include <stdexcept>
#include <thread>

namespace vitreo::platform {
namespace {

// About 2 KB of frame per level: 4096 levels need ~8 MB, far past the
// 512 KB a std::thread gets on macOS.
[[gnu::noinline]] unsigned deep(unsigned levels) {
    volatile unsigned char frame[2048];
    frame[0] = static_cast<unsigned char>(levels);
    if (levels == 0) return frame[0];
    return deep(levels - 1) + frame[0] - static_cast<unsigned char>(levels) + 1;
}

TEST(LargeStack, StdThreadStackIsTooSmallForTheWork) {
    // The premise: a std::thread's stack cannot hold the recursion below.
    std::size_t size = 0;
    std::thread([&] { size = pthread_get_stacksize_np(pthread_self()); }).join();
    EXPECT_LT(size, kLargeHostStackInline);
}

TEST(LargeStack, DeepRecursionFromAStdThreadRunsOnTheLargeStack) {
    unsigned result = 0;
    std::size_t ran_with = 0;
    std::thread([&] {
        run_on_large_stack([&] {
            ran_with = pthread_get_stacksize_np(pthread_self());
            result = deep(4096);
        });
    }).join();
    EXPECT_GE(ran_with, kLargeHostStackBytes);
    EXPECT_EQ(result, 4096u);
}

TEST(LargeStack, ALargeCallingStackRunsTheWorkInline) {
    pthread_t caller = pthread_self();
    bool same = false;
    pthread_attr_t attributes;
    ASSERT_EQ(pthread_attr_init(&attributes), 0);
    ASSERT_EQ(pthread_attr_setstacksize(&attributes, kLargeHostStackInline), 0);
    struct Args { pthread_t* caller; bool* same; } args{&caller, &same};
    pthread_t thread;
    ASSERT_EQ(pthread_create(&thread, &attributes, [](void* raw) -> void* {
        auto* a = static_cast<Args*>(raw);
        *a->caller = pthread_self();
        run_on_large_stack([&] { *a->same = pthread_equal(pthread_self(), *a->caller) != 0; });
        return nullptr;
    }, &args), 0);
    pthread_attr_destroy(&attributes);
    pthread_join(thread, nullptr);
    EXPECT_TRUE(same);
}

#if defined(__cpp_exceptions)
TEST(LargeStack, AnExceptionReachesTheCaller) {
    std::thread([] {
        EXPECT_THROW(run_on_large_stack([] { throw std::runtime_error("refused"); }),
                     std::runtime_error);
    }).join();
}
#endif

}  // namespace
}  // namespace vitreo::platform
