#pragma once
/// @file peer_win_events.hpp
/// @brief WinEvents between the processes of one desktop: sending this
///        process's to the others, and noticing that another process is gone.

#include "vitreo/common.hpp"

#include <functional>
#include <memory>

namespace vitreo::ipc {
struct RemoteWinEvent;
}

namespace vitreo::winapi::inline user32 {

/// Send @p event to process @p host_pid. The caller does not wait for the
/// other process to take it; events reach one process in the order sent.
void send_peer_win_event(u32 host_pid, const ipc::RemoteWinEvent& event);

/// The windows of the other processes, for a process with a WinEvent
/// registration. A process that ends takes its windows along, and Windows
/// raises OBJECT_HIDE and OBJECT_DESTROY for them even when it was killed
/// (winevent_cross_process_probe "killed with its window on screen"). A killed
/// process cannot tell anybody, so each listener watches for it.
class PeerWindowWatch {
public:
    using Raise = std::function<void(const ipc::RemoteWinEvent& event)>;
    /// @p raise runs on a private queue, never after the destructor returns.
    explicit PeerWindowWatch(Raise raise);
    ~PeerWindowWatch();
    PeerWindowWatch(const PeerWindowWatch&) = delete;
    PeerWindowWatch& operator=(const PeerWindowWatch&) = delete;

    /// Take in the top-level windows that exist now.
    void add_existing();
    /// Follow what an event of another process says about its window.
    void note(const ipc::RemoteWinEvent& event);

private:
    struct State;
    std::unique_ptr<State> m_state;
};

} // namespace vitreo::winapi::inline user32
