#pragma once

/// @file d3d9_test_backend.hpp
/// @brief The mock graphics backend (render pass, swap chain and device) the
///        D3D9 frontend tests run against, and the float-bits helper.

#include "d3d9_test_backend_resources.hpp"

#include <vitreo/common.hpp>
#include <graphics/contracts/backend_device.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace vitreo::winapi::d3d9_test {

/// A completion point whose readiness the test controls
/// (BackendRecord::timestamps_ready); times advance by 1000 ns per point.
class TestGpuTimestamp final : public ::vitreo::graphics::GpuTimestamp {
public:
    TestGpuTimestamp(BackendRecord& record, u64 time_ns)
        : m_record(record), m_time_ns(time_ns) {}
    bool ready() const override { return m_record.timestamps_ready.load(); }
    u64 gpu_time_ns() const override { return m_time_ns; }

private:
    BackendRecord& m_record;
    u64 m_time_ns;
};

/// Counts BackendRecord::samples_per_draw for every draw of a pass bound to
/// it. Untracked (generation 0): complete as soon as it is recorded.
class TestOcclusionCounter final : public ::vitreo::graphics::GpuOcclusionCounter {
public:
    u64 samples() const override { return m_samples; }
    u64 recorded_generation() const override { return m_generation; }
    void add(u64 samples, u64 generation) {
        m_samples += samples;
        m_generation = generation;
    }

private:
    u64 m_samples{0};
    u64 m_generation{0};
};

class TestBackendRenderPass final : public ::vitreo::graphics::BackendRenderPass {
public:
    TestBackendRenderPass(BackendRecord& record, bool has_depth,
                          ::vitreo::graphics::GpuOcclusionCounter* counter = nullptr)
        : m_record(record), m_has_depth(has_depth),
          m_counter(static_cast<TestOcclusionCounter*>(counter)) {
        ++m_record.render_passes_begun;
        if (m_counter != nullptr) ++m_record.counted_passes;
    }
    bool valid() const noexcept override { return m_open; }
    bool draw(const ::vitreo::graphics::BackendDrawCall& call) override {
        if (!m_open || call.pipeline == nullptr ||
            call.vertex_buffer == nullptr) {
            return false;
        }
        // Mirror Metal: depth testing requires a depth attachment.
        if (call.depth_test_enabled && !m_has_depth) {
            return false;
        }
        if (const unsigned delay = m_record.draw_delay_ms.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(delay));
        }
        ++m_record.draws;
        if (m_counter != nullptr) {
            m_counter->add(m_record.samples_per_draw,
                           m_record.recording_generation.load());
        }
        m_record.draw_calls.push_back(call);
        m_record.last_upper_textures = call.upper_fragment_textures != nullptr
                                           ? *call.upper_fragment_textures
                                           : ::vitreo::graphics::BackendUpperFragmentTextures{};
        m_record.draw_vertex_constant_pointers.push_back(
            call.vertex_constants);
        m_record.draw_fragment_constant_pointers.push_back(
            call.fragment_constants);
        const auto copy = [](const void* data, usize size) {
            const auto* bytes = static_cast<const u8*>(data);
            return data != nullptr ? std::vector<u8>(bytes, bytes + size)
                                   : std::vector<u8>{};
        };
        m_record.draw_vertex_constants.push_back(
            copy(call.vertex_constants, call.vertex_constants_size));
        m_record.draw_fragment_constants.push_back(
            copy(call.fragment_constants, call.fragment_constants_size));
        m_record.draws_finished.fetch_add(1);
        return true;
    }
    bool end() override {
        if (!m_open) return false;
        m_open = false;
        ++m_record.render_passes_ended;
        return true;
    }

private:
    BackendRecord& m_record;
    bool m_has_depth{false};
    TestOcclusionCounter* m_counter{nullptr};
    bool m_open{true};
};

