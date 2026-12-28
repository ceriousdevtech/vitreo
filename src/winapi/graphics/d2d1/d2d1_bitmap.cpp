// SPDX-License-Identifier: LGPL-2.1-only
#include "core/memory/guest_memory.hpp"
#include "d2d1_capabilities_contract.inc"
#include "d2d1_internal.hpp"
#include "graphics/contracts/backend_device.hpp"
#include "winapi/core/marshaler.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <unordered_set>
namespace vitreo::winapi::inline d2d1 {
using namespace d2d1_contract;
namespace {
struct Scratch {
  GuestMemory &memory;
  GuestAddr address{};
  usize size{};
  Scratch(GuestMemory &memory, usize bytes)
      : memory(memory),
        size((bytes + GUEST_PAGE_SIZE - 1) & ~(GUEST_PAGE_SIZE - 1)) {
    address =
        memory.map_first_fit(0x62000000, size, MemoryProtection::ReadWrite);
  }
  ~Scratch() {
    if (address)
      (void)memory.unmap_region(address, size);
  }
};
struct ScopeExit {
  std::function<void()> action;
  ~ScopeExit() { action(); }
};
std::unique_ptr<::vitreo::graphics::BackendTexture2D>
upload(::vitreo::graphics::GraphicsBackendDevice &backend, u32 width, u32 height,
       u32 format, const std::vector<u8> &pixels) {
  ::vitreo::graphics::BackendTexture2DDesc desc{};
  desc.width = width;
  desc.height = height;
  desc.shader_resource = true;
  desc.pixel_format = format == DXGI_FORMAT_B8G8R8A8_UNORM
                          ? ::vitreo::graphics::PixelFormat::BGRA8Unorm
                          : ::vitreo::graphics::PixelFormat::RGBA8Unorm;
  auto texture = backend.create_texture_2d(desc, pixels.data(), width * 4);
  return texture && texture->valid() ? std::move(texture) : nullptr;
}
} // namespace
std::shared_ptr<D2DManager::Bitmap>
D2DManager::make_bitmap(bool gpu, u32 width, u32 height, u32 format, u32 alpha,
                        float dpi_x, float dpi_y, std::vector<u8> pixels) {
  auto bitmap = std::make_shared<Bitmap>();
  bitmap->gpu = gpu;
  bitmap->width = width;
  bitmap->height = height;
  bitmap->format = format;
  bitmap->alpha = alpha;
  bitmap->dpi_x = dpi_x;
  bitmap->dpi_y = dpi_y;
  if (!gpu) {
    bitmap->bytes = std::move(pixels);
  } else if (!pixels.empty()) {
    bitmap->texture = upload(*m_backend, width, height, format, pixels);
    if (!bitmap->texture)
      return nullptr;
  }
  return bitmap;
}
GuestAddr D2DManager::allocate_bitmap(GuestAddr factory,
                                      std::shared_ptr<Bitmap> bitmap) {
  const auto base = m_memory.map_first_fit(0x60000000, GUEST_PAGE_SIZE,
                                           MemoryProtection::ReadWrite);
  if (!base)
    return 0;
  const usize width = m_is_64bit ? 8 : 4;
  auto put = [&](GuestAddr at, GuestAddr value) {
    return m_is_64bit ? m_memory.write_u64(at, value).is_ok()
                      : m_memory.write_u32(at, static_cast<u32>(value)).is_ok();
  };
  bool ok = put(base, base + width);
  for (usize i = 0; ok && i < m_bitmap_methods.size(); ++i)
    ok = put(base + width + i * width, m_bitmap_methods[i]);
  if (!ok) {
    (void)m_memory.unmap_region(base, GUEST_PAGE_SIZE);
    return 0;
  }
  Resource resource;
  resource.factory = factory;
  resource.bitmap = std::move(bitmap);
  m_resources.emplace(base, std::move(resource));
  ++m_factories.at(factory).references;
  return base;
}
void D2DManager::create_bitmap_from_wic(Marshaler &m, GuestAddr self) {
  const GuestAddr source = m.arg(1), properties = m.arg(2), out = m.arg(3);
  // Native Windows faults on null source/output before initializing output.
  u64 source_table = 0;
  if (m_memory
          .read_bytes(source, reinterpret_cast<Byte *>(&source_table),
                      m_is_64bit ? 8 : 4)
          .is_err()) {
    (void)m.raise_access_violation(false, source);
    return;
  }
  if (!write_pointer(m, out, 0))
    return;
  u32 format = DXGI_FORMAT_UNKNOWN, alpha = D2D1_ALPHA_MODE_UNKNOWN;
  float dx = 0, dy = 0;
  if (properties) {
    std::array<u8, bitmap_layout_properties> data{};
    if (!read_data(m, properties, data.data(), data.size()))
      return;
    std::memcpy(&format, data.data() + bitmap_layout_format, 4);
    std::memcpy(&alpha, data.data() + bitmap_layout_alpha, 4);
    std::memcpy(&dx, data.data() + bitmap_layout_dpiX, 4);
    std::memcpy(&dy, data.data() + bitmap_layout_dpiY, 4);
  }
  if (dx == 0 && dy == 0)
    dx = dy = dip_screen_dpi;
  if (!(dx > 0) || !(dy > 0)) {
    m.set_return(E_INVALIDARG);
    return;
  }
  std::shared_ptr<Target> target;
  GuestAddr factory = 0;
  GuestInterfaceCall callback;
  {
    std::lock_guard lock(m_mutex);
    auto it = m_resources.find(self);
    if (it == m_resources.end() || it->second.brush || it->second.bitmap) {
      (void)m.raise_access_violation(false, self);
      return;
    }
    target = it->second.target;
    factory = it->second.factory;
    callback = m_guest_interface_call;
    ++m_factories.at(factory).references;
  }
  ScopeExit pin{[&] {
    std::lock_guard lock(m_mutex);
    release_factory(factory);
  }};
  if (!callback) {
    unsupported("ID2D1RenderTarget::CreateBitmapFromWicBitmap",
                       "guest WIC interface bridge unavailable");
    m.set_return(E_NOTIMPL);
    return;
  }
  Scratch scratch(m_memory, 64);
  if (!scratch.address) {
    m.set_return(E_OUTOFMEMORY);
    return;
  }
  const auto base = scratch.address;
  const auto call = [&](u32 slot, std::initializer_list<u64> arguments) {
    return callback(m, source, slot, arguments.begin(), arguments.size());
  };
  u32 hr = call(wic_GetPixelFormat, {source, base});
  if (static_cast<i32>(hr) < 0) {
    m.set_return(hr);
    return;
  }
  std::array<u8, 16> guid{};
  if (!read_data(m, base, guid.data(), guid.size()))
    return;
  if (guid == GUID_WICPixelFormat8bppAlpha) {
    unsupported("ID2D1RenderTarget::CreateBitmapFromWicBitmap",
                       "A8 bitmap storage and sampling");
    m.set_return(E_NOTIMPL);
    return;
  }
  u32 source_format = 0, source_alpha = 0;
  if (guid == GUID_WICPixelFormat32bppPBGRA ||
      guid == GUID_WICPixelFormat32bppBGRA ||
      guid == GUID_WICPixelFormat32bppBGR) {
    source_format = DXGI_FORMAT_B8G8R8A8_UNORM;
    source_alpha =
        guid == GUID_WICPixelFormat32bppPBGRA ? D2D1_ALPHA_MODE_PREMULTIPLIED
        : guid == GUID_WICPixelFormat32bppBGR ? D2D1_ALPHA_MODE_IGNORE
                                              : D2D1_ALPHA_MODE_STRAIGHT;
  }
  if (guid == GUID_WICPixelFormat32bppPRGBA ||
      guid == GUID_WICPixelFormat32bppRGBA ||
      guid == GUID_WICPixelFormat32bppRGB) {
    source_format = DXGI_FORMAT_R8G8B8A8_UNORM;
    source_alpha =
        guid == GUID_WICPixelFormat32bppPRGBA ? D2D1_ALPHA_MODE_PREMULTIPLIED
        : guid == GUID_WICPixelFormat32bppRGB ? D2D1_ALPHA_MODE_IGNORE
                                              : D2D1_ALPHA_MODE_STRAIGHT;
  }
  if (!source_format) {
    m.set_return(WINCODEC_ERR_UNSUPPORTEDPIXELFORMAT);
    return;
  }
  if (alpha == D2D1_ALPHA_MODE_UNKNOWN)
    alpha = source_alpha;
  // Native WIC alpha compatibility precedes DXGI matching; unknown alpha
  // values are rejected after matching. No format/alpha conversion occurs.
  if (alpha == D2D1_ALPHA_MODE_STRAIGHT ||
      (alpha == D2D1_ALPHA_MODE_PREMULTIPLIED &&
       source_alpha == D2D1_ALPHA_MODE_IGNORE)) {
    m.set_return(WINCODEC_ERR_UNSUPPORTEDPIXELFORMAT);
    return;
  }
  if (format == DXGI_FORMAT_UNKNOWN)
    format = source_format;
  if (format != source_format) {
    m.set_return(E_INVALIDARG);
    return;
  }
  if (alpha != D2D1_ALPHA_MODE_PREMULTIPLIED &&
      alpha != D2D1_ALPHA_MODE_IGNORE) {
    m.set_return(WINCODEC_ERR_UNSUPPORTEDPIXELFORMAT);
    return;
  }
  hr = call(wic_GetSize, {source, base + 16, base + 20});
  if (static_cast<i32>(hr) < 0) {
    m.set_return(hr);
    return;
  }
  auto width = m_memory.read_u32(base + 16),
       height = m_memory.read_u32(base + 20);
  if (width.is_err() || height.is_err()) {
    m.set_return(E_POINTER);
    return;
  }
  const u64 bytes = u64(width.value()) * height.value() * 4;
  if (width.value() > std::numeric_limits<u32>::max() / 4 ||
      bytes > std::numeric_limits<u32>::max() - 64) {
    unsupported("ID2D1RenderTarget::CreateBitmapFromWicBitmap",
                       "oversized bitmap transport");
    m.set_return(E_NOTIMPL);
    return;
  }
  Scratch pixels(m_memory, static_cast<usize>(bytes) + 64);
  if (!pixels.address) {
    m.set_return(E_OUTOFMEMORY);
    return;
  }
  const std::array<i32, 4> rectangle{0, 0, static_cast<i32>(width.value()),
                                     static_cast<i32>(height.value())};
  if (!write_data(m, pixels.address, rectangle.data(), bitmap_layout_wicrect))
    return;
  hr = call(wic_CopyPixels, {source, pixels.address, width.value() * 4, bytes,
                             pixels.address + 64});
  if (static_cast<i32>(hr) < 0) {
    m.set_return(hr);
    return;
  }
  if (!width.value()) {
    m.set_return(E_INVALIDARG);
    return;
  }
  std::vector<u8> copied(static_cast<usize>(bytes));
  if (bytes && !read_data(m, pixels.address + 64, copied.data(), copied.size()))
    return;
  const auto bitmap = make_bitmap(bool(target->gpu), width.value(), height.value(),
                                  format, alpha, dx, dy, std::move(copied));
  if (!bitmap) {
    unsupported("ID2D1RenderTarget::CreateBitmapFromWicBitmap",
                "backend texture allocation/format failure detail unavailable");
    m.set_return(E_NOTIMPL);
    return;
  }
  {
    std::lock_guard lock(m_mutex);
    auto current = m_resources.find(self);
    if (current == m_resources.end() || current->second.target != target) {
      unsupported("ID2D1RenderTarget::CreateBitmapFromWicBitmap",
                         "target released during guest callback");
      m.set_return(E_NOTIMPL);
      return;
    }
    const auto object = allocate_bitmap(factory, bitmap);
    if (!object) {
      m.set_return(E_OUTOFMEMORY);
      return;
    }
    if (!write_pointer(m, out, object)) {
      (void)release_resource(object);
      return;
    }
  }
  m.set_return(S_OK);
}
void D2DManager::draw_bitmap(Marshaler &m, Resource &resource) {
  auto &t = *resource.target;
  if (!t.drawing) {
    t.latch(D2DERR_WRONG_STATE);
    return;
  }
  auto it = m_resources.find(m.arg(1));
  if (it == m_resources.end() || !it->second.bitmap) {
    (void)m.raise_access_violation(false, m.arg(1));
    return;
  }
  if (it->second.factory != resource.factory) {
    t.latch(D2DERR_WRONG_FACTORY);
    return;
  }
  if (it->second.bitmap->gpu != bool(t.gpu)) {
    t.latch(D2DERR_WRONG_RESOURCE_DOMAIN);
    return;
  }
  auto bitmap = it->second.bitmap;
  const auto fail = [&](const char *reason) {
    unsupported("ID2D1RenderTarget::DrawBitmap", reason);
    t.latch(E_NOTIMPL);
  };
  const float opacity = m.arg_f32(3);
  const u32 interpolation = static_cast<u32>(m.arg(4));
  if (!std::isfinite(opacity) || opacity < 0 || opacity > 1) {
    fail("nonfinite/out-of-range opacity");
    return;
  }
  if (interpolation != D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR &&
      interpolation != D2D1_BITMAP_INTERPOLATION_MODE_LINEAR) {
    fail("unknown bitmap interpolation mode");
    return;
  }
  std::array<float, 4> source{0, 0,
                              bitmap->width * dip_screen_dpi / bitmap->dpi_x,
                              bitmap->height * dip_screen_dpi / bitmap->dpi_y};
  if (m.arg(5) && !read_data(m, m.arg(5), source.data(), sizeof(source)))
    return;
  std::array<float, 4> destination{0, 0, source[2] - source[0],
                                   source[3] - source[1]};
  if (m.arg(2) &&
      !read_data(m, m.arg(2), destination.data(), sizeof(destination)))
    return;
  for (float value : source)
    if (!std::isfinite(value)) {
      fail("nonfinite source rectangle");
      return;
    }
  for (float value : destination)
    if (!std::isfinite(value)) {
      fail("nonfinite destination rectangle");
      return;
    }
  if (source[2] <= source[0] || source[3] <= source[1] ||
      destination[2] <= destination[0] || destination[3] <= destination[1] ||
      opacity == 0)
    return;
  for (float value : t.transform)
    if (!std::isfinite(value)) {
      fail("nonfinite transform");
      return;
    }
  if (t.transform[1] != 0 || t.transform[2] != 0 || t.transform[0] <= 0 ||
      t.transform[3] <= 0) {
    fail("rotated/sheared/reflected bitmap transform");
    return;
  }
  source = {source[0] * bitmap->dpi_x / dip_screen_dpi,
            source[1] * bitmap->dpi_y / dip_screen_dpi,
            source[2] * bitmap->dpi_x / dip_screen_dpi,
            source[3] * bitmap->dpi_y / dip_screen_dpi};
  if (source[0] < 0 || source[1] < 0 || source[2] > bitmap->width ||
      source[3] > bitmap->height) {
    fail("source rectangle outside bitmap");
    return;
  }
  destination = t.device_rectangle(destination);
  for (float value : destination)
    if (!std::isfinite(value)) {
      fail("destination beyond the device range");
      return;
    }
  if (!t.width || !t.height || !bitmap->width || !bitmap->height)
    return;
  const bool antialias = t.antialias != D2D1_ANTIALIAS_MODE_ALIASED;
  if (t.gpu) {
    if (!bitmap->texture) {
      fail("hardware bitmap texture unavailable");
      return;
    }
    t.pending_bitmaps.push_back(bitmap);
    if (!t.gpu->draw_bitmap(
            *bitmap->texture, destination, source, opacity,
            bitmap->alpha == D2D1_ALPHA_MODE_IGNORE,
            interpolation == D2D1_BITMAP_INTERPOLATION_MODE_LINEAR,
            t.clip_box(), antialias)) {
      t.latch(D2DERR_RECREATE_TARGET);
      return;
    }
    t.dirty = true;
    return;
  }
  const auto pixel = [&](i32 x, i32 y) {
    x = std::clamp<i32>(x, 0, bitmap->width - 1);
    y = std::clamp<i32>(y, 0, bitmap->height - 1);
    const auto *p = bitmap->bytes.data() + (usize(y) * bitmap->width + x) * 4;
    return std::array<float, 4>{
        float(p[bitmap->format == DXGI_FORMAT_B8G8R8A8_UNORM ? 2 : 0]) / 255,
        p[1] / 255.f,
        float(p[bitmap->format == DXGI_FORMAT_B8G8R8A8_UNORM ? 0 : 2]) / 255,
        bitmap->alpha == D2D1_ALPHA_MODE_IGNORE ? 1.f : p[3] / 255.f};
  };
  const auto quantized = [](float value) {
    const float scaled = std::clamp(value, 0.f, 1.f) * 255;
    const auto lower = static_cast<u32>(scaled);
    const auto fraction = scaled - lower;
    return (lower + (fraction > .5f || (fraction == .5f && (lower & 1)))) /
           255.f;
  };
  const auto edges = antialias ? destination : aliased_edges(destination);
  const auto box = t.clipped({std::floor(edges[0]), std::floor(edges[1]),
                              std::ceil(edges[2]), std::ceil(edges[3])});
  for (i32 y = box[1]; y < box[3]; ++y)
    for (i32 x = box[0]; x < box[2]; ++x) {
      const float coverage = pixel_area(edges, x, y);
      if (coverage <= 0)
        continue;
      const float sx = source[0] + (x + .5f - destination[0]) *
                                       (source[2] - source[0]) /
                                       (destination[2] - destination[0]),
                  sy = source[1] + (y + .5f - destination[1]) *
                                       (source[3] - source[1]) /
                                       (destination[3] - destination[1]);
      std::array<float, 4> sampled;
      if (interpolation == D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR)
        sampled = pixel(std::floor(sx), std::floor(sy));
      else {
        const auto ix = static_cast<i32>(std::floor(sx - .5f)),
                   iy = static_cast<i32>(std::floor(sy - .5f));
        const float fx = sx - .5f - ix, fy = sy - .5f - iy;
        const auto a = pixel(ix, iy), b = pixel(ix + 1, iy),
                   c = pixel(ix, iy + 1), d = pixel(ix + 1, iy + 1);
        for (usize channel = 0; channel < 4; ++channel)
          sampled[channel] =
              (a[channel] * (1 - fx) + b[channel] * fx) * (1 - fy) +
              (c[channel] * (1 - fx) + d[channel] * fx) * fy;
      }
      for (float &channel : sampled)
        channel = quantized(channel * opacity) * coverage;
      float *destination_pixel = t.pixels.get() + (usize(y) * t.width + x) * 4;
      for (usize channel = 0; channel < 4; ++channel)
        destination_pixel[channel] =
            sampled[channel] + destination_pixel[channel] * (1 - sampled[3]);
    }
  t.dirty = true;
}
void D2DManager::bitmap_method(Marshaler &m, usize slot) {
  std::lock_guard lock(m_mutex);
  const auto self = m.arg(0);
  auto it = m_resources.find(self);
  if (it == m_resources.end() || !it->second.bitmap) {
    (void)m.raise_access_violation(false, self);
    return;
  }
  auto &resource = it->second;
  if (resource_identity(m, resource, self, false, slot))
    return;
  auto &bitmap = *resource.bitmap;
  switch (slot) {
  case bitmap_GetSize: {
    const float result[2] = {bitmap.width * dip_screen_dpi / bitmap.dpi_x,
                             bitmap.height * dip_screen_dpi / bitmap.dpi_y};
    if (write_data(m, m.arg(1), result, sizeof(result)))
      m.set_return(m.arg(1));
    return;
  }
  case bitmap_GetPixelSize: {
    const u32 result[2] = {bitmap.width, bitmap.height};
    if (write_data(m, m.arg(1), result, sizeof(result)))
      m.set_return(m.arg(1));
    return;
  }
  case bitmap_GetPixelFormat: {
    const u32 result[2] = {bitmap.format, bitmap.alpha};
    if (write_data(m, m.arg(1), result, sizeof(result)))
      m.set_return(m.arg(1));
    return;
  }
  case bitmap_GetDpi:
    if (!write_data(m, m.arg(1), &bitmap.dpi_x, 4))
      return;
    (void)write_data(m, m.arg(2), &bitmap.dpi_y, 4);
    return;
  case bitmap_CopyFromBitmap:
  case bitmap_CopyFromRenderTarget:
  case bitmap_CopyFromMemory:
    copy_into_bitmap(m, resource, slot);
    return;
  }
}
void D2DManager::create_bitmap(Marshaler &m, const Resource &resource) {
  constexpr const char *method = "ID2D1RenderTarget::CreateBitmap";
  // D2D1_SIZE_U is one register on x64 and two stack slots on x86.
  const usize next = m_is_64bit ? 2 : 3;
  const u32 width = static_cast<u32>(m.arg(1)),
            height = static_cast<u32>(m_is_64bit ? m.arg(1) >> 32 : m.arg(2)),
            pitch = static_cast<u32>(m.arg(next + 1));
  const GuestAddr data = m.arg(next), properties = m.arg(next + 2),
                  out = m.arg(next + 3);
  if (!write_pointer(m, out, 0))
    return;
  std::array<u8, bitmap_layout_properties> raw{};
  if (!read_data(m, properties, raw.data(), raw.size()))
    return;
  u32 format, alpha;
  float dx, dy;
  std::memcpy(&format, raw.data() + bitmap_layout_format, 4);
  std::memcpy(&alpha, raw.data() + bitmap_layout_alpha, 4);
  std::memcpy(&dx, raw.data() + bitmap_layout_dpiX, 4);
  std::memcpy(&dy, raw.data() + bitmap_layout_dpiY, 4);
  if (format == DXGI_FORMAT_A8_UNORM &&
      (alpha == D2D1_ALPHA_MODE_PREMULTIPLIED ||
       alpha == D2D1_ALPHA_MODE_STRAIGHT)) {
    unsupported(method, "A8 bitmap storage and sampling");
    m.set_return(E_NOTIMPL);
    return;
  }
  if ((format != DXGI_FORMAT_B8G8R8A8_UNORM &&
       format != DXGI_FORMAT_R8G8B8A8_UNORM) ||
      (alpha != D2D1_ALPHA_MODE_PREMULTIPLIED &&
       alpha != D2D1_ALPHA_MODE_IGNORE)) {
    m.set_return(WINCODEC_ERR_UNSUPPORTEDPIXELFORMAT);
    return;
  }
  if (dx == 0 && dy == 0)
    dx = dy = dip_screen_dpi;
  if (!(dx > 0) || !(dy > 0) || (data && !pitch)) {
    m.set_return(E_INVALIDARG);
    return;
  }
  const u32 maximum = maximum_size(*resource.target);
  if (width > maximum || height > maximum) {
    m.set_return(D2DERR_EXCEEDS_MAX_BITMAP_SIZE);
    return;
  }
  const u64 bytes = u64{width} * height * 4;
  if (bytes > std::numeric_limits<i32>::max()) {
    m.set_return(E_OUTOFMEMORY);
    return;
  }
  std::vector<u8> pixels(static_cast<usize>(bytes));
  if (data && !read_rows(m, data, pitch, width, height, pixels))
    return;
  const auto bitmap = make_bitmap(bool(resource.target->gpu), width, height, format,
                                  alpha, dx, dy, std::move(pixels));
  const auto object = bitmap ? allocate_bitmap(resource.factory, bitmap) : 0;
  if (!object) {
    m.set_return(E_OUTOFMEMORY);
    return;
  }
  if (!write_pointer(m, out, object)) {
    (void)release_resource(object);
    return;
  }
  m.set_return(S_OK);
}
bool D2DManager::read_rows(Marshaler &m, GuestAddr data, u32 pitch, u32 width,
                           u32 height, std::vector<u8> &pixels) {
  const usize row = usize{width} * 4;
  for (u32 y = 0; row && y < height; ++y)
    if (!read_data(m, data + u64{y} * pitch, pixels.data() + y * row, row))
      return false;
  return true;
}
/// CopyFromBitmap, CopyFromRenderTarget and CopyFromMemory. Rectangles are
/// cut to both images; nothing left to copy is a success.
void D2DManager::copy_into_bitmap(Marshaler &m, Resource &resource, usize slot) {
  Bitmap &to = *resource.bitmap;
  std::array<u32, 2> at{}, size{};
  std::array<u32, 4> r{0, 0, ~0u, ~0u};
  std::vector<u8> pixels;
  const u8 *bytes = nullptr;
  const ::vitreo::graphics::BackendTexture2D *texture = nullptr;
  std::unique_ptr<::vitreo::graphics::BackendTexture2D> staged;
  if (slot == bitmap_CopyFromMemory) {
    if (m.arg(1) && !read_data(m, m.arg(1), r.data(), sizeof(r)))
      return;
    r[2] = std::min(r[2], to.width);
    r[3] = std::min(r[3], to.height);
    if (r[0] >= r[2] || r[1] >= r[3]) {
      m.set_return(S_OK);
      return;
    }
    at = {r[0], r[1]};
    size = {r[2] - r[0], r[3] - r[1]};
    r = {0, 0, size[0], size[1]};
    pixels.resize(usize{size[0]} * size[1] * 4);
    if (!read_rows(m, m.arg(2), static_cast<u32>(m.arg(3)), size[0], size[1], pixels))
      return;
    bytes = pixels.data();
    if (to.gpu) {
      staged = upload(*m_backend, size[0], size[1], to.format, pixels);
      texture = staged.get();
    }
  } else {
    if ((m.arg(1) && !read_data(m, m.arg(1), at.data(), sizeof(at))) ||
        (m.arg(3) && !read_data(m, m.arg(3), r.data(), sizeof(r))))
      return;
    const auto it = m_resources.find(m.arg(2));
    const bool bitmaps = slot == bitmap_CopyFromBitmap;
    if (it == m_resources.end() || it->second.brush ||
        bool(it->second.bitmap) != bitmaps) {
      (void)m.raise_access_violation(false, m.arg(2));
      return;
    }
    if (it->second.factory != resource.factory) {
      m.set_return(D2DERR_WRONG_FACTORY);
      return;
    }
    const Bitmap *from = it->second.bitmap.get();
    const Target *target = it->second.target.get();
    if ((bitmaps ? from->gpu : bool(target->gpu)) != to.gpu) {
      m.set_return(D2DERR_WRONG_RESOURCE_DOMAIN);
      return;
    }
    if (!bitmaps && !target->clips.empty()) {
      m.set_return(D2DERR_RENDER_TARGET_HAS_LAYER_OR_CLIPRECT);
      return;
    }
    if (from == &to || (bitmaps ? from->alpha : target->alpha) != to.alpha ||
        (bitmaps ? from->format : u32{DXGI_FORMAT_B8G8R8A8_UNORM}) != to.format) {
      m.set_return(E_INVALIDARG);
      return;
    }
    // Between batches a compatible target is its bitmap.
    if (!bitmaps && target->backing && !target->drawing)
      from = target->backing.get();
    if (from) {
      size = {from->width, from->height};
      bytes = from->bytes.data();
      texture = from->texture.get();
    } else {
      size = {target->width, target->height};
      if (target->gpu) {
        texture = target->gpu->texture();
      } else {
        pixels.resize(usize{size[0]} * size[1] * 4);
        for (usize i = 0; i < pixels.size(); i += 4)
          for (usize c = 0; c < 4; ++c)
            pixels[i + (c == 3 ? 3 : 2 - c)] = static_cast<u8>(std::nearbyint(
                std::clamp(target->pixels[i + c], 0.f, 1.f) * 255.f));
        bytes = pixels.data();
      }
    }
  }
  const u32 right = std::min(r[2], size[0]), bottom = std::min(r[3], size[1]);
  m.set_return(S_OK);
  if (r[0] >= right || r[1] >= bottom || at[0] >= to.width || at[1] >= to.height)
    return;
  const u32 width = std::min(right - r[0], to.width - at[0]),
            height = std::min(bottom - r[1], to.height - at[1]);
  if (to.gpu) {
    if (!texture || !m_backend->copy_texture_2d_region(
                        to.texture.get(), at[0], at[1], texture, r[0], r[1], width, height))
      m.set_return(D2DERR_RECREATE_TARGET);
    return;
  }
  for (u32 y = 0; y < height; ++y)
    std::memcpy(to.bytes.data() + ((usize{at[1]} + y) * to.width + at[0]) * 4,
                bytes + ((usize{r[1]} + y) * size[0] + r[0]) * 4, usize{width} * 4);
}
} // namespace vitreo::winapi::d2d1
