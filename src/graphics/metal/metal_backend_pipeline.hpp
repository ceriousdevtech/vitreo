// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file metal_backend_pipeline.hpp
/// @brief Render pipelines and the shader compile options they share
///
/// Private to vitreo_graphics_metal, split out of metal_device.mm: included
/// only by that target's .mm files, after <Metal/Metal.h> (the layering
/// check keeps Apple framework imports out of headers).

#include <vitreo/common.hpp>
#include "graphics/contracts/backend_device.hpp"
#include "graphics/metal/metal_minmax_rebuild.hpp"

#include <atomic>
#include <functional>
#include <memory>
#include <string>

namespace vitreo::graphics {

std::string shader_tag(const char* stage, const std::string& msl);

[[nodiscard]] MTLCompileOptions* metal_compile_options(BackendMathMode mode,
                                                        bool invariance);

/// @p msl as the source a library whose function @p entry is used compiles,
/// and that function's name in it (VITREO_METAL_COMPILE_SALT).
[[nodiscard]] NSString* metal_shader_source(const std::string& msl, const std::string& entry);
/// With @p features in place of enabled_sampler_features().
[[nodiscard]] NSString* metal_shader_source(const std::string& msl, const std::string& entry,
                                            unsigned features);
[[nodiscard]] NSString* metal_entry_name(const std::string& entry);

/// Shared immutable functions for render and compute pipelines. Source,
/// entry, math policy and sampler feature definitions participate in the key.
/// Compute callers wait for compilation and receive the original failure.
[[nodiscard]] id<MTLFunction> metal_cached_shader_function(
    id<MTLDevice> device, const std::string& source, const std::string& entry,
    BackendMathMode math_mode, bool invariance, bool wait, std::string& failure);

/// The depth-free twin of a render pipeline state (BackendPipelineDesc::
/// depth_free_twin): the same pipeline with no depth or stencil format, or
/// null while it compiles, when it failed, or when none was asked for. It
/// lives as long as @p render_pipeline_state.
[[nodiscard]] void* metal_depth_free_twin(void* render_pipeline_state) noexcept;

/// Runs @p build in the background and returns a retained object that stands
/// in for the pipeline state until it is done. @p build returns a retained
/// render or compute pipeline state, or null.
[[nodiscard]] void* start_deferred_pipeline_state(std::function<void*()> build);
/// The native pipeline state of what a draw or dispatch recorded: @p recorded
/// itself, or, for a stand-in (start_deferred_pipeline_state), the state it
/// stands for, waiting until that is built. Null when the build failed.
/// Lives as long as @p recorded.
[[nodiscard]] void* metal_pipeline_state_of(void* recorded) noexcept;

class MetalBackendPipeline final : public BackendPipeline {
public:
    MetalBackendPipeline(void* device, const BackendPipelineDesc& desc);

    ~MetalBackendPipeline() override {
        if (void* state = m_state.load(); state != nullptr) CFRelease(state);
    }

    bool valid() const noexcept override { return m_state.load() != nullptr; }
    /// The render pipeline state, rebuilt with the MIN/MAX reduction first
    /// when that was compiled out (metal_minmax_rebuild.hpp), or the
    /// stand-in of one still compiling (metal_pipeline_state_of).
    /// @p features: SamplerFeature bits the draw's own sampler tables ask for.
    void* state(unsigned features = 0) const noexcept {
        return m_sampler_features ? m_sampler_features->current(m_state, enabled_sampler_features() | features) : m_state.load(std::memory_order_acquire);
    }
    /// The state, handed to the caller (a rebuild's fresh pipeline).
    void* release_state() noexcept { return m_state.exchange(nullptr); }
    bool dynamic_vertex_strides() const noexcept override {
        return m_dynamic_vertex_strides;
    }
    /// Bit s: input stream s takes the draw's stride.
    u32 dynamic_stream_mask() const noexcept { return m_dynamic_stream_mask; }

    /// Vertex streams start above CB slots (0 = D3D9 inline, 2+N = D3D11 CBs).
    /// Input-assembler streams bind at BACKEND_VERTEX_BUFFER_BASE + slot. The
    /// window is defined once in the backend contract alongside the b#/t#/u#
    /// windows so it cannot drift into them.
    static constexpr NSUInteger VERTEX_BUFFER_BASE = BACKEND_VERTEX_BUFFER_BASE;
    /// Compatibility alias for single-stream frontends (D3D9 / slot 0).
    static constexpr NSUInteger VERTEX_BUFFER_INDEX = VERTEX_BUFFER_BASE;
private:
    /// Keeps what a rebuild for a sampler feature the state was compiled
    /// without needs; nothing when it has every feature its shaders name.
    void keep_for_rebuild(void* device, const BackendPipelineDesc& desc,
                          unsigned source_features, unsigned compiled_features);

    mutable std::atomic<void*> m_state{nullptr};
    std::unique_ptr<SamplerFeatureRebuild> m_sampler_features;
    bool m_dynamic_vertex_strides{false};
    u32 m_dynamic_stream_mask{0};
};

} // namespace vitreo::graphics
