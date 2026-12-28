// SPDX-License-Identifier: LGPL-2.1-only
#include "hardware_solid_surface.hpp"
#include "graphics/contracts/backend_device.hpp"
#include "graphics/contracts/backend_render_pass.hpp"
#include "graphics/contracts/backend_texture_2d.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <limits>
#include <new>
#include <string>
namespace vitreo::graphics {
namespace {
constexpr const char *vertex_source = R"(
#include <metal_stdlib>
using namespace metal;
struct Parameters { float4 rectangle; float2 size; float2 reserved; };
struct Position { float4 position [[position]]; };
vertex Position vertex_main(uint id [[vertex_id]], constant Parameters& p [[buffer(0)]]) {
  constexpr float2 corners[6]={float2(0,0),float2(1,0),float2(0,1),float2(0,1),float2(1,0),float2(1,1)};
  const float2 pixel=mix(p.rectangle.xy,p.rectangle.zw,corners[id]);
  Position result;
  result.position=float4(pixel.x*2.0f/p.size.x-1.0f,1.0f-pixel.y*2.0f/p.size.y,0,1);
  return result;
}
)";
constexpr const char *fragment_source = R"(
#include <metal_stdlib>
using namespace metal;
fragment float4 fragment_main(constant float4& color [[buffer(0)]]) {
  // UNORM8 premultiplied source precision before hardware source-over blend.
  return rint(clamp(color,0.0f,1.0f)*255.0f)/255.0f;
}
)";
// Pixel area inside a rectangle, for the pixel whose center is `at`.
constexpr const char *area_source = R"(
#include <metal_stdlib>
using namespace metal;
struct Position {float4 position [[position]];};
static float area(float2 at,float4 r){
 const float2 low=at-0.5f,size=clamp(min(low+1.0f,r.zw)-max(low,r.xy),0.0f,1.0f);return size.x*size.y;
}
)";
constexpr const char *area_fragment_source = R"(
struct Area {float4 color;float4 outer;float4 inner;};
fragment float4 fragment_main(Position in [[stage_in]],constant Area& p [[buffer(0)]]){
 const float coverage=area(in.position.xy,p.outer)-area(in.position.xy,p.inner);
 return rint(clamp(p.color,0.0f,1.0f)*255.0f)/255.0f*coverage;
}
)";
constexpr const char *bitmap_fragment_source = R"(
struct Bitmap {float4 edges;float2 origin;float2 scale;float2 size;float opacity;uint ignore_alpha;uint linear;};
fragment float4 fragment_main(Position in [[stage_in]],constant Bitmap& p [[buffer(0)]],texture2d<float> image [[texture(0)]],sampler image_sampler [[sampler(0)]]){
 const float2 at=p.origin+in.position.xy*p.scale;
 float4 pixel=p.linear!=0?image.sample(image_sampler,at/p.size):image.read(uint2(clamp(floor(at),float2(0),p.size-1.0f)));
 if(p.ignore_alpha!=0)pixel.a=1;
 return rint(clamp(pixel*p.opacity,0.0f,1.0f)*255.0f)/255.0f*area(in.position.xy,p.edges);
}
)";
constexpr const char *restore_fragment_source = R"(
struct Restore {float4 edges;float2 origin;float2 reserved;};
fragment float4 fragment_main(Position in [[stage_in]],constant Restore& p [[buffer(0)]],texture2d<float> before [[texture(0)]],texture2d<float> after [[texture(1)]]){
 const uint2 at=uint2(in.position.xy-p.origin);
 // Clip coverage has eight bits; exact halves go down.
 return mix(before.read(at),after.read(at),ceil(area(in.position.xy,p.edges)*255.0f-0.5f)/255.0f);
}
)";
constexpr const char *path_fragment_source = R"(
#include <metal_stdlib>
using namespace metal;
struct Position {float4 position [[position]];};
struct Edges {float4 color;uint count;uint alternate;uint samples;uint reserved;float4 edges[192];};
fragment float4 fragment_main(Position in [[stage_in]],constant Edges& p [[buffer(0)]]){
 uint covered=0;float2 base=floor(in.position.xy);
 for(uint y=0;y<p.samples;++y)for(uint x=0;x<p.samples;++x){float2 point=base+(float2(x,y)+0.5f)/float(p.samples);int winding=0;
  for(uint i=0;i<p.count;++i){float4 e=p.edges[i];if((e.y<=point.y&&e.w>point.y)||(e.w<=point.y&&e.y>point.y)){
   float at=e.x+(point.y-e.y)*(e.z-e.x)/(e.w-e.y);if(at>point.x)winding+=e.w>e.y?1:-1;
  }}if(p.alternate?(winding%2!=0):(winding!=0))++covered;
 }
 if(covered==0)discard_fragment();float coverage=float(covered)/float(p.samples*p.samples);
 return rint(clamp(p.color,0.0f,1.0f)*255.0f)/255.0f*coverage;
}
)";
std::unique_ptr<BackendPipeline> pipeline(GraphicsBackendDevice &device,
                                          std::string fragment, bool blend) {
  BackendPipelineDesc desc{};
  desc.vertex_shader_msl = vertex_source;
  desc.fragment_shader_msl = std::move(fragment);
  desc.color_format = PixelFormat::BGRA8Unorm;
  desc.vertex_math_mode = desc.fragment_math_mode = BackendMathMode::Safe;
  desc.blend_enabled = blend;
  desc.source_blend = desc.source_blend_alpha = BackendBlendFactor::One;
  desc.destination_blend = desc.destination_blend_alpha =
      BackendBlendFactor::OneMinusSourceAlpha;
  desc.cache_key = std::hash<std::string>{}(desc.vertex_shader_msl +
                                            desc.fragment_shader_msl +
                                            (blend ? "blend" : "copy"));
  return device.create_pipeline(desc);
}
struct RectangleVertices {
  std::array<float, 4> rectangle;
  std::array<float, 2> size, reserved;
};
std::array<float, 4> whole_pixels(const std::array<float, 4> &r) {
  return {std::floor(r[0]), std::floor(r[1]), std::ceil(r[2]), std::ceil(r[3])};
}
} // namespace
HardwareSolidSurface::HardwareSolidSurface(
    GraphicsBackendDevice &device, std::shared_ptr<const Pipelines> pipelines)
    : m_device(device), m_pipelines(std::move(pipelines)) {}
