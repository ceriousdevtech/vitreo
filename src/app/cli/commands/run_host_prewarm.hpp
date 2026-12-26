#pragma once
// run_host_prewarm.hpp -- host services every guest process waits for, started
// beside its setup.
//
// Bringing up a guest process is a long serial walk, and part of it is waiting
// for other processes and for disk: the window server's display state, the
// Metal device, the translation store's index. Each is a once-only
// initialization its first user would block on. Starting them on their own
// threads as soon as the capsule is known lets those waits overlap the walk;
// a user that arrives early waits for the rest of the same initialization.

#include <thread>
#include <vector>

namespace vitreo::cli {

class HostPrewarm {
public:
    HostPrewarm() = default;
    ~HostPrewarm();
    HostPrewarm(const HostPrewarm&) = delete;
    HostPrewarm& operator=(const HostPrewarm&) = delete;

    /// Call once VITREO_IPC_SCOPE names the capsule: the translation store
    /// lives under it.
    void start();

private:
    std::vector<std::thread> m_threads;
};

}  // namespace vitreo::cli
