// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file large_stack.hpp
/// @brief Running deeply recursive host work on a host stack that can hold it.
///
/// Guest worker threads run on std::thread host threads, which macOS gives a
/// 512 KB stack (only the main thread gets 8 MB). Host code that recurses on
/// the guest's input -- SPIRV-Cross walks a shader's structured control flow
/// one frame per nested block -- can need several megabytes on a large
/// shader, and overflowing the stack faults the guest thread.
/// run_on_large_stack runs such work on a dedicated host thread with
/// kLargeHostStackBytes when the calling thread's stack is smaller, and on
/// the calling thread otherwise. The caller blocks until it is done; where
/// exceptions are enabled, one the work throws is rethrown on the caller.

#include <vitreo/common.hpp>

#include <exception>
#include <pthread.h>
#include <utility>

namespace vitreo::platform {

/// The stack run_on_large_stack guarantees.
inline constexpr usize kLargeHostStackBytes = 64u * 1024u * 1024u;
/// A calling thread with at least this much stack runs the work itself.
inline constexpr usize kLargeHostStackInline = 8u * 1024u * 1024u;

template <typename Work>
void run_on_large_stack(Work&& work) {
    if (pthread_get_stacksize_np(pthread_self()) >= kLargeHostStackInline) {
        std::forward<Work>(work)();
        return;
    }
    struct Call {
        Work* work;
        std::exception_ptr error;
    } call{&work, nullptr};
    pthread_attr_t attributes;
    pthread_t thread;
    bool started = pthread_attr_init(&attributes) == 0;
    if (started) {
        started = pthread_attr_setstacksize(&attributes, kLargeHostStackBytes) == 0 &&
                  pthread_create(&thread, &attributes, [](void* raw) -> void* {
                      auto* c = static_cast<Call*>(raw);
#if defined(__cpp_exceptions)
                      try {
                          (*c->work)();
                      } catch (...) {
                          c->error = std::current_exception();
                      }
#else
                      (*c->work)();
#endif
                      return nullptr;
                  }, &call) == 0;
        pthread_attr_destroy(&attributes);
    }
    if (!started) {
        // No thread to be had: the calling stack is all there is.
        std::forward<Work>(work)();
        return;
    }
    (void)pthread_join(thread, nullptr);
#if defined(__cpp_exceptions)
    if (call.error) std::rethrow_exception(call.error);
#endif
}

}  // namespace vitreo::platform
