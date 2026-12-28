#pragma once

/// @file d3d9_test_backend_resources.hpp
/// @brief Recording backend resources (buffer, textures, pipeline) behind the
///        mock graphics backend the D3D9 frontend tests run against.

#include <vitreo/common.hpp>
#include <graphics/contracts/backend_device.hpp>
#include <graphics/contracts/backend_swap_chain.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <map>
#include <utility>
#include <vector>

namespace vitreo::winapi::d3d9_test {

/// What the frontend asked the shared backend to do. The point of most of
/// these tests is that a D3D9 call produced the real backend side effect, not
/// merely a success HRESULT.
struct BackendRecord {
    /// Shareable textures (BackendTexture2DDesc::shareable) by storage id:
    /// the creator's description, metadata included. open_shared_resource
    /// hands out a texture with the same description.
    std::map<u64, ::vitreo::graphics::BackendTexture2DDesc> shared_textures;
    /// BackendSwapChain::present_texture_placed calls (D3D9 windowed blits).
    /// Swap chains expose a colour target texture (off by default: the
    /// D3D9 transfer tests rely on swap chains without one).
    bool swap_chain_color_targets{false};
    u32 placed_presents{0};
    u32 placement_clears{0};
    ::vitreo::graphics::BackendSwapChain::PresentRegion last_present_region{};
    ::vitreo::graphics::BackendSwapChain::PresentPlacement last_present_placement{};
    const ::vitreo::graphics::BackendTexture2D* last_present_source{nullptr};
    const void* last_present_view{nullptr};
    u64 next_shared_id{0};
    bool share_supported{true};
    /// Queries: TestGpuTimestamp readiness, the clock behind it, how many
    /// samples each draw of a counted pass adds, refusals, counted passes.
    std::atomic<bool> timestamps_ready{true};
    u64 timestamp_clock_ns{0};
    u64 samples_per_draw{100};
    bool fail_timestamps{false};
    bool fail_occlusion{false};
    unsigned counted_passes{0};
    /// Submission generations. A counter reads as recorded into the one open
    /// when its last draw arrived; flush() submits it, and nothing completes
    /// past `completed_generation`. Untracked (0) unless a test sets them.
    std::atomic<u64> recording_generation{0};
    std::atomic<u64> completed_generation{0};
    unsigned flushes{0};
    bool wants_early_submit{false};
    unsigned swap_chains_created{0};
    unsigned presents{0};
    unsigned back_buffer_clears{0};
    unsigned texture_render_target_clears{0};
    unsigned texture_updates{0};
    unsigned buffers_created{0};
    unsigned buffer_updates{0};
    unsigned pipelines_created{0};
    unsigned render_passes_begun{0};
    unsigned render_passes_ended{0};
    /// Every depth/stencil clear, in order: of the whole subresource, or of a
    /// rectangle (x, y, width, height).
    struct DepthClear {
        const void* texture{nullptr};
        bool depth{false};
        bool stencil{false};
        float depth_value{0.0f};
        unsigned stencil_value{0};
        std::array<unsigned, 4> rect{};
    };
    std::vector<DepthClear> depth_clears;
    struct ColorFill {
        const void* texture{nullptr};
        std::vector<u8> texel;
        std::array<unsigned, 4> rect{};
    };
    std::vector<ColorFill> color_fills;
    /// Passes asked to clear depth as they begin.
    unsigned depth_clearing_passes{0};
    unsigned draws{0};
    unsigned standalone_passes{0};
    unsigned last_swapchain_color_target_count{0};
    bool last_standalone_had_depth{false};
    const void* last_standalone_depth_target{nullptr};
    const void* last_standalone_color_target{nullptr};
    const void* swap_chain_depth_target{nullptr};
    const void* swap_chain_color_target{nullptr};
    ::vitreo::graphics::PixelFormat last_standalone_depth_format{::vitreo::graphics::PixelFormat::Unknown};
    bool last_standalone_cleared_depth{false};
    unsigned last_standalone_color_slice{0};
    ::vitreo::graphics::BackendPipelineDesc last_pipeline_desc{};
    std::vector<::vitreo::graphics::BackendDrawCall> draw_calls;
    std::vector<const void*> draw_vertex_constant_pointers;
    std::vector<const void*> draw_fragment_constant_pointers;
    /// Copies of each draw's constants: the pointers in `draw_calls` are only
    /// valid during the draw, so anything asserted later must be kept here.
    std::vector<std::vector<u8>> draw_vertex_constants;
    std::vector<std::vector<u8>> draw_fragment_constants;
    /// The last draw's s8..s15, empty when it named none.
    ::vitreo::graphics::BackendUpperFragmentTextures last_upper_textures{};
    /// Set to make the next create_pipeline fail.
    bool fail_pipeline{false};
    std::array<float, 4> last_clear{};
    ::vitreo::graphics::BackendSwapChainDesc last_swap_chain_desc{};
    ::vitreo::graphics::BackendTexture2DDesc last_texture_desc{};
    ::vitreo::graphics::BackendTexture3DDesc last_texture_3d_desc{};
    std::vector<u8> last_buffer_update;
    usize last_buffer_update_offset{0};
    ::vitreo::graphics::BufferWrite last_buffer_update_mode{};
    /// Draws the command-stream worker has finished, and how many had when
    /// the last buffer update reached the backend. A draw waits
    /// draw_delay_ms first, standing in for a worker that is still
    /// recording when the API thread moves on.
    std::atomic<unsigned> draws_finished{0};
    unsigned draws_finished_at_buffer_update{0};
    std::atomic<unsigned> draw_delay_ms{0};
    std::vector<u8> last_texture_update;
    unsigned last_texture_update_level{0};
    unsigned last_texture_update_slice{0};
    std::vector<u8> last_texture_3d_update;
    unsigned last_texture_3d_update_level{0};
    unsigned last_texture_3d_update_row_pitch{0};
    unsigned last_texture_3d_update_slice_pitch{0};
    unsigned texture_3d_creates{0};
    unsigned texture_3d_updates{0};
    unsigned texture_3d_mip_generations{0};
    unsigned texture_2d_mip_generations{0};
    /// Set to make the next create_swap_chain fail.
    bool fail_swap_chain{false};
    unsigned texture_region_copies{0};
    unsigned last_region_dst_x{0};
    unsigned last_region_dst_y{0};
    unsigned last_region_src_x{0};
    unsigned last_region_src_y{0};
    unsigned last_region_width{0};
    unsigned last_region_height{0};
    unsigned last_region_src_slice{0};
    unsigned last_region_dst_slice{0};
    unsigned last_clear_slice{0};
    unsigned last_readback_slice{0};
    unsigned texture_stretches{0};
    unsigned last_stretch_dst_x{0};
    unsigned last_stretch_dst_y{0};
    unsigned last_stretch_dst_width{0};
    unsigned last_stretch_dst_height{0};
    unsigned last_stretch_src_x{0};
    unsigned last_stretch_src_y{0};
    unsigned last_stretch_src_width{0};
    unsigned last_stretch_src_height{0};
    unsigned last_stretch_src_slice{0};
    unsigned last_stretch_dst_slice{0};
    ::vitreo::graphics::BackendFilter last_stretch_filter{
        ::vitreo::graphics::BackendFilter::Nearest};
};

class TestBackendBuffer final : public ::vitreo::graphics::BackendBuffer {
public:
    TestBackendBuffer(::vitreo::graphics::BackendBufferDesc desc, BackendRecord& record)
        : m_desc(desc), m_record(record) {}
    bool valid() const noexcept override { return true; }
    const ::vitreo::graphics::BackendBufferDesc& desc() const noexcept override {
        return m_desc;
    }
    bool update(usize offset, const void* data, usize length,
                ::vitreo::graphics::BufferWrite mode) override {
        if (offset + length > m_desc.byte_width) return false;
        ++m_record.buffer_updates;
        m_record.last_buffer_update_offset = offset;
        m_record.last_buffer_update_mode = mode;
        m_record.draws_finished_at_buffer_update =
            m_record.draws_finished.load();
        const auto* bytes = static_cast<const u8*>(data);
        m_record.last_buffer_update.assign(bytes, bytes + length);
        if (m_contents.empty()) m_contents.resize(m_desc.byte_width);
        std::copy(bytes, bytes + length,
                  m_contents.begin() + static_cast<std::ptrdiff_t>(offset));
        return true;
    }
    /// What the updates so far left in the buffer (empty: none yet).
    const std::vector<u8>& contents() const noexcept { return m_contents; }

private:
    std::vector<u8> m_contents;
    ::vitreo::graphics::BackendBufferDesc m_desc;
    BackendRecord& m_record;
};

class TestBackendTexture final : public ::vitreo::graphics::BackendTexture2D {
public:
    TestBackendTexture(::vitreo::graphics::BackendTexture2DDesc desc,
                       BackendRecord& record, u64 shared_id = 0)
        : m_desc(desc), m_record(record), m_shared_id(shared_id) {}
    u64 shared_handle() const noexcept override { return m_shared_id; }
    const std::vector<u8>& shared_metadata() const noexcept override {
        return m_desc.shared_metadata;
    }
    bool valid() const noexcept override { return true; }
    const ::vitreo::graphics::BackendTexture2DDesc& desc() const noexcept override {
        return m_desc;
    }
    bool clear_render_target(const std::array<float, 4>& color) override {
        if (!m_desc.render_target) return false;
        ++m_record.texture_render_target_clears;
        m_record.last_clear_slice = 0;
        m_record.last_clear = color;
        m_clear = color;
        m_has_clear = true;
        m_pixels.clear();
        return true;
    }
    bool clear_render_target_level(const std::array<float, 4>& color,
                                   unsigned mip_level,
                                   unsigned first_array_slice,
                                   unsigned array_size) override {
        if (!m_desc.render_target || mip_level != 0 || array_size != 1) {
            return false;
        }
        if (first_array_slice >= m_desc.array_size) return false;
        ++m_record.texture_render_target_clears;
        m_record.last_clear_slice = first_array_slice;
        m_record.last_clear = color;
        m_clear = color;
        m_has_clear = true;
        m_pixels.clear();
        return true;
    }
    bool clear_depth_stencil(float depth, u8 stencil) override {
        return clear_depth_stencil_aspects(depth, stencil, true, true, 0, 0, 1);
    }
    bool clear_depth_stencil_aspects(float depth, u8 stencil, bool clear_depth,
                                     bool clear_stencil, unsigned, unsigned,
                                     unsigned) override {
        if (!m_desc.depth_stencil) return false;
        m_record.depth_clears.push_back(
            {this, clear_depth, clear_stencil, depth, stencil, {}});
        return true;
    }
    bool fill_depth_stencil(bool stencil_plane, float depth, u8 stencil, unsigned,
                            unsigned, unsigned, unsigned x, unsigned y, unsigned width,
                            unsigned height) override {
        if (!m_desc.depth_stencil) return false;
        m_record.depth_clears.push_back({this, !stencil_plane, stencil_plane, depth,
                                         stencil, {x, y, width, height}});
        return true;
    }
    bool fill_texels(const void* texel, unsigned texel_bytes, unsigned, unsigned, unsigned,
                     unsigned x, unsigned y, unsigned width, unsigned height) override {
        const auto* bytes = static_cast<const u8*>(texel);
        m_record.color_fills.push_back(
            {this, std::vector<u8>(bytes, bytes + texel_bytes), {x, y, width, height}});
        return true;
    }
    bool update(unsigned mip_level, const void* data,
                unsigned row_pitch) override {
        if (data == nullptr) return false;
        ++m_record.texture_updates;
        m_record.last_texture_update_level = mip_level;
        m_record.last_texture_update_slice = 0;
        unsigned level_height = m_desc.height >> mip_level;
        if (level_height == 0) level_height = 1;
        if (::vitreo::graphics::format_table(m_desc.pixel_format).is_compressed)
            level_height = (level_height + 3u) / 4u;
        const auto* bytes = static_cast<const u8*>(data);
        m_record.last_texture_update.assign(
            bytes, bytes + static_cast<usize>(row_pitch) * level_height);
        // Retain level-0 BGRA for GetRenderTargetData contract tests.
        if (mip_level == 0 &&
            m_desc.pixel_format == ::vitreo::graphics::PixelFormat::BGRA8Unorm) {
            m_pixels.assign(bytes,
                            bytes + static_cast<usize>(row_pitch) * level_height);
            m_row_pitch = row_pitch;
            m_has_clear = false;
        }
        return true;
    }
    bool update_slice(unsigned mip_level, unsigned slice, const void* data,
                      unsigned row_pitch) override {
        if (data == nullptr || slice >= m_desc.array_size) return false;
        if (!update(mip_level, data, row_pitch)) return false;
        m_record.last_texture_update_slice = slice;
        return true;
    }
    bool readback(unsigned mip_level, void* data,
                  unsigned row_pitch) override {
        if (data == nullptr || mip_level != 0) return false;
        if (m_desc.pixel_format != ::vitreo::graphics::PixelFormat::BGRA8Unorm) {
            // Every other format reads back the bytes 1, 2, 3 ...
            const usize row = static_cast<usize>(m_desc.width) *
                              ::vitreo::graphics::format_table(m_desc.pixel_format).bytes_per_pixel;
            if (row == 0 || row_pitch < row) return false;
            for (usize i = 0; i < row * m_desc.height; ++i) {
                static_cast<u8*>(data)[i / row * row_pitch + i % row] = static_cast<u8>(i + 1);
            }
            return true;
        }
        if (row_pitch < m_desc.width * 4u) return false;
        auto* out = static_cast<u8*>(data);
        if (m_has_clear) {
            const u8 px[4] = {
                static_cast<u8>(std::lround(
                    std::clamp(m_clear[2], 0.0f, 1.0f) * 255.0f)),
                static_cast<u8>(std::lround(
                    std::clamp(m_clear[1], 0.0f, 1.0f) * 255.0f)),
                static_cast<u8>(std::lround(
                    std::clamp(m_clear[0], 0.0f, 1.0f) * 255.0f)),
                static_cast<u8>(std::lround(
                    std::clamp(m_clear[3], 0.0f, 1.0f) * 255.0f)),
            };
            for (unsigned y = 0; y < m_desc.height; ++y) {
                u8* row = out + static_cast<usize>(y) * row_pitch;
                for (unsigned x = 0; x < m_desc.width; ++x) {
                    std::memcpy(row + static_cast<usize>(x) * 4u, px, 4);
                }
            }
            return true;
        }
        if (m_pixels.empty() || m_row_pitch == 0) return false;
        for (unsigned y = 0; y < m_desc.height; ++y) {
            const u8* src =
                m_pixels.data() + static_cast<usize>(y) * m_row_pitch;
            u8* dst = out + static_cast<usize>(y) * row_pitch;
            std::memcpy(dst, src, static_cast<usize>(m_desc.width) * 4u);
        }
        return true;
    }
    bool readback_slice(unsigned mip_level, unsigned slice, void* data,
                        unsigned row_pitch) override {
        m_record.last_readback_slice = slice;
        return readback(mip_level, data, row_pitch);
    }

private:
    ::vitreo::graphics::BackendTexture2DDesc m_desc;
    BackendRecord& m_record;
    std::array<float, 4> m_clear{};
    bool m_has_clear{false};
    std::vector<u8> m_pixels;
    unsigned m_row_pitch{0};
    u64 m_shared_id{0};
};

class TestBackendTexture3D final : public ::vitreo::graphics::BackendTexture3D {
public:
    TestBackendTexture3D(::vitreo::graphics::BackendTexture3DDesc desc,
                         BackendRecord& record)
        : m_desc(desc), m_record(record) {}
    bool valid() const noexcept override { return true; }
    const ::vitreo::graphics::BackendTexture3DDesc& desc() const noexcept override {
        return m_desc;
    }
    bool update(unsigned mip_level, const void* data, unsigned row_pitch,
                unsigned slice_pitch) override {
        if (data == nullptr) return false;
        ++m_record.texture_3d_updates;
        m_record.last_texture_3d_update_level = mip_level;
        m_record.last_texture_3d_update_row_pitch = row_pitch;
        m_record.last_texture_3d_update_slice_pitch = slice_pitch;
        unsigned level_height = m_desc.height >> mip_level;
        unsigned level_depth = m_desc.depth >> mip_level;
        if (level_height == 0) level_height = 1;
        if (level_depth == 0) level_depth = 1;
        const auto* bytes = static_cast<const u8*>(data);
        m_record.last_texture_3d_update.assign(
            bytes,
            bytes + static_cast<usize>(slice_pitch) * level_depth);
        return true;
    }

private:
    ::vitreo::graphics::BackendTexture3DDesc m_desc;
    BackendRecord& m_record;
};

class TestBackendPipeline final : public ::vitreo::graphics::BackendPipeline {
public:
    explicit TestBackendPipeline(::vitreo::graphics::BackendPipelineDesc desc)
        : m_desc(std::move(desc)) {}
    bool valid() const noexcept override { return true; }
    const ::vitreo::graphics::BackendPipelineDesc& desc() const noexcept {
        return m_desc;
    }

private:
    ::vitreo::graphics::BackendPipelineDesc m_desc;
};

} // namespace vitreo::winapi::d3d9_test