class TestBackendSwapChain final : public ::vitreo::graphics::BackendSwapChain {
public:
    TestBackendSwapChain(::vitreo::graphics::BackendSwapChainDesc desc,
                         BackendRecord& record)
        : m_desc(desc), m_record(record) {
        if (record.swap_chain_color_targets) {
            ::vitreo::graphics::BackendTexture2DDesc color{};
            color.width = desc.width;
            color.height = desc.height;
            color.pixel_format = desc.pixel_format;
            color.render_target = true;
            color.shader_resource = true;
            color.sample_count = desc.sample_count;
            m_color = std::make_unique<TestBackendTexture>(color, record);
        }
        if (desc.depth_stencil) {
            ::vitreo::graphics::BackendTexture2DDesc depth{};
            depth.width = desc.width;
            depth.height = desc.height;
            depth.pixel_format = ::vitreo::graphics::PixelFormat::D32Float_S8Uint;
            depth.depth_stencil = true;
            depth.sample_count = desc.sample_count;
            m_depth = std::make_unique<TestBackendTexture>(depth, record);
        }
        record.swap_chain_color_target = m_color.get();
        record.swap_chain_depth_target = m_depth.get();
    }
    ::vitreo::graphics::BackendTexture2D* depth_target() noexcept override {
        return m_depth.get();
    }
    ::vitreo::graphics::BackendTexture2D* color_target() noexcept override {
        return m_color.get();
    }
    bool valid() const noexcept override { return true; }
    const ::vitreo::graphics::BackendSwapChainDesc& desc() const noexcept override {
        return m_desc;
    }
    bool clear_back_buffer(const std::array<float, 4>& color) override {
        ++m_record.back_buffer_clears;
        m_record.last_clear = color;
        return true;
    }
    bool present(unsigned, unsigned) override {
        ++m_record.presents;
        return true;
    }
    bool present_texture_placed(
        ::vitreo::graphics::BackendTexture2D* source,
        const PresentRegion& region, const PresentPlacement& placement,
        unsigned, unsigned) override {
        ++m_record.presents;
        ++m_record.placed_presents;
        m_record.last_present_region = region;
        m_record.last_present_placement = placement;
        m_record.last_present_source = source;
        m_record.last_present_view = m_desc.native_view;
        return true;
    }
    void clear_present_placement() override { ++m_record.placement_clears; }
    std::unique_ptr<::vitreo::graphics::BackendRenderPass> begin_render_pass(
        bool preserve, bool clear_depth, float depth_clear_value,
        const std::array<::vitreo::graphics::BackendTexture2D*,
                         ::vitreo::graphics::BACKEND_MAX_RENDER_TARGETS>&
            color_targets) override {
        return begin_render_pass_counted(preserve, clear_depth,
                                         depth_clear_value, color_targets,
                                         nullptr);
    }
    std::unique_ptr<::vitreo::graphics::BackendRenderPass> begin_render_pass_counted(
        bool, bool clear_depth, float,
        const std::array<::vitreo::graphics::BackendTexture2D*,
                         ::vitreo::graphics::BACKEND_MAX_RENDER_TARGETS>&
            color_targets,
        ::vitreo::graphics::GpuOcclusionCounter* counter) override {
        m_record.last_swapchain_color_target_count = 1;
        for (unsigned slot = 1; slot < color_targets.size(); ++slot) {
            if (color_targets[slot] != nullptr) {
                m_record.last_swapchain_color_target_count = slot + 1;
            }
        }
        if (clear_depth) {
            ++m_record.depth_clearing_passes;
        }
        return std::make_unique<TestBackendRenderPass>(
            m_record, m_desc.depth_stencil, counter);
    }
    bool resize(unsigned width, unsigned height,
                ::vitreo::graphics::PixelFormat format, unsigned count) override {
        m_desc.width = width;
        m_desc.height = height;
        m_desc.pixel_format = format;
        m_desc.buffer_count = count;
        return true;
    }
    bool readback_texture_rgba(::vitreo::graphics::BackendTexture2D* /*source*/,
                               std::vector<u8>& rgba) override {
        // Expose the last clear as a solid front-buffer image for
        // GetFrontBufferData contract tests.
        const usize bytes =
            static_cast<usize>(m_desc.width) * m_desc.height * 4u;
        rgba.assign(bytes, 0);
        const auto& c = m_record.last_clear;
        const u8 px[4] = {
            static_cast<u8>(std::lround(std::clamp(c[0], 0.0f, 1.0f) * 255.0f)),
            static_cast<u8>(std::lround(std::clamp(c[1], 0.0f, 1.0f) * 255.0f)),
            static_cast<u8>(std::lround(std::clamp(c[2], 0.0f, 1.0f) * 255.0f)),
            static_cast<u8>(std::lround(std::clamp(c[3], 0.0f, 1.0f) * 255.0f)),
        };
        for (usize i = 0; i < bytes; i += 4) {
            rgba[i + 0] = px[0];
            rgba[i + 1] = px[1];
            rgba[i + 2] = px[2];
            rgba[i + 3] = px[3];
        }
        return true;
    }

private:
    std::unique_ptr<TestBackendTexture> m_color;
    std::unique_ptr<TestBackendTexture> m_depth;
    ::vitreo::graphics::BackendSwapChainDesc m_desc;
    BackendRecord& m_record;
};

