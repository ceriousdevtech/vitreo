// SPDX-License-Identifier: LGPL-2.1-only
/// @file d3d9_draw_capture.cpp
/// @brief One-frame capture of every programmable draw, for replay against
///        real Windows (tests/d3d9_oracle/d3d9_replay_runner.c).
///
/// Creating the marker file /tmp/vitreo-d3d9-capture arms it; the next whole
/// frame (Present to Present) is written to the directory the marker names
/// (one line of text), or /tmp/vitreo-d3d9-capture.d when it is empty. Off
/// unless the marker exists: the only cost when idle is one stat per Present.
///
/// Layout of the directory:
///   frame.txt     one block per draw (format below)
///   buf_<id>.bin  the guest contents of every vertex/index buffer referenced
///   vs_<id>.bin   the vertex shader token stream
///
///   D <n> <indexed> <prim> <base> <min_index> <num_vertices> <start>
///     <prim_count> <ib id> <ib format> <vs id>
///   E <stream> <offset> <type> <method> <usage> <usage_index>   (per element)
///   S <slot> <buffer id> <offset> <stride> <frequency>          (bound streams)
///   F <256*4 floats as hex words>   vertex shader float constants
///   I <16*4 ints>                   vertex shader int constants
///   R <state>=<value> ...           render states the guest has set
///   P <ps id>                       pixel shader (ps_<id>.bin)
///   T <stage>:<texture>:<format>    bound textures
///   B <16 bools>                    vertex shader bool constants
///   V target <index> <surface> | V viewport <x> <y> <w> <h> | V block <...>
///                 the calls that can move the viewport, between the draws
///   outcome.txt   Z <n> drawn | Z <n> dropped <why>, once per draw
///   ds_<n>_<surface>.raw, dz_<n>_<surface>.raw  the stencil and the depth
///                 plane draw n finds, for draws that turn the stencil test
///                 on or off ("VITREORT <w> <h> 0 <bytes>\n", then bytes or
///                 floats); the render targets are written there too, and
///                 "Y <n> <next rt_ number>" follows in frame.txt
///
/// Only draws with a programmable vertex shader and a declaration are
/// captured: the replay compares vertex processing, the contract a
/// silhouette can judge. Draws from user-pointer memory are skipped.

#include "winapi/graphics/d3d9/d3d9_draw_internal.hpp"
#include "winapi/graphics/d3d9/d3d9_state.hpp"

#include "core/memory/guest_memory.hpp"
#include "winapi/core/marshaler.hpp"

#include <sys/stat.h>

