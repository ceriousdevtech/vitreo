// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
#include "d2d1.hpp"
#include "d2d1_capabilities_contract.inc"
#include "d2d1_compatible_contract.inc"
#include "graphics/common/hardware_solid_surface.hpp"
#include "graphics/contracts/backend_texture_2d.hpp"
#include "winapi/system/ntdll/object/handle.hpp"
#include <algorithm>
#include <cmath>
namespace vitreo::winapi::inline d2d1 {
/// Log a missing case once per method and reason.
void unsupported(const char *method, const char *reason);
struct D2DManager::GeometryState {
 struct Command {usize method;u32 flags;std::vector<u8> bytes;};
 bool opened{},closed{},figure{};u32 error{d2d1_contract::S_OK},fill{d2d1_contract::D2D1_FILL_MODE_ALTERNATE},flags{},figures{},segments{};bool closed_edge{};
 std::vector<Command> commands;
 void latch(u32 hr){if(error==d2d1_contract::S_OK)error=hr;}
};
struct D2DManager::Bitmap {
  bool gpu{};  // the pixels are in `texture`, not in `bytes`
  u32 width{}, height{}, format{}, alpha{};
  float dpi_x{96}, dpi_y{96};
  std::vector<u8> bytes;
  std::unique_ptr<::vitreo::graphics::BackendTexture2D> texture;
};
// Pixel area of the unit square at (x, y) inside a rectangle.
inline float pixel_area(const std::array<float, 4> &r, i32 x, i32 y) {
  return std::max(0.f, std::min(x + 1.f, r[2]) - std::max(float(x), r[0])) *
         std::max(0.f, std::min(y + 1.f, r[3]) - std::max(float(y), r[1]));
}
// Aliased edges take the pixels whose centers they contain: left and top
// inclusive, right and bottom exclusive.
inline std::array<float, 4> aliased_edges(std::array<float, 4> r) {
  for (float &edge : r)
    edge = std::ceil(edge - .5f);
  return r;
}
inline bool whole_edges(const std::array<float, 4> &r) {
  return std::all_of(r.begin(), r.end(),
                     [](float edge) { return edge == std::floor(edge); });
}
struct D2DManager::Target {
  // Targets of one family (a DC target and the compatible targets made from
  // it) share brushes.
  std::shared_ptr<const int> family{std::make_shared<const int>(0)};
  // A compatible target draws into this bitmap instead of a DC. The guest's
  // ID2D1Bitmap for it, once asked for, holds one reference of the target.
  std::shared_ptr<Bitmap> backing;
  GuestAddr backing_object{0};
  Handle dc{0};
  std::array<i32, 4> rectangle{};
  u32 width{0}, height{0};
  u32 alpha{0}, usage{0};
  float dpi_x{0}, dpi_y{0};
  u32 antialias{0}, text_antialias{0};
  GuestAddr text_rendering_params{0};  // held IDWriteRenderingParams reference
  std::array<float, 6> transform{1, 0, 0, 1, 0, 0};
  std::unique_ptr<float[]> pixels;
  // Destroy GPU helper/completion barrier before releasing sampled textures.
  std::vector<std::shared_ptr<Bitmap>> pending_bitmaps;
  std::unique_ptr<::vitreo::graphics::HardwareSolidSurface> gpu;
  struct Clip {
    std::array<i32, 4> box{};
    // An antialiased clip with fractional edges: drawing covers `box` whole,
    // and popping returns the pixels outside `edges` to what they were.
    bool smooth{false};
    std::array<float, 4> edges{};
    std::vector<float> before;
    std::unique_ptr<::vitreo::graphics::BackendTexture2D> before_texture;
  };
  std::vector<Clip> clips;
  bool drawing{false}, dirty{false};
  u32 error{d2d1_contract::S_OK};
  u64 tag1{0}, tag2{0}, error_tag1{0}, error_tag2{0};
  bool ready() const { return dc || backing; }
  std::array<i32, 4> clip_box() const {
    if (!clips.empty())
      return clips.back().box;
    return {0, 0, static_cast<i32>(width), static_cast<i32>(height)};
  }
  // Pixel box of device edges inside the current clip.
  std::array<i32, 4> clipped(const std::array<float, 4> &edges) const {
    const auto outer = clip_box();
    std::array<i32, 4> box{};
    for (usize i = 0; i < 4; ++i)
      box[i] = static_cast<i32>(std::clamp(edges[i], float(outer[i % 2]), float(std::max(outer[i % 2], outer[i % 2 + 2]))));
    return box;
  }
  // A rectangle in device pixels, under a transform without rotation.
  std::array<float, 4> device_rectangle(const std::array<float, 4> &r) const {
    std::array<float, 4> device{};
    for (usize i = 0; i < 4; ++i)
      device[i] = i % 2 ? (r[i] * transform[3] + transform[5]) * dpi_y / d2d1_contract::dip_screen_dpi
                        : (r[i] * transform[0] + transform[4]) * dpi_x / d2d1_contract::dip_screen_dpi;
    if (device[0] > device[2])
      std::swap(device[0], device[2]);
    if (device[1] > device[3])
      std::swap(device[1], device[3]);
    return device;
  }
  void latch(u32 value) {
    if (error == d2d1_contract::S_OK) {
      error = value;
      error_tag1 = tag1;
      error_tag2 = tag2;
    }
  }
};
} // namespace vitreo::winapi::d2d1