class TestGraphicsBackend final : public ::vitreo::graphics::GraphicsBackendDevice {
public:
    BackendRecord record;

    [[nodiscard]] bool available() const noexcept override { return true; }
    [[nodiscard]] bool supports_texture_sample_count(
        unsigned count) const override {
        return count == 1 || count == 2 || count == 4 || count == 8;
    }
    [[nodiscard]] std::string backend_device_name() const override {
        return "test-gpu";
    }
    [[nodiscard]] void* native_device() const noexcept override {
        return nullptr;
    }
    [[nodiscard]] void* native_command_queue() const noexcept override {
        return nullptr;
    }
    [[nodiscard]] std::unique_ptr<::vitreo::graphics::BackendBuffer>
    create_buffer(const ::vitreo::graphics::BackendBufferDesc& desc,
                  const void*) override {
        ++record.buffers_created;
        return std::make_unique<TestBackendBuffer>(desc, record);
    }
    [[nodiscard]] std::unique_ptr<::vitreo::graphics::BackendTexture2D>
    create_texture_2d(const ::vitreo::graphics::BackendTexture2DDesc& desc,
                      const void*, unsigned) override {
        record.last_texture_desc = desc;
        u64 shared_id = 0;
        if (desc.shareable) {
            shared_id = ++record.next_shared_id;
            record.shared_textures[shared_id] = desc;
        }
        return std::make_unique<TestBackendTexture>(desc, record, shared_id);
    }
    [[nodiscard]] bool supports_shared_texture(
        ::vitreo::graphics::PixelFormat) const noexcept override {
        return record.share_supported;
    }
    [[nodiscard]] SharedOpening open_shared_resource(u64 handle) override {
        SharedOpening opening;
        const auto found = record.shared_textures.find(handle);
        if (found == record.shared_textures.end()) return opening;
        opening.kind = SharedOpening::Kind::Texture2D;
        opening.metadata = found->second.shared_metadata;
        opening.texture_2d =
            std::make_unique<TestBackendTexture>(found->second, record, handle);
        return opening;
    }
    [[nodiscard]] std::unique_ptr<::vitreo::graphics::BackendTexture3D>
    create_texture_3d(const ::vitreo::graphics::BackendTexture3DDesc& desc,
                      const void*, unsigned, unsigned) override {
        ++record.texture_3d_creates;
        record.last_texture_3d_desc = desc;
        return std::make_unique<TestBackendTexture3D>(desc, record);
    }
    [[nodiscard]] std::unique_ptr<::vitreo::graphics::BackendPipeline>
    create_pipeline(const ::vitreo::graphics::BackendPipelineDesc& desc) override {
        if (record.fail_pipeline) return nullptr;
        ++record.pipelines_created;
        record.last_pipeline_desc = desc;
        return std::make_unique<TestBackendPipeline>(desc);
    }
    [[nodiscard]] std::unique_ptr<::vitreo::graphics::BackendComputePipeline>
    create_compute_pipeline(const ::vitreo::graphics::BackendComputePipelineDesc&) override {
        return nullptr;
    }
    [[nodiscard]] std::unique_ptr<::vitreo::graphics::BackendRenderPass>
    create_render_pass_standalone(const ::vitreo::graphics::BackendRenderPassDesc& desc) override {
        if (desc.color_targets[0] == nullptr) return nullptr;
        ++record.standalone_passes;
        record.last_standalone_had_depth = desc.depth_stencil_target != nullptr;
        record.last_standalone_depth_target = desc.depth_stencil_target;
        record.last_standalone_color_target = desc.color_targets[0];
        record.last_standalone_depth_format = desc.depth_stencil_target
            ? desc.depth_stencil_target->desc().pixel_format : ::vitreo::graphics::PixelFormat::Unknown;
        record.last_standalone_cleared_depth = desc.clear_depth;
        record.last_standalone_color_slice = desc.color_slices[0];
        return std::make_unique<TestBackendRenderPass>(
            record, desc.depth_stencil_target != nullptr,
            desc.occlusion_counter);
    }
    [[nodiscard]] std::shared_ptr<::vitreo::graphics::GpuTimestamp>
    record_timestamp() override {
        if (record.fail_timestamps) return nullptr;
        record.timestamp_clock_ns += 1000;
        return std::make_shared<TestGpuTimestamp>(record,
                                                  record.timestamp_clock_ns);
    }
    [[nodiscard]] std::shared_ptr<::vitreo::graphics::GpuOcclusionCounter>
    create_occlusion_counter() override {
        if (record.fail_occlusion) return nullptr;
        return std::make_shared<TestOcclusionCounter>();
    }
    [[nodiscard]] bool dispatch(const ::vitreo::graphics::BackendDispatchCall&) override {
        return false;
    }
    [[nodiscard]] bool copy_buffer(::vitreo::graphics::BackendBuffer*,
                                   const ::vitreo::graphics::BackendBuffer*) override {
        return false;
    }
    [[nodiscard]] bool copy_texture_2d(
        ::vitreo::graphics::BackendTexture2D*,
        const ::vitreo::graphics::BackendTexture2D*) override {
        return false;
    }
    [[nodiscard]] bool copy_texture_2d_region(
        ::vitreo::graphics::BackendTexture2D* dst, unsigned dst_x, unsigned dst_y,
        const ::vitreo::graphics::BackendTexture2D* src, unsigned src_x, unsigned src_y,
        unsigned width, unsigned height, unsigned dst_mip,
        unsigned dst_slice, unsigned src_mip,
        unsigned src_slice) override {
        if (dst == nullptr || src == nullptr || width == 0 || height == 0) {
            return false;
        }
        ++record.texture_region_copies;
        record.last_region_dst_x = dst_x;
        record.last_region_dst_y = dst_y;
        record.last_region_src_x = src_x;
        record.last_region_src_y = src_y;
        record.last_region_width = width;
        record.last_region_height = height;
        record.last_region_dst_slice = dst_slice;
        record.last_region_src_slice = src_slice;
        (void)dst_mip;
        (void)src_mip;
        return true;
    }
    [[nodiscard]] bool stretch_texture_2d_region(
        ::vitreo::graphics::BackendTexture2D* dst, unsigned dst_x, unsigned dst_y,
        unsigned dst_width, unsigned dst_height,
        const ::vitreo::graphics::BackendTexture2D* src, unsigned src_x, unsigned src_y,
        unsigned src_width, unsigned src_height,
        ::vitreo::graphics::BackendFilter filter, unsigned dst_slice,
        unsigned src_slice) override {
        if (dst == nullptr || src == nullptr || dst_width == 0 ||
            dst_height == 0 || src_width == 0 || src_height == 0) {
            return false;
        }
        ++record.texture_stretches;
        record.last_stretch_dst_x = dst_x;
        record.last_stretch_dst_y = dst_y;
        record.last_stretch_dst_width = dst_width;
        record.last_stretch_dst_height = dst_height;
        record.last_stretch_src_x = src_x;
        record.last_stretch_src_y = src_y;
        record.last_stretch_src_width = src_width;
        record.last_stretch_src_height = src_height;
        record.last_stretch_dst_slice = dst_slice;
        record.last_stretch_src_slice = src_slice;
        record.last_stretch_filter = filter;
        return true;
    }
    [[nodiscard]] bool generate_mips(
        ::vitreo::graphics::BackendTexture2D* texture) override {
        if (texture == nullptr || !texture->valid() ||
            texture->desc().mip_levels <= 1) {
            return false;
        }
        ++record.texture_2d_mip_generations;
        return true;
    }
    [[nodiscard]] bool generate_mips(
        ::vitreo::graphics::BackendTexture3D* texture) override {
        if (texture == nullptr || !texture->valid() ||
            texture->desc().mip_levels <= 1) {
            return false;
        }
        ++record.texture_3d_mip_generations;
        return true;
    }
    [[nodiscard]] std::unique_ptr<::vitreo::graphics::BackendSwapChain>
    create_swap_chain(const ::vitreo::graphics::BackendSwapChainDesc& desc) override {
        if (record.fail_swap_chain) return nullptr;
        ++record.swap_chains_created;
        record.last_swap_chain_desc = desc;
        return std::make_unique<TestBackendSwapChain>(desc, record);
    }
    [[nodiscard]] bool wants_early_submit() const override {
        return record.wants_early_submit;
    }
    void flush() override {
        ++record.flushes;
        if (record.recording_generation.load() != 0) {
            record.recording_generation.fetch_add(1);
        }
    }
    [[nodiscard]] u64 recording_generation() override {
        return record.recording_generation.load();
    }
    [[nodiscard]] bool generation_complete(u64 generation) override {
        return generation <= record.completed_generation.load();
    }
};

/// Reinterpret a float as the DWORD form D3D9 state getters report.
[[nodiscard]] inline u32 test_f32_bits(float value) {
    u32 bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

} // namespace vitreo::winapi::d3d9_test
