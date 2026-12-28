// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
#include <array>
#include <memory>
#include <span>
#include <vitreo/common.hpp>
namespace vitreo::graphics {
class GraphicsBackendDevice;
class BackendPipeline;
class BackendTexture2D;
struct BackendDrawCall;
// A backend-owned GPU texture with actual solid-color rasterization. Inputs
// are geometry/uniforms, never a CPU-rendered image. Readback is a completion
// barrier, for frontends that must publish into CPU-addressable DC storage.
class HardwareSolidSurface {
public:
  static std::unique_ptr<HardwareSolidSurface> create(GraphicsBackendDevice &);
  // Another, still empty surface of the same device and pipelines.
  std::unique_ptr<HardwareSolidSurface> sibling() const;
  ~HardwareSolidSurface();
  HardwareSolidSurface(const HardwareSolidSurface &) = delete;
  HardwareSolidSurface &operator=(const HardwareSolidSurface &) = delete;
  // dc_storage: also hold CPU pixels for interop_buffer() and readback().
  bool resize(u32 width, u32 height, bool dc_storage = true);
  // `source` is in texels. A fractional rectangle covers its edge pixels by
  // area; an aliased one covers the pixels whose centers it contains.
  bool draw_bitmap(const BackendTexture2D &,
                   const std::array<float, 4> &rectangle,
                   const std::array<float, 4> &source, float opacity,
                   bool ignore_alpha, bool linear,
                   const std::array<i32, 4> &scissor, bool antialias = true);
  bool draw(const std::array<float, 4> &rectangle,
            const std::array<float, 4> &premultiplied_color, bool blend,
            const std::array<i32, 4> &scissor);
  // Source-over fill of `outer` minus `inner`, by covered pixel area.
  bool draw_area(const std::array<float, 4> &outer,
                 const std::array<float, 4> &inner,
                 const std::array<float, 4> &premultiplied_color,
                 const std::array<i32, 4> &scissor);
  // A copy of the pixels in `box`, and the reverse of an antialiased clip:
  // the pixels outside `edges` return to that copy, by covered pixel area.
  std::unique_ptr<BackendTexture2D> copy_box(const std::array<i32, 4> &box);
  bool restore_outside(const BackendTexture2D &before,
                       const std::array<float, 4> &edges,
                       const std::array<i32, 4> &box);
  // Whole-surface copies, in order with the drawing around them.
  bool load(const BackendTexture2D &);
  bool store(BackendTexture2D &) const;
  // The surface's own texture, for region copies out of it.
  const BackendTexture2D *texture() const noexcept { return m_texture.get(); }
  bool draw_edges(std::span<const std::array<float,4>> edges,
                  const std::array<float,4>& premultiplied_color,
                  bool alternate,bool antialias,const std::array<i32,4>& scissor);
  // Raw existing-DC data initializes a new drawing batch. This is interop
  // destination storage, not a CPU-rendered primitive image.
  std::span<u8> interop_buffer() noexcept;
  bool upload_dc_pixels();
  bool readback(std::span<u8> bgra);
  bool readback(std::span<const u8> &completed_pixels);

private:
  struct Pipelines {
    std::unique_ptr<BackendPipeline> copy, blend, bitmap, path, area, restore;
  };
  HardwareSolidSurface(GraphicsBackendDevice &,
                       std::shared_ptr<const Pipelines>);
  // Draw one rectangle's six vertices over the kept contents.
  bool render(BackendDrawCall &, const std::array<i32, 4> &clip);
  GraphicsBackendDevice &m_device;
  std::shared_ptr<const Pipelines> m_pipelines;
  std::unique_ptr<BackendTexture2D> m_texture;
  u32 m_width{0}, m_height{0};
  bool m_pending{false};
  std::unique_ptr<u8[]> m_readback;
  usize m_readback_size{0};
};
} // namespace vitreo::graphics
