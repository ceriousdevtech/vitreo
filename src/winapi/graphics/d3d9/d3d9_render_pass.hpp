// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file d3d9_render_pass.hpp
/// @brief The device's open render pass, which can change the occlusion
///        interval its draws count into.

#include <graphics/contracts/backend_device.hpp>

#include <atomic>
#include <functional>
#include <memory>
#include <utility>

namespace vitreo::winapi::inline d3d9 {

/// A backend pass counts into the one interval it was begun with, and an
/// application may bracket every few draws with a query of its own. This pass
/// begins its backend pass again, contents kept, when a draw belongs to
/// another interval, so the recording thread neither ends the pass nor waits
/// for the draws before it.
///
/// Opened, asked valid() and ended by the recording thread; drawn into by the
/// command-stream worker. end() follows a flush of the stream or happens on
/// the worker.
class D3d9RenderPass final : public ::vitreo::graphics::BackendRenderPass {
public:
    using Interval = std::shared_ptr<::vitreo::graphics::GpuOcclusionCounter>;
    /// Begins the backend pass counting into the interval, on the contents
    /// its attachments have.
    using Begin = std::function<std::unique_ptr<::vitreo::graphics::BackendRenderPass>(
        ::vitreo::graphics::GpuOcclusionCounter* interval)>;

    D3d9RenderPass(Begin begin, Interval interval)
        : m_begin(std::move(begin)), m_interval(std::move(interval)),
          m_pass(m_begin(m_interval.get())),
          m_open(m_pass != nullptr && m_pass->valid()) {}

    [[nodiscard]] bool valid() const noexcept override {
        return m_open.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool draw(const ::vitreo::graphics::BackendDrawCall& call) override {
        return m_pass != nullptr && m_pass->draw(call);
    }

    /// The draws that follow count into `interval` (null: into none). False
    /// when the backend cannot begin such a pass; this one is then closed.
    [[nodiscard]] bool count_into(const Interval& interval) {
        if (interval == m_interval) return valid();
        if (m_pass != nullptr) (void)m_pass->end();
        m_interval = interval;
        m_pass = m_begin(m_interval.get());
        if (m_pass != nullptr && m_pass->valid()) return true;
        m_pass.reset();
        m_open.store(false, std::memory_order_release);
        return false;
    }

    [[nodiscard]] bool end() override {
        m_open.store(false, std::memory_order_release);
        if (m_pass == nullptr) return false;
        const bool ended = m_pass->end();
        m_pass.reset();
        return ended;
    }

private:
    Begin m_begin;
    /// Kept alive while the backend pass counts into it.
    Interval m_interval;
    std::unique_ptr<::vitreo::graphics::BackendRenderPass> m_pass;
    std::atomic<bool> m_open{false};
};

} // namespace vitreo::winapi::d3d9