std::unique_ptr<HardwareSolidSurface>
HardwareSolidSurface::create(GraphicsBackendDevice &device) {
  if (!device.available())
    return nullptr;
  const std::string area = area_source;
  auto made = std::make_shared<Pipelines>();
  made->copy = pipeline(device, fragment_source, false);
  made->blend = pipeline(device, fragment_source, true);
  made->bitmap = pipeline(device, area + bitmap_fragment_source, true);
  made->path = pipeline(device, path_fragment_source, true);
  made->area = pipeline(device, area + area_fragment_source, true);
  made->restore = pipeline(device, area + restore_fragment_source, false);
  for (const auto *one : {&made->copy, &made->blend, &made->bitmap, &made->path,
                          &made->area, &made->restore})
    if (!*one || !(*one)->valid())
      return nullptr;
  return std::unique_ptr<HardwareSolidSurface>(
      new HardwareSolidSurface(device, std::move(made)));
}
std::unique_ptr<HardwareSolidSurface> HardwareSolidSurface::sibling() const {
  return std::unique_ptr<HardwareSolidSurface>(
      new HardwareSolidSurface(m_device, m_pipelines));
}
HardwareSolidSurface::~HardwareSolidSurface() {
  if (m_pending && !m_device.wait_idle())
    std::fprintf(
        stderr,
        "[vitreo] GPU solid surface completion failed during disposal\n");
}
bool HardwareSolidSurface::resize(u32 width, u32 height, bool dc_storage) {
  if (!m_device.available() ||
      width > std::numeric_limits<unsigned>::max() / 4 ||
      height > static_cast<u32>(std::numeric_limits<i32>::max()))
    return false;
  if (m_pending) {
    if (!m_device.wait_idle())
      return false;
    m_pending = false;
  }
  if (!width || !height) {
    m_texture.reset();
    m_readback.reset();
    m_readback_size = 0;
    m_width = width;
    m_height = height;
    return true;
  }
  BackendTexture2DDesc desc{};
  desc.width = width;
  desc.height = height;
  desc.pixel_format = PixelFormat::BGRA8Unorm;
  desc.render_target = true;
  auto texture = m_device.create_texture_2d(desc, nullptr, 0);
  if (!texture || !texture->valid())
    return false;
  const u64 bytes = static_cast<u64>(width) * height * 4;
  if (bytes > std::numeric_limits<usize>::max())
    return false;
  std::unique_ptr<u8[]> staging;
  if (dc_storage)
    staging.reset(new (std::nothrow) u8[static_cast<usize>(bytes)]);
  if (dc_storage && !staging)
    return false;
  m_texture = std::move(texture);
  m_readback = std::move(staging);
  m_readback_size = dc_storage ? static_cast<usize>(bytes) : 0;
  m_width = width;
  m_height = height;
  return true;
}
bool HardwareSolidSurface::render(BackendDrawCall &call,
                                  const std::array<i32, 4> &clip) {
  if (!m_device.available())
    return false;
  if (!m_width || !m_height)
    return true;
  if (!m_texture || !m_texture->valid())
    return false;
  const std::array<i32, 4> scissor{std::max(0, clip[0]), std::max(0, clip[1]),
                                   std::min(static_cast<i32>(m_width), clip[2]),
                                   std::min(static_cast<i32>(m_height), clip[3])};
  if (scissor[2] <= scissor[0] || scissor[3] <= scissor[1])
    return true;
  BackendRenderPassDesc desc{};
  desc.color_targets[0] = m_texture.get();
  desc.preserve_color_contents = true;
  auto pass = m_device.create_render_pass_standalone(desc);
  if (!pass || !pass->valid())
    return false;
  call.vertex_count = 6;
  call.topology = BackendPrimitiveTopology::TriangleList;
  call.viewport = {
      0, 0, static_cast<float>(m_width), static_cast<float>(m_height), 0, 1};
  call.scissor_enabled = true;
  call.scissor = scissor;
  call.cull_mode = BackendCullMode::None;
  call.depth_test_enabled = call.depth_write_enabled = false;
  const bool drawn = pass->draw(call);
  const bool ended = pass->end();
  // Even failed submissions can contain recorded GPU work; wrappers remain
  // owned until a completion barrier (readback, resize or destruction).
  m_pending = true;
  return drawn && ended;
}
bool HardwareSolidSurface::draw(const std::array<float, 4> &rectangle,
                                const std::array<float, 4> &color, bool blend,
                                const std::array<i32, 4> &clip) {
  if (rectangle[2] <= rectangle[0] || rectangle[3] <= rectangle[1])
    return m_device.available();
  const RectangleVertices vertices{rectangle, {float(m_width), float(m_height)}, {}};
  BackendDrawCall call{};
  call.pipeline = blend ? m_pipelines->blend.get() : m_pipelines->copy.get();
  call.vertex_constants = &vertices;
  call.vertex_constants_size = sizeof(vertices);
  call.fragment_constants = color.data();
  call.fragment_constants_size = sizeof(color);
  return render(call, clip);
}
bool HardwareSolidSurface::draw_area(const std::array<float, 4> &outer,
                                     const std::array<float, 4> &inner,
                                     const std::array<float, 4> &color,
                                     const std::array<i32, 4> &clip) {
  const RectangleVertices vertices{
      whole_pixels(outer), {float(m_width), float(m_height)}, {}};
  const std::array<std::array<float, 4>, 3> fragment{color, outer, inner};
  BackendDrawCall call{};
  call.pipeline = m_pipelines->area.get();
  call.vertex_constants = &vertices;
  call.vertex_constants_size = sizeof(vertices);
  call.fragment_constants = &fragment;
  call.fragment_constants_size = sizeof(fragment);
  return render(call, clip);
}
bool HardwareSolidSurface::draw_edges(
    std::span<const std::array<float, 4>> edges,
    const std::array<float, 4> &color, bool alternate, bool antialias,
    const std::array<i32, 4> &clip) {
  if (edges.size() > 192 || !m_device.available())
    return false;
  if (edges.empty())
    return true;
  std::array<float, 4> rectangle{edges[0][0], edges[0][1], edges[0][0],
                                 edges[0][1]};
  for (const auto &e : edges) {
    rectangle[0] = std::min({rectangle[0], e[0], e[2]});
    rectangle[1] = std::min({rectangle[1], e[1], e[3]});
    rectangle[2] = std::max({rectangle[2], e[0], e[2]});
    rectangle[3] = std::max({rectangle[3], e[1], e[3]});
  }
  const RectangleVertices vertices{
      whole_pixels(rectangle), {float(m_width), float(m_height)}, {}};
  struct Fragment {
    std::array<float, 4> color;
    u32 count, alternate, samples, reserved;
    std::array<std::array<float, 4>, 192> edges;
  };
  Fragment fragment{};
  fragment.color = color;
  fragment.count = edges.size();
  fragment.alternate = alternate;
  fragment.samples = antialias ? 4 : 1;
  std::copy(edges.begin(), edges.end(), fragment.edges.begin());
  BackendDrawCall call{};
  call.pipeline = m_pipelines->path.get();
  call.vertex_constants = &vertices;
  call.vertex_constants_size = sizeof(vertices);
  call.fragment_constants = &fragment;
  call.fragment_constants_size = sizeof(fragment);
  return render(call, clip);
}
bool HardwareSolidSurface::draw_bitmap(const BackendTexture2D &image,
                                       const std::array<float, 4> &rectangle,
                                       const std::array<float, 4> &source,
                                       float opacity, bool ignore_alpha,
                                       bool linear,
                                       const std::array<i32, 4> &clip,
                                       bool antialias) {
  if (!m_device.available() || !image.valid())
    return false;
  auto edges = rectangle;
  if (!antialias)
    for (float &edge : edges)
      edge = std::ceil(edge - .5f);
  const RectangleVertices vertices{
      whole_pixels(edges), {float(m_width), float(m_height)}, {}};
  struct Fragment {
    std::array<float, 4> edges;
    std::array<float, 2> origin, scale, size;
    float opacity;
    u32 ignore_alpha, linear;
    u32 reserved[3];
  };
  Fragment fragment{};
  fragment.edges = edges;
  for (usize i = 0; i < 2; ++i) {
    fragment.scale[i] =
        (source[i + 2] - source[i]) / (rectangle[i + 2] - rectangle[i]);
    fragment.origin[i] = source[i] - rectangle[i] * fragment.scale[i];
  }
  fragment.size = {float(image.desc().width), float(image.desc().height)};
  fragment.opacity = opacity;
  fragment.ignore_alpha = ignore_alpha;
  fragment.linear = linear;
  BackendDrawCall call{};
  call.pipeline = m_pipelines->bitmap.get();
  call.vertex_constants = &vertices;
  call.vertex_constants_size = sizeof(vertices);
  call.fragment_constants = &fragment;
  call.fragment_constants_size = sizeof(fragment);
  call.textures[0] = &image;
  call.samplers[0].min_filter = call.samplers[0].mag_filter =
      linear ? BackendFilter::Linear : BackendFilter::Nearest;
  call.samplers[0].address_u = call.samplers[0].address_v =
      BackendAddressMode::Clamp;
  call.samplers[0].mipmaps_enabled = false;
  return render(call, clip);
}
std::unique_ptr<BackendTexture2D>
HardwareSolidSurface::copy_box(const std::array<i32, 4> &box) {
  BackendTexture2DDesc desc{};
  desc.width = static_cast<u32>(box[2] - box[0]);
  desc.height = static_cast<u32>(box[3] - box[1]);
  desc.pixel_format = PixelFormat::BGRA8Unorm;
  desc.shader_resource = true;
  auto copy = m_device.create_texture_2d(desc, nullptr, 0);
  if (!copy || !copy->valid() ||
      !m_device.copy_texture_2d_region(copy.get(), 0, 0, m_texture.get(),
                                       box[0], box[1], desc.width, desc.height))
    return nullptr;
  m_pending = true;
  return copy;
}
bool HardwareSolidSurface::restore_outside(const BackendTexture2D &before,
                                           const std::array<float, 4> &edges,
                                           const std::array<i32, 4> &box) {
  const auto after = copy_box(box);
  if (!after)
    return false;
  const RectangleVertices vertices{
      {float(box[0]), float(box[1]), float(box[2]), float(box[3])},
      {float(m_width), float(m_height)},
      {}};
  const std::array<float, 8> fragment{edges[0],      edges[1],      edges[2],
                                      edges[3],      float(box[0]), float(box[1]),
                                      0,             0};
  BackendDrawCall call{};
  call.pipeline = m_pipelines->restore.get();
  call.vertex_constants = &vertices;
  call.vertex_constants_size = sizeof(vertices);
  call.fragment_constants = &fragment;
  call.fragment_constants_size = sizeof(fragment);
  call.textures[0] = &before;
  call.textures[1] = after.get();
  return render(call, box);
}
bool HardwareSolidSurface::load(const BackendTexture2D &from) {
  if (!m_texture || !m_device.copy_texture_2d(m_texture.get(), &from))
    return false;
  m_pending = true;
  return true;
}
bool HardwareSolidSurface::store(BackendTexture2D &to) const {
  return m_texture && m_device.copy_texture_2d(&to, m_texture.get());
}
std::span<u8> HardwareSolidSurface::interop_buffer() noexcept {
  return {m_readback.get(), m_readback_size};
}
bool HardwareSolidSurface::upload_dc_pixels() {
  if (!m_device.available())
    return false;
  if (!m_readback_size)
    return true;
  if (!m_texture || !m_texture->update(0, m_readback.get(), m_width * 4))
    return false;
  m_pending = true;
  return true;
}
bool HardwareSolidSurface::readback(std::span<u8> pixels) {
  const u64 needed = static_cast<u64>(m_width) * m_height * 4;
  if (pixels.size() != needed)
    return false;
  if (!needed)
    return true;
  if (!m_device.available() || !m_texture ||
      !m_texture->readback(0, pixels.data(), m_width * 4))
    return false;
  m_pending = false;
  return true;
}
bool HardwareSolidSurface::readback(std::span<const u8> &completed_pixels) {
  completed_pixels = {};
  if (!readback(std::span<u8>(m_readback.get(), m_readback_size)))
    return false;
  completed_pixels = std::span<const u8>(m_readback.get(), m_readback_size);
  return true;
}
} // namespace vitreo::graphics