#include <algorithm>
#include <array>
#include <vector>

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace vitreo::winapi::inline d3d9 {

namespace {

constexpr const char* kMarker = "/tmp/vitreo-d3d9-capture";

struct CaptureSession {
    bool active{false};
    // "offscreen <dir>" in the marker: keep recording across presents, but
    // only draws into 256x256..512x512 render targets (thumbnails, composited
    // textures), until kOffscreenDraws of them.
    bool offscreen{false};
    std::string dir;
    std::FILE* frame{nullptr};
    u32 draws{0};
    std::set<u32> buffers_written;
    std::set<u32> shaders_written;
    std::set<u32> textures_written;
    /// Render targets of the previous draw, to notice a change of pass.
    std::array<u32, 4> last_targets{};
    u32 target_sequence{0};
    std::set<u32> raw_textures_written;
    bool stencil_test{false};
    u32 stencil_dumps{0};
};

/// The command-stream worker's lines: which captured draws were recorded.
struct CaptureOutcomes {
    std::mutex mutex;
    std::string lines;
};

CaptureOutcomes& outcomes() {
    static CaptureOutcomes o;
    return o;
}

CaptureSession& session() {
    static CaptureSession s;
    return s;
}

} // namespace

void D3D9Manager::draw_capture_note(const char* format, ...) {
    CaptureSession& s = session();
    if (!s.active) return;
    va_list args;
    va_start(args, format);
    std::vfprintf(s.frame, format, args);
    va_end(args);
}

void D3D9Manager::draw_capture_outcome(u32 number, const char* dropped) {
    std::string line = "Z " + std::to_string(number - 1);
    line += dropped == nullptr ? " drawn\n" : std::string(" dropped ") + dropped + "\n";
    std::lock_guard<std::mutex> lock(outcomes().mutex);
    outcomes().lines += line;
}

void D3D9Manager::draw_capture_dump_stencil(u32 surface_id) {
    CaptureSession& s = session();
    ComObject* surface = find(surface_id, D3D9InterfaceId::Surface);
    if (surface == nullptr || !surface->surface) return;
    const SurfaceState& state = *surface->surface;
    ::vitreo::graphics::BackendTexture2D* texture = state.backend.get();
    u32 level = 0;
    if (texture == nullptr && state.container != 0) {
        ComObject* owner = find(state.container, D3D9InterfaceId::Texture);
        if (owner != nullptr && owner->texture) texture = owner->texture->backend.get();
        level = state.level;
    }
    if (texture == nullptr || !texture->valid()) return;
    const u32 width = std::max(1u, texture->desc().width >> level);
    const u32 height = std::max(1u, texture->desc().height >> level);
    d3d9_cs_drain();
    for (const u32 bytes : {1u, 4u}) {  // the stencil plane, the depth plane
        std::vector<u8> plane(static_cast<usize>(width) * height * bytes);
        if (!texture->readback_depth_stencil_plane(level, 0, bytes == 1, plane.data(),
                                                   width * bytes)) {
            return;
        }
        char path[600];
        std::snprintf(path, sizeof(path), "%s/%s_%u_%08x.raw", s.dir.c_str(),
                      bytes == 1 ? "ds" : "dz", s.draws, surface_id);
        if (std::FILE* f = std::fopen(path, "wb")) {
            std::fprintf(f, "VITREORT %u %u 0 %u\n", width, height, bytes);
            std::fwrite(plane.data(), 1, plane.size(), f);
            std::fclose(f);
        }
    }
}

void D3D9Manager::draw_capture_on_present() {
    constexpr u32 kOffscreenDraws = 4000;
    CaptureSession& s = session();
    if (s.active && s.offscreen && s.draws < kOffscreenDraws) return;
    if (s.active) {
        for (const u32 target : s.last_targets) {
            if (target != 0) draw_capture_dump_target(target);
        }
        std::fclose(s.frame);
        d3d9_cs_drain();
        if (std::FILE* f = std::fopen((s.dir + "/outcome.txt").c_str(), "w")) {
            std::lock_guard<std::mutex> lock(outcomes().mutex);
            std::fputs(outcomes().lines.c_str(), f);
            outcomes().lines.clear();
            std::fclose(f);
        }
        std::fprintf(stderr, "[d3d9-capture] wrote %u draws to %s\n", s.draws,
                     s.dir.c_str());
        s = CaptureSession{};
        return;
    }
    struct stat st{};
    if (::stat(kMarker, &st) != 0) return;
    std::string dir;
    if (std::FILE* marker = std::fopen(kMarker, "r")) {
        char line[512] = {};
        if (std::fgets(line, sizeof(line), marker) != nullptr) dir = line;
        std::fclose(marker);
    }
    std::remove(kMarker);
    while (!dir.empty() && (dir.back() == '\n' || dir.back() == '\r' || dir.back() == ' ')) {
        dir.pop_back();
    }
    bool offscreen = false;
    if (dir.rfind("offscreen ", 0) == 0) {
        offscreen = true;
        dir = dir.substr(10);
    }
    if (dir.empty()) dir = "/tmp/vitreo-d3d9-capture.d";
    ::mkdir(dir.c_str(), 0755);
    s.frame = std::fopen((dir + "/frame.txt").c_str(), "w");
    if (s.frame == nullptr) {
        std::fprintf(stderr, "[d3d9-capture] cannot write %s\n", dir.c_str());
        return;
    }
    s.dir = dir;
    s.active = true;
    s.offscreen = offscreen;
    std::fprintf(stderr, "[d3d9-capture] capturing the next frame into %s\n", dir.c_str());
}

namespace {

/// Level 0 of a block-compressed texture or of the six faces of a cube one,
/// as the GPU holds it: blk_<id>.raw = "VITREOBL <width> <height>
/// <PixelFormat> <bytes per texel or block> <1 = blocks> <faces> <levels>\n",
/// then the rows of each face.
void write_block_or_cube_texture(const std::string& dir, u32 id,
                                 ::vitreo::graphics::BackendTexture2D& texture) {
    const auto& desc = texture.desc();
    const bool blocks = ::vitreo::graphics::format_table(desc.pixel_format).is_compressed;
    const u32 unit = blocks ? ::vitreo::graphics::compressed_block_bytes(desc.pixel_format)
                            : ::vitreo::graphics::format_table(desc.pixel_format).bytes_per_pixel;
    const u32 faces = desc.cube ? 6u : 1u;
    if (unit == 0 || desc.width > 8192 || desc.height > 8192) return;
    const u32 pitch = (blocks ? (desc.width + 3) / 4 : desc.width) * unit;
    const usize face_bytes = static_cast<usize>(pitch) * (blocks ? (desc.height + 3) / 4 : desc.height);
    std::vector<u8> pixels(face_bytes * faces);
    for (u32 face = 0; face < faces; ++face) {
        if (!texture.readback_slice(0, face, pixels.data() + face_bytes * face, pitch)) return;
    }
    char path[600];
    std::snprintf(path, sizeof(path), "%s/blk_%08x.raw", dir.c_str(), id);
    if (std::FILE* f = std::fopen(path, "wb")) {
        std::fprintf(f, "VITREOBL %u %u %u %u %d %u %u\n", desc.width, desc.height,
                     static_cast<u32>(desc.pixel_format), unit, blocks ? 1 : 0, faces,
                     desc.mip_levels);
        std::fwrite(pixels.data(), 1, pixels.size(), f);
        std::fclose(f);
    }
}

} // namespace

void D3D9Manager::draw_capture_dump_target(u32 surface_id) {
    // The pixels a pass left in its render target, as the GPU holds them:
    // rt_<sequence>_<surface>.raw = "VITREORT <width> <height> <PixelFormat>
    // <bytes per pixel>\n" then the rows. Written when the next pass starts
    // and at the end of the frame.
    CaptureSession& s = session();
    ComObject* surface = find(surface_id, D3D9InterfaceId::Surface);
    if (surface == nullptr || !surface->surface) return;
    const SurfaceState& state = *surface->surface;
    ::vitreo::graphics::BackendTexture2D* texture = state.backend ? state.backend.get()
                                                        : state.swap_chain_color;
    u32 level = 0;
    if (texture == nullptr && state.container != 0) {
        ComObject* owner = find(state.container, D3D9InterfaceId::Texture);
        if (owner != nullptr && owner->texture && owner->texture->backend) {
            texture = owner->texture->backend.get();
            level = state.level;
        }
    }
    if (texture == nullptr || !texture->valid()) return;
    const auto& desc = texture->desc();
    const u32 bpp = ::vitreo::graphics::format_table(desc.pixel_format).bytes_per_pixel;
    const u32 width = std::max(1u, desc.width >> level);
    const u32 height = std::max(1u, desc.height >> level);
    if (bpp == 0 || desc.cube || desc.array_size > 1 || width > 8192 || height > 8192) return;
    std::vector<u8> pixels(static_cast<usize>(width) * height * bpp);
    d3d9_cs_drain();
    if (!texture->readback(level, pixels.data(), width * bpp)) return;
    char path[600];
    std::snprintf(path, sizeof(path), "%s/rt_%03u_%08x.raw", s.dir.c_str(), s.target_sequence++,
                  surface_id);
    if (std::FILE* f = std::fopen(path, "wb")) {
        std::fprintf(f, "VITREORT %u %u %u %u\n", width, height,
                     static_cast<u32>(desc.pixel_format), bpp);
        std::fwrite(pixels.data(), 1, pixels.size(), f);
        std::fclose(f);
    }
}

u32 D3D9Manager::draw_capture_record(Marshaler& m, DeviceState& state, bool indexed,
                                      u32 primitive_type, i32 base_vertex, u32 min_index,
                                      u32 num_vertices, u32 index_start, u32 primitive_count) {
    CaptureSession& s = session();
    if (!s.active) return 0;
    if (!s.offscreen) {
        std::array<u32, 4> targets{};
        targets[0] = state.render_target_surface;
        for (usize i = 1; i < targets.size() && i < state.render_target_surfaces.size(); ++i) {
            targets[i] = state.render_target_surfaces[i];
        }
        if (targets != s.last_targets) {
            for (const u32 target : s.last_targets) {
                if (target != 0) draw_capture_dump_target(target);
            }
            s.last_targets = targets;
            // M <rt0> <rt1> <rt2> <rt3>: the targets of the draws that follow.
            std::fprintf(s.frame, "M %08x %08x %08x %08x\n", targets[0], targets[1],
                         targets[2], targets[3]);
        }
        // Every uncompressed 2D texture a draw samples, as the GPU holds it
        // the first time it is used in the frame (tex_<id>.raw, the format of
        // the rt_ files): depth and lookup textures are not BGRA8.
        for (u32 stage = 0; stage < D3D9_MAX_SAMPLERS; ++stage) {
            const u32 id = state.textures[stage];
            if (id == 0 || !s.raw_textures_written.insert(id).second) continue;
            ComObject* t = find(id, D3D9InterfaceId::Texture);
            if (t == nullptr || !t->texture || !t->texture->backend ||
                !t->texture->backend->valid()) {
                // K <id> <kind> <format> <pool> <w> <h> <d> <has 2D> <has 3D>
                ComObject* other = find(id, D3D9InterfaceId::VolumeTexture);
                const char* kind = "volume";
                if (other == nullptr) {
                    other = find(id, D3D9InterfaceId::CubeTexture);
                    kind = "cube";
                }
                if (other == nullptr) {
                    other = t;
                    kind = "2d";
                }
                if (other != nullptr && other->texture) {
                    const TextureState& tex = *other->texture;
                    std::fprintf(s.frame, "K %08x %s %u %u %u %u %u %d %d\n", id, kind,
                                 tex.format, tex.pool, tex.width, tex.height, tex.depth,
                                 tex.backend && tex.backend->valid() ? 1 : 0,
                                 tex.backend_3d && tex.backend_3d->valid() ? 1 : 0);
                    if (tex.backend && tex.backend->valid()) {
                        d3d9_cs_drain();
                        write_block_or_cube_texture(s.dir, id, *tex.backend);
                    }
                }
                continue;
            }
            const auto& desc = t->texture->backend->desc();
            const u32 bpp = ::vitreo::graphics::format_table(desc.pixel_format).bytes_per_pixel;
            std::fprintf(s.frame, "K %08x 2d %u %u %u %u 1 1 0\n", id, t->texture->format,
                         t->texture->pool, desc.width, desc.height);
            if (bpp == 0) {
                d3d9_cs_drain();
                write_block_or_cube_texture(s.dir, id, *t->texture->backend);
            }
            if (bpp == 0 || desc.cube || desc.array_size > 1 || desc.width > 8192 ||
                desc.height > 8192) {
                continue;
            }
            std::vector<u8> pixels(static_cast<usize>(desc.width) * desc.height * bpp);
            d3d9_cs_drain();
            if (!t->texture->backend->readback(0, pixels.data(), desc.width * bpp)) continue;
            char path[600];
            std::snprintf(path, sizeof(path), "%s/tex_%08x.raw", s.dir.c_str(), id);
            if (std::FILE* f = std::fopen(path, "wb")) {
                std::fprintf(f, "VITREORT %u %u %u %u\n", desc.width, desc.height,
                             static_cast<u32>(desc.pixel_format), bpp);
                std::fwrite(pixels.data(), 1, pixels.size(), f);
                std::fclose(f);
            }
        }
    }
    if (state.vertex_shader == 0 || state.vertex_declaration == 0 ||
        state.up_override.has_value()) {
        // A draw the replay cannot use (fixed-function vertices, an FVF, or
        // user-pointer data) still shapes the frame: one line for it.
        //   X <fvf> <vs> <ps> <prim> <prim_count> <user pointer> <target> T...
        if (!s.offscreen) {
            std::fprintf(s.frame, "X %08x %08x %08x %u %u %u %08x T", state.fvf,
                         state.vertex_shader, state.pixel_shader, primitive_type,
                         primitive_count, state.up_override.has_value() ? 1u : 0u,
                         state.render_target_surface);
            for (u32 stage = 0; stage < D3D9_MAX_SAMPLERS; ++stage) {
                if (state.textures[stage] != 0) {
                    std::fprintf(s.frame, " %u:%08x", stage, state.textures[stage]);
                }
            }
            std::fputc('\n', s.frame);
            if (state.pixel_shader != 0 && s.shaders_written.insert(state.pixel_shader).second) {
                if (ComObject* ps = find(state.pixel_shader, D3D9InterfaceId::PixelShader);
                    ps != nullptr && ps->shader) {
                    char path[600];
                    std::snprintf(path, sizeof(path), "%s/ps_%08x.bin", s.dir.c_str(),
                                  state.pixel_shader);
                    if (std::FILE* pf = std::fopen(path, "wb")) {
                        std::fwrite(ps->shader->bytecode.data(), 4,
                                    ps->shader->bytecode.size(), pf);
                        std::fclose(pf);
                    }
                }
            }
        }
        return 0;
    }
    u32 rt_width = 0;
    u32 rt_height = 0;
    if (ComObject* rt = find(state.render_target_surface, D3D9InterfaceId::Surface);
        rt != nullptr && rt->surface) {
        rt_width = rt->surface->width;
        rt_height = rt->surface->height;
    }
    if (s.offscreen && (state.render_target_surface == state.back_buffer_surface ||
                        rt_width < 256 || rt_height < 256 || rt_width > 512 ||
                        rt_height > 512)) {
        return 0;
    }
    ComObject* vs = find(state.vertex_shader, D3D9InterfaceId::VertexShader);
    ComObject* decl = find(state.vertex_declaration, D3D9InterfaceId::VertexDeclaration);
    if (vs == nullptr || !vs->shader || decl == nullptr || !decl->vertex_declaration) return 0;
    const u32* const stencil_enable = state.render_states.find(d3d9_draw_detail::D3DRS_STENCILENABLE);
    const bool stencil_test = state.depth_stencil_surface != 0 && stencil_enable != nullptr &&
                              *stencil_enable != 0;
    if (stencil_test != s.stencil_test && !s.offscreen && state.depth_stencil_surface != 0 &&
        s.stencil_dumps < 40) {
        ++s.stencil_dumps;
        draw_capture_dump_stencil(state.depth_stencil_surface);
        for (const u32 target : s.last_targets) {
            if (target != 0) draw_capture_dump_target(target);
        }
        std::fprintf(s.frame, "Y %u %u\n", s.draws, s.target_sequence);
    }
    s.stencil_test = stencil_test;

    const auto write_buffer = [&](u32 id) -> u32 {
        ComObject* entry = find(id, D3D9InterfaceId::VertexBuffer);
        if (entry == nullptr) entry = find(id, D3D9InterfaceId::IndexBuffer);
        if (entry == nullptr || !entry->buffer || entry->buffer->storage == 0) return 0;
        if (s.buffers_written.insert(id).second) {
            std::vector<u8> bytes(entry->buffer->length);
            if (m.memory().read_bytes(entry->buffer->storage, bytes.data(), bytes.size()).is_ok()) {
                char path[600];
                std::snprintf(path, sizeof(path), "%s/buf_%08x.bin", s.dir.c_str(), id);
                if (std::FILE* f = std::fopen(path, "wb")) {
                    std::fwrite(bytes.data(), 1, bytes.size(), f);
                    std::fclose(f);
                }
            }
        }
        return entry->buffer->index_buffer ? entry->buffer->fvf_or_format : 1u;
    };

    if (s.shaders_written.insert(state.vertex_shader).second) {
        char path[600];
        std::snprintf(path, sizeof(path), "%s/vs_%08x.bin", s.dir.c_str(), state.vertex_shader);
        if (std::FILE* f = std::fopen(path, "wb")) {
            std::fwrite(vs->shader->bytecode.data(), 4, vs->shader->bytecode.size(), f);
            std::fclose(f);
        }
    }
    u32 ib_format = 0;
    if (indexed && state.indices != 0) ib_format = write_buffer(state.indices);

    std::FILE* f = s.frame;
    std::fprintf(f, "D %u %u %u %d %u %u %u %u %08x %u %08x\n", s.draws++, indexed ? 1u : 0u,
                 primitive_type, base_vertex, min_index, num_vertices, index_start,
                 primitive_count, indexed ? state.indices : 0u, ib_format, state.vertex_shader);
    for (const auto& raw : decl->vertex_declaration->raw) {
        if (raw.stream == 0xFF) break;
        std::fprintf(f, "E %u %u %u %u %u %u\n", raw.stream, raw.offset, raw.type, raw.method,
                     raw.usage, raw.usage_index);
    }
    for (u32 slot = 0; slot < D3D9_MAX_STREAMS; ++slot) {
        const DeviceState::StreamSource& stream = state.streams[slot];
        if (stream.buffer == 0) continue;
        if (write_buffer(stream.buffer) == 0) continue;
        std::fprintf(f, "S %u %08x %u %u %08x\n", slot, stream.buffer, stream.offset,
                     stream.stride, stream.frequency);
    }
    std::fputc('F', f);
    for (const float value : state.vs_const_f) {
        u32 bits = 0;
        std::memcpy(&bits, &value, sizeof(bits));
        std::fprintf(f, " %08x", bits);
    }
    // Non-default render states, the pixel shader and the bound texture
    // formats: what decides the pixel side of the draw.
    std::fputc('\n', f);
    std::fputc('R', f);
    state.render_states.for_each([&](u32 rs, u32 value) {
        std::fprintf(f, " %u=%08x", rs, value);
    });
    std::fprintf(f, "\nP %08x", state.pixel_shader);
    if (state.pixel_shader != 0 && s.shaders_written.insert(state.pixel_shader).second) {
        if (ComObject* ps = find(state.pixel_shader, D3D9InterfaceId::PixelShader);
            ps != nullptr && ps->shader) {
            char path[600];
            std::snprintf(path, sizeof(path), "%s/ps_%08x.bin", s.dir.c_str(),
                          state.pixel_shader);
            if (std::FILE* pf = std::fopen(path, "wb")) {
                std::fwrite(ps->shader->bytecode.data(), 4, ps->shader->bytecode.size(), pf);
                std::fclose(pf);
            }
        }
    }
    std::fputs("\nT", f);
    for (u32 stage = 0; stage < D3D9_MAX_SAMPLERS; ++stage) {
        const u32 texture = state.textures[stage];
        if (texture == 0) continue;
        ComObject* t = find(texture, D3D9InterfaceId::Texture);
        if (t == nullptr) t = find(texture, D3D9InterfaceId::CubeTexture);
        if (t == nullptr) t = find(texture, D3D9InterfaceId::VolumeTexture);
        std::fprintf(f, " %u:%08x:%u", stage, texture,
                     t != nullptr && t->texture ? t->texture->format : 0u);
        // Level 0 of a 2D colour texture as the GPU holds it (tex_<id>.pam,
        // RGBA), once per texture.
        if (t != nullptr && t->texture && t->texture->backend &&
            t->texture->backend->valid() && s.textures_written.insert(texture).second) {
            const auto& desc = t->texture->backend->desc();
            if (!desc.cube && desc.array_size <= 1 && desc.width <= 4096 &&
                desc.height <= 4096 &&
                desc.pixel_format == ::vitreo::graphics::PixelFormat::BGRA8Unorm) {
                std::vector<u8> bgra(static_cast<usize>(desc.width) * desc.height * 4u);
                d3d9_cs_drain();
                if (t->texture->backend->readback(0, bgra.data(), desc.width * 4u)) {
                    char path[600];
                    std::snprintf(path, sizeof(path), "%s/tex_%08x.pam", s.dir.c_str(), texture);
                    if (std::FILE* tf = std::fopen(path, "wb")) {
                        std::fprintf(tf, "P7\nWIDTH %u\nHEIGHT %u\nDEPTH 4\nMAXVAL 255\n"
                                     "TUPLTYPE RGB_ALPHA\nENDHDR\n", desc.width, desc.height);
                        for (usize i = 0; i + 3 < bgra.size(); i += 4) {
                            const u8 px[4] = {bgra[i + 2], bgra[i + 1], bgra[i], bgra[i + 3]};
                            std::fwrite(px, 1, 4, tf);
                        }
                        std::fclose(tf);
                    }
                }
            }
        }
    }
    // Pixel shader float constants, as floats.
    std::fputs("\nG", f);
    for (const float value : state.ps_const_f) std::fprintf(f, " %.9g", value);
    std::fprintf(f, "\nO %08x %ux%u", state.render_target_surface, rt_width, rt_height);
    std::fputs("\nI", f);
    for (const i32 value : state.vs_const_i) std::fprintf(f, " %d", value);
    std::fputs("\nB", f);
    for (const u32 value : state.vs_const_b) std::fprintf(f, " %u", value);
    std::fputc('\n', f);
    return s.draws;
}

} // namespace vitreo::winapi::d3d9
