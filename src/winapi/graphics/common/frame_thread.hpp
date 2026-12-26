// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include <pthread.h>
#include <sys/qos.h>

/// @file frame_thread.hpp
/// @brief The host threads a guest's frame passes through.

namespace vitreo::winapi::inline graphics {

/// For a host thread that hands the guest's work to the GPU, or tells the
/// guest that the GPU is done: it runs ahead of the guest's threads.
///
/// A Darwin thread starts at its creator's QoS, here some guest thread's. A
/// guest whose job threads fill every core then keeps this one waiting for a
/// core, and with it the GPU and whoever waits for the fence. It runs no guest
/// code and sleeps for most of a frame, so it takes little from them.
inline void run_ahead_of_guest_threads(const char* name) {
    (void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    pthread_setname_np(name);
}

}  // namespace vitreo::winapi::graphics
