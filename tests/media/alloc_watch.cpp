// SPDX-License-Identifier: LGPL-2.1-only

#include "media/alloc_watch.hpp"

#include <cstdlib>
#include <new>

namespace {

thread_local int g_depth = 0;
thread_local std::size_t g_largest = 0;

void* try_allocate(std::size_t n) noexcept {
    if (g_depth > 0 && n > g_largest) g_largest = n;
    for (;;) {
        if (void* p = std::malloc(n ? n : 1)) return p;
        std::new_handler h = std::get_new_handler();
        if (!h) return nullptr;
        h();
    }
}

void* allocate(std::size_t n) {
    void* p = try_allocate(n);
    if (p == nullptr) std::abort();  // exceptions are disabled: a failed allocation ends the test run
    return p;
}

}  // namespace

// The nothrow forms are replaced too: the library's call the throwing one,
// which ends the run here. The aligned forms are not used by the containers
// the watch is for.
void* operator new(std::size_t n) { return allocate(n); }
void* operator new[](std::size_t n) { return allocate(n); }
void* operator new(std::size_t n, const std::nothrow_t&) noexcept { return try_allocate(n); }
void* operator new[](std::size_t n, const std::nothrow_t&) noexcept { return try_allocate(n); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }

namespace vitreo::mediatest {

AllocWatch::AllocWatch() {
    if (g_depth++ == 0) g_largest = 0;
}
AllocWatch::~AllocWatch() { --g_depth; }
std::size_t AllocWatch::largest() const { return g_largest; }

}  // namespace vitreo::mediatest
