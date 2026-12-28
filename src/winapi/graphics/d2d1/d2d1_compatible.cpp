// SPDX-License-Identifier: LGPL-2.1-only
// Compatible render targets (ID2D1BitmapRenderTarget) and axis-aligned clips.
#include "core/memory/guest_memory.hpp"
#include "d2d1_internal.hpp"
#include "graphics/contracts/backend_device.hpp"
#include "winapi/core/marshaler.hpp"
#include <limits>
#include <new>
namespace vitreo::winapi::inline d2d1 {
using namespace d2d1_contract;
namespace {
u8 byte_of(float value) {
  return static_cast<u8>(std::nearbyint(std::clamp(value, 0.f, 1.f) * 255.f));
}
} // namespace

u32 D2DManager::maximum_size(const Target &t) const {
  return t.gpu ? m_backend->max_texture_size() : maximum_software_size;
}

void D2DManager::create_compatible_target(Marshaler &m, const Resource &parent) {
  constexpr const char *method = "ID2D1RenderTarget::CreateCompatibleRenderTarget";
  const GuestAddr size_at = m.arg(1), pixels_at = m.arg(2), format_at = m.arg(3),
                  out = m.arg(5);
  const u32 options = static_cast<u32>(m.arg(4));
  if (!write_pointer(m, out, 0))
    return;
  const Target &from = *parent.target;
  std::array<float, 2> size{};
  std::array<u32, 2> pixels{from.width, from.height}, format{};
  if ((size_at && !read_data(m, size_at, size.data(), sizeof(size))) ||
      (pixels_at && !read_data(m, pixels_at, pixels.data(), sizeof(pixels))) ||
      (format_at && !read_data(m, format_at, format.data(), sizeof(format))))
    return;
  if (options & ~D2D1_COMPATIBLE_RENDER_TARGET_OPTIONS_GDI_COMPATIBLE) {
    m.set_return(E_INVALIDARG);
    return;
  }
  const u32 maximum = maximum_size(from);
  std::array<float, 2> dpi{from.dpi_x, from.dpi_y};
  for (usize i = 0; i < 2; ++i) {
    if (std::isnan(size[i])) {
      unsupported(method, "NaN size");
      m.set_return(E_NOTIMPL);
      return;
    }
    if (size[i] < 0) {
      m.set_return(pixels_at ? E_INVALIDARG : D2DERR_EXCEEDS_MAX_BITMAP_SIZE);
      return;
    }
    if (size_at && !pixels_at) {
      const float wanted = std::ceil(size[i] * dpi[i] / dip_screen_dpi);
      pixels[i] = wanted > maximum ? maximum + 1 : static_cast<u32>(wanted);
    }
    if (pixels[i] > maximum) {
      m.set_return(D2DERR_EXCEEDS_MAX_BITMAP_SIZE);
      return;
    }
    // The DPI makes the pixels span the size asked for.
    if (size_at && pixels[i])
      dpi[i] = pixels[i] * dip_screen_dpi / size[i];
  }
  if (format[0] == DXGI_FORMAT_UNKNOWN)
    format[0] = DXGI_FORMAT_B8G8R8A8_UNORM;
  if (format[1] == D2D1_ALPHA_MODE_UNKNOWN)
    format[1] = D2D1_ALPHA_MODE_PREMULTIPLIED;
  const bool alpha_valid = format[1] == D2D1_ALPHA_MODE_PREMULTIPLIED ||
                           format[1] == D2D1_ALPHA_MODE_IGNORE;
  if (alpha_valid && (format[0] == DXGI_FORMAT_R8G8B8A8_UNORM ||
                      format[0] == DXGI_FORMAT_A8_UNORM ||
                      format[0] == DXGI_FORMAT_R16G16B16A16_FLOAT)) {
    unsupported(method, "pixel format other than B8G8R8A8_UNORM");
    m.set_return(E_NOTIMPL);
    return;
  }
  if (!alpha_valid || format[0] != DXGI_FORMAT_B8G8R8A8_UNORM) {
    m.set_return(WINCODEC_ERR_UNSUPPORTEDPIXELFORMAT);
    return;
  }
  const usize count = usize{pixels[0]} * pixels[1] * 4;
  auto made = std::make_shared<Target>();
  if (count <= std::numeric_limits<i32>::max()) {
    if (from.gpu) {
      made->gpu = from.gpu->sibling();
      if (!made->gpu->resize(pixels[0], pixels[1], false))
        made.reset();
    } else {
      made->pixels.reset(new (std::nothrow) float[count]{});
      if (count && !made->pixels)
        made.reset();
    }
    if (made)
      made->backing = make_bitmap(bool(from.gpu), pixels[0], pixels[1], format[0],
                                  format[1], dpi[0], dpi[1], std::vector<u8>(count));
  }
  if (!made || !made->backing) {
    m.set_return(E_OUTOFMEMORY);
    return;
  }
  made->family = from.family;
  made->width = pixels[0];
  made->height = pixels[1];
  made->alpha = format[1];
  made->usage = from.usage;
  made->dpi_x = dpi[0];
  made->dpi_y = dpi[1];
  const auto address = allocate_resource(parent.factory, false, std::move(made));
  if (!address) {
    m.set_return(E_OUTOFMEMORY);
    return;
  }
  if (!write_pointer(m, out, address)) {
    (void)release_resource(address);
    return;
  }
  m.set_return(S_OK);
}

void D2DManager::get_target_bitmap(Marshaler &m) {
  std::lock_guard lock(m_mutex);
  const auto it = m_resources.find(m.arg(0));
  if (it == m_resources.end() || it->second.brush || it->second.bitmap ||
      !it->second.target->backing) {
    (void)m.raise_access_violation(false, m.arg(0));
    return;
  }
  auto &t = *it->second.target;
  if (!write_pointer(m, m.arg(1), 0))
    return;
  if (!t.backing_object)
    t.backing_object = allocate_bitmap(it->second.factory, t.backing);
  if (!t.backing_object) {
    m.set_return(E_OUTOFMEMORY);
    return;
  }
  ++m_resources.at(t.backing_object).references;
  (void)write_pointer(m, m.arg(1), t.backing_object);
  m.set_return(S_OK);
}

/// A batch starts from what its bitmap holds, which the guest may have
/// written, and changes the bitmap only when the batch is flushed.
bool D2DManager::load_backing(Target &t) {
  if (!t.width || !t.height)
    return true;
  if (t.gpu)
    return t.gpu->load(*t.backing->texture);
  const auto &bytes = t.backing->bytes;
  for (usize i = 0; i < bytes.size(); i += 4)
    for (usize c = 0; c < 4; ++c)
      t.pixels[i + c] = bytes[i + (c == 3 ? 3 : 2 - c)] / 255.f;
  return true;
}

bool D2DManager::store_backing(Target &t) {
  if (!t.width || !t.height)
    return true;
  // Recorded GPU work holds the textures it names.
  t.pending_bitmaps.clear();
  if (t.gpu)
    return t.gpu->store(*t.backing->texture);
  auto &bytes = t.backing->bytes;
  for (usize i = 0; i < bytes.size(); i += 4)
    for (usize c = 0; c < 4; ++c)
      bytes[i + (c == 3 ? 3 : 2 - c)] = byte_of(t.pixels[i + c]);
  return true;
}

void D2DManager::target_push_axis_aligned_clip(Marshaler &m, Target &t) {
  if (!t.drawing) {
    t.latch(D2DERR_WRONG_STATE);
    return;
  }
  std::array<float, 4> r{};
  if (!read_data(m, m.arg(1), r.data(), sizeof(r)))
    return;
  const auto finite = [](const auto &values) {
    return std::all_of(values.begin(), values.end(),
                       [](float value) { return std::isfinite(value); });
  };
  const u32 mode = static_cast<u32>(m.arg(2));
  if (mode > D2D1_ANTIALIAS_MODE_ALIASED || !finite(r) || !finite(t.transform) ||
      t.transform[1] != 0 || t.transform[2] != 0) {
    unsupported("ID2D1RenderTarget::PushAxisAlignedClip",
                "nonfinite or non-axis-preserving clip");
    t.latch(E_NOTIMPL);
    return;
  }
  Target::Clip clip;
  clip.edges = t.device_rectangle(r);
  if (mode == D2D1_ANTIALIAS_MODE_ALIASED || whole_edges(clip.edges)) {
    clip.box = t.clipped(aliased_edges(clip.edges));
  } else {
    const auto &e = clip.edges;
    clip.box = t.clipped({std::floor(e[0]), std::floor(e[1]), std::ceil(e[2]), std::ceil(e[3])});
    const auto &box = clip.box;
    clip.smooth = t.ready() && t.error == S_OK && box[2] > box[0] && box[3] > box[1];
    if (clip.smooth && t.gpu) {
      clip.before_texture = t.gpu->copy_box(box);
      if (!clip.before_texture) {
        clip.smooth = false;
        t.latch(D2DERR_RECREATE_TARGET);
      }
    } else if (clip.smooth) {
      for (i32 y = box[1]; y < box[3]; ++y) {
        const float *row = t.pixels.get() + usize(y) * t.width * 4;
        clip.before.insert(clip.before.end(), row + box[0] * 4, row + box[2] * 4);
      }
    }
  }
  t.clips.push_back(std::move(clip));
}

void D2DManager::target_pop_axis_aligned_clip(Target &t) {
  if (t.clips.empty()) {
    t.latch(D2DERR_POP_CALL_DID_NOT_MATCH_PUSH);
    return;
  }
  const auto clip = std::move(t.clips.back());
  t.clips.pop_back();
  if (!clip.smooth || t.error != S_OK)
    return;
  if (t.gpu) {
    if (!t.gpu->restore_outside(*clip.before_texture, clip.edges, clip.box))
      t.latch(D2DERR_RECREATE_TARGET);
    return;
  }
  const float *before = clip.before.data();
  for (i32 y = clip.box[1]; y < clip.box[3]; ++y)
    for (i32 x = clip.box[0]; x < clip.box[2]; ++x) {
      // Clip coverage has eight bits; exact halves go down.
      const float coverage =
          std::ceil(pixel_area(clip.edges, x, y) * 255.f - .5f) / 255.f;
      float *pixel = t.pixels.get() + (usize(y) * t.width + x) * 4;
      for (usize c = 0; c < 4; ++c, ++before)
        pixel[c] =
            byte_of(pixel[c] * coverage + *before * (1 - coverage)) / 255.f;
    }
}
} // namespace vitreo::winapi::d2d1
