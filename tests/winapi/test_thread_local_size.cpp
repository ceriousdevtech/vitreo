// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_thread_local_size.cpp
/// @brief What one thread's thread-local storage costs.
///
/// macOS allocates and fills all of a program's thread-local storage for each
/// thread that touches any of it, so a large thread-local array costs its size
/// in every thread, used or not. A header's thread-local counts once for each
/// file that includes it: the linker keeps every copy of its storage.

#include <vitreo/common.hpp>

#include <gtest/gtest.h>

#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>

namespace vitreo {
namespace {

usize section_size(const char* name) {
    const section_64* const found =
        getsectbynamefromheader_64(&_mh_execute_header, "__DATA", name);
    return found != nullptr ? static_cast<usize>(found->size) : 0;
}

TEST(ThreadLocalSize, AThreadPaysForLessThan64KiB) {
    const usize data = section_size("__thread_data");
    const usize zero = section_size("__thread_bss");
    ASSERT_NE(data + zero, 0u);
    EXPECT_LT(data + zero, usize{64} << 10)
        << "initialised " << data << ", zero " << zero
        << ": allocate a large thread-local array on first use instead";
}

} // namespace
} // namespace vitreo
