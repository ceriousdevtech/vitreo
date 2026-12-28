// SPDX-License-Identifier: LGPL-2.1-only

/// @file d3d12_rt_dump.cpp
/// @brief Diagnostic: read back every D3D12 render target, depth and UAV
/// texture at a Present.
///
/// A wrong image (a scene drowned in fog, unlit geometry) comes from one
/// pass writing wrong data, and nothing on the host says which. Creating the
/// marker file /tmp/vitreo-d3d12-rt-dump (or /tmp/vitreo-d3d12-rt-dump.<pid>)
/// makes the next Present (checked every 30) wait for the GPU, then write each
/// RENDER_TARGET / DEPTH_STENCIL / UNORDERED_ACCESS texture of at least 64x64
/// to $HOME/.vitreo/rt-dump/d3d12-<pid>-<n>/ as a PPM (mip 0, array slice 0;
/// a 3D texture's middle W slice), with one stats.txt line per texture:
/// the guest's debug name (ID3D12Object::SetName), size, DXGI and host
/// format, and per-channel min / max / mean / NaN count. Floats are clamped
/// to [0,1] in the image; the stats carry the real values. The marker is
/// removed once the dump is written. App-agnostic: it reads resources, it
/// never interprets them. The D3D11 counterpart is d3d11_rt_dump.cpp.
///
/// /tmp/vitreo-d3d12-memory.<pid> makes the next Present (checked every 30)
/// log one line of where the GPU memory is (log_memory).

#include "winapi/graphics/d3d12/d3d12_internal.hpp"

#include "graphics/contracts/format_converter.hpp"

#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <sys/stat.h>
#include <unordered_set>
#include <vector>

namespace vitreo::winapi::inline d3d12 {

namespace {

float half_to_float(u16 h) {
    const u32 sign = (h >> 15) & 1u;
    const u32 exponent = (h >> 10) & 0x1Fu;
    const u32 mantissa = h & 0x3FFu;
    float value;
    if (exponent == 0) {
        value = std::ldexp(static_cast<float>(mantissa), -24);
    } else if (exponent == 31) {
        value = mantissa != 0 ? NAN : INFINITY;
    } else {
        value = std::ldexp(static_cast<float>(mantissa | 0x400u),
                           static_cast<int>(exponent) - 25);
    }
    return sign != 0 ? -value : value;
}

/// An unsigned float of @p mantissa_bits with a 5-bit exponent (R11G11B10).
float small_float(u32 bits, u32 mantissa_bits) {
    const u32 exponent = (bits >> mantissa_bits) & 0x1Fu;
    const u32 mantissa = bits & ((1u << mantissa_bits) - 1u);
    if (exponent == 0) {
        return std::ldexp(static_cast<float>(mantissa),
                          -14 - static_cast<int>(mantissa_bits));
    }
    if (exponent == 31) return mantissa != 0 ? NAN : INFINITY;
    return std::ldexp(static_cast<float>(mantissa | (1u << mantissa_bits)),
                      static_cast<int>(exponent) - 15 - static_cast<int>(mantissa_bits));
}

/// A linear value of any range as one a picture can hold: light values of a
/// scene run from thousandths to thousands.
float compress(float v) {
    return v <= 0.0f ? 0.0f : std::log2(1.0f + v * 16.0f) / 16.0f;
}

/// Decode one texel of host format @p format at @p p. False when the
/// format is not decoded here.
bool decode(::vitreo::graphics::PixelFormat format, const u8* p, float t[4],
            int& channels) {
    using PF = ::vitreo::graphics::PixelFormat;
    t[0] = t[1] = t[2] = 0.0f;
    t[3] = 1.0f;
    const auto u8n = [&](int i) { return static_cast<float>(p[i]) / 255.0f; };
    const auto u16v = [&](int i) {
        u16 v;
        std::memcpy(&v, p + i * 2, 2);
        return v;
    };
    const auto f32v = [&](int i) {
        float v;
        std::memcpy(&v, p + i * 4, 4);
        return v;
    };
    switch (format) {
    case PF::RGBA8Unorm:
    case PF::RGBA8Unorm_sRGB:
        for (int i = 0; i < 4; ++i) t[i] = u8n(i);
        channels = 4;
        return true;
    case PF::BGRA8Unorm:
    case PF::BGRA8Unorm_sRGB:
        t[0] = u8n(2);
        t[1] = u8n(1);
        t[2] = u8n(0);
        t[3] = u8n(3);
        channels = 4;
        return true;
    case PF::R8Unorm:
        t[0] = u8n(0);
        channels = 1;
        return true;
    case PF::RG8Unorm:
        t[0] = u8n(0);
        t[1] = u8n(1);
        channels = 2;
        return true;
    case PF::R16Unorm:
        t[0] = static_cast<float>(u16v(0)) / 65535.0f;
        channels = 1;
        return true;
    case PF::RG16Unorm:
        for (int i = 0; i < 2; ++i) t[i] = static_cast<float>(u16v(i)) / 65535.0f;
        channels = 2;
        return true;
    case PF::RGBA16Unorm:
        for (int i = 0; i < 4; ++i) t[i] = static_cast<float>(u16v(i)) / 65535.0f;
        channels = 4;
        return true;
    case PF::R16Float:
        t[0] = half_to_float(u16v(0));
        channels = 1;
        return true;
    case PF::RG16Float:
        for (int i = 0; i < 2; ++i) t[i] = half_to_float(u16v(i));
        channels = 2;
        return true;
    case PF::RGBA16Float:
        for (int i = 0; i < 4; ++i) t[i] = half_to_float(u16v(i));
        channels = 4;
        return true;
    case PF::R32Float:
        t[0] = f32v(0);
        channels = 1;
        return true;
    case PF::RG32Float:
        for (int i = 0; i < 2; ++i) t[i] = f32v(i);
        channels = 2;
        return true;
    case PF::RGBA32Float:
        for (int i = 0; i < 4; ++i) t[i] = f32v(i);
        channels = 4;
        return true;
    case PF::RG11B10Float: {
        u32 v;
        std::memcpy(&v, p, 4);
        t[0] = small_float(v & 0x7FFu, 6);
        t[1] = small_float((v >> 11) & 0x7FFu, 6);
        t[2] = small_float((v >> 22) & 0x3FFu, 5);
        channels = 3;
        return true;
    }
    case PF::RGBA8Uint:
        // Integer texels: the raw values (stats), image as value / 255.
        for (int i = 0; i < 4; ++i) t[i] = static_cast<float>(p[i]) / 255.0f;
        channels = 4;
        return true;
    case PF::R8Uint:
        t[0] = static_cast<float>(p[0]) / 255.0f;
        channels = 1;
        return true;
    case PF::RG8Uint:
        t[0] = static_cast<float>(p[0]) / 255.0f;
        t[1] = static_cast<float>(p[1]) / 255.0f;
        channels = 2;
        return true;
    case PF::R16Uint:
        t[0] = static_cast<float>(u16v(0));
        channels = 1;
        return true;
    case PF::R32Uint: {
        u32 v;
        std::memcpy(&v, p, 4);
        t[0] = static_cast<float>(v);
        channels = 1;
        return true;
    }
    case PF::RGB10A2Unorm: {
        u32 v;
        std::memcpy(&v, p, 4);
        t[0] = static_cast<float>(v & 0x3FFu) / 1023.0f;
        t[1] = static_cast<float>((v >> 10) & 0x3FFu) / 1023.0f;
        t[2] = static_cast<float>((v >> 20) & 0x3FFu) / 1023.0f;
        t[3] = static_cast<float>(v >> 30) / 3.0f;
        channels = 4;
        return true;
    }
    default:
        return false;
    }
}

bool depth_format(::vitreo::graphics::PixelFormat format) {
    using PF = ::vitreo::graphics::PixelFormat;
    return format == PF::D32Float || format == PF::D24Unorm_S8Uint ||
           format == PF::D32Float_S8Uint || format == PF::D16Unorm;
}

std::string ascii_name(const Object& object) {
    const auto it = object.private_data.bytes.find(WKPDID_D3DDEBUGOBJECTNAMEW);
    std::string out;
    if (it == object.private_data.bytes.end()) return out;
    for (usize i = 0; i + 1 < it->second.size(); i += 2) {
        const u16 unit = static_cast<u16>(it->second[i] | (it->second[i + 1] << 8));
        if (unit == 0) break;
        const char c = unit < 0x80 ? static_cast<char>(unit) : '?';
        out.push_back((c == '/' || c == ' ' || c == ':') ? '_' : c);
    }
    return out;
}

/// Per-channel statistics of @p texels (channels values each).
struct Stats {
    float min[4]{INFINITY, INFINITY, INFINITY, INFINITY};
    float max[4]{-INFINITY, -INFINITY, -INFINITY, -INFINITY};
    double sum[4]{};
    u64 nans[4]{};
    u64 count{0};
};

}  // namespace

void Frontend::stage_write_textures(const std::string& dir) {
    std::FILE* out = std::fopen((dir + "/textures.txt").c_str(), "w");
    if (out == nullptr) return;
    m_backend.flush();
    (void)m_backend.wait_idle();
    for (const GuestAddr address : m_stage_textures) {
        const Resource* found = find<Resource>(address, Kind::Resource);
        if (found == nullptr) {
            std::fprintf(out, "res %llx: released\n", static_cast<unsigned long long>(address));
            continue;
        }
        const Resource& r = *found;
        const bool is3d = r.texture3d != nullptr;
        if (!is3d && r.texture == nullptr) continue;
        const auto host = is3d ? r.texture3d->desc().pixel_format : r.texture->desc().pixel_format;
        const u32 w0 = static_cast<u32>(r.desc.width), h0 = r.desc.height;
        const u32 mips = std::max<u32>(1u, r.desc.mip_levels);
        std::fprintf(out, "res %llx %s %ux%u%s%u fmt %u host %u flags 0x%x mips %u\n",
                     static_cast<unsigned long long>(address), ascii_name(r).c_str(), w0, h0,
                     is3d ? "x" : " array ", r.desc.depth_or_array_size, r.desc.format,
                     static_cast<u32>(host), r.desc.flags, mips);
        for (u32 mip = 0; mip < std::min<u32>(mips, 16u); ++mip) {
            const u32 w = std::max(1u, w0 >> mip), h = std::max(1u, h0 >> mip);
            std::vector<float> texels;
            int channels = 0;
            bool read = false;
            if (!is3d && depth_format(host)) {
                std::vector<float> plane(static_cast<usize>(w) * h);
                read = r.texture->readback_depth_stencil_plane(mip, 0, false, plane.data(),
                                                              w * sizeof(float));
                if (!read && host == ::vitreo::graphics::PixelFormat::D32Float) {
                    read = r.texture->readback(mip, plane.data(), w * sizeof(float));
                }
                if (!read && host == ::vitreo::graphics::PixelFormat::D16Unorm) {
                    std::vector<u16> d16(plane.size());
                    read = r.texture->readback(mip, d16.data(), w * sizeof(u16));
                    for (usize i = 0; read && i < d16.size(); ++i) plane[i] = d16[i] / 65535.0f;
                }
                if (read) {
                    channels = 1;
                    texels.resize(plane.size() * 4);
                    for (usize i = 0; i < plane.size(); ++i) texels[i * 4] = plane[i];
                }
            } else {
                const u32 bpp = ::vitreo::graphics::format_table(host).bytes_per_pixel;
                float probe[4];
                u8 zero[16] = {};
                if (bpp != 0 && bpp <= 16 && decode(host, zero, probe, channels)) {
                    const u32 d = is3d ? std::max(1u, r.desc.depth_or_array_size >> mip) : 1u;
                    std::vector<u8> raw(static_cast<usize>(w) * h * bpp);
                    read = is3d ? r.texture3d->readback_w_slice(mip, d / 2, raw.data(), w * bpp)
                                : r.texture->readback(mip, raw.data(), w * bpp);
                    if (read) {
                        texels.resize(static_cast<usize>(w) * h * 4);
                        for (usize i = 0; i < static_cast<usize>(w) * h; ++i) {
                            int c = 0;
                            (void)decode(host, raw.data() + i * bpp, &texels[i * 4], c);
                        }
                    }
                }
            }
            if (!read) {
                std::fprintf(out, "  mip %u %ux%u: not read (format %u)\n", mip, w, h,
                             static_cast<u32>(host));
                break;
            }
            Stats st;
            const usize count = static_cast<usize>(w) * h;
            for (usize i = 0; i < count; ++i) {
                for (int c = 0; c < channels; ++c) {
                    const float v = texels[i * 4 + c];
                    if (std::isnan(v)) { ++st.nans[c]; continue; }
                    st.min[c] = std::min(st.min[c], v);
                    st.max[c] = std::max(st.max[c], v);
                    st.sum[c] += v;
                }
            }
            std::fprintf(out, "  mip %u %ux%u:", mip, w, h);
            for (int c = 0; c < channels; ++c) {
                std::fprintf(out, " c%d[%.4g %.4g mean %.4g nan %llu]", c, st.min[c], st.max[c],
                             st.sum[c] / static_cast<double>(count),
                             static_cast<unsigned long long>(st.nans[c]));
            }
            std::fputc('\n', out);
        }
    }
    std::fclose(out);
}

void Frontend::stage_snapshot(const std::string& label, GuestAddr only) {
    ++m_stage_events;
    const StageFilter& filter = m_stage_filter;
    if (filter.width != 0 &&
        (m_stage_draws.size() < filter.first || m_stage_draws.size() > filter.last)) {
        return;
    }
    if (only != 0 && filter.width != 0) {
        const Resource* target = find<Resource>(only, Kind::Resource);
        if (target == nullptr || target->desc.width != filter.width ||
            target->desc.height != filter.height) {
            return;
        }
    }
    if (m_stage_shots.size() > 600) return;  // bounded: ~4 GB at most
    if (only != 0 && std::find(m_stage_tracked.begin(), m_stage_tracked.end(), only) ==
                         m_stage_tracked.end()) {
        m_stage_tracked.push_back(only);
    }
    for (const GuestAddr address : only != 0 ? std::vector<GuestAddr>{only} : m_stage_tracked) {
        const Resource* found = find<Resource>(address, Kind::Resource);
        if (found == nullptr) continue;
        const auto& resource = *found;
        if (resource.texture == nullptr) continue;
        const auto host = resource.texture->desc().pixel_format;
        float probe[4];
        int channels = 0;
        u8 zero[16] = {};
        if (!decode(host, zero, probe, channels)) continue;
        auto readback = resource.texture->readback_slice_async(0, 0);
        if (!readback) continue;
        char name[160];
        std::snprintf(name, sizeof(name), "ev%04u_%s_tex%llx", m_stage_events, label.c_str(),
                      static_cast<unsigned long long>(resource.address & 0xFFFFFF));
        m_stage_shots.push_back(StageShot{m_stage_executes + 1, name,
                                          static_cast<u32>(resource.desc.width),
                                          resource.desc.height, host, std::move(readback)});
    }
}

void Frontend::maybe_present_dump(GuestAddr buffer, u64 buffer_serial) {
    const std::string marker = "/tmp/vitreo-present-dump." + std::to_string(::getpid());
    struct stat st{};
    if (::stat(marker.c_str(), &st) != 0) return;
    (void)::unlink(marker.c_str());
    Resource* resource = find_serial<Resource>(buffer, buffer_serial, Kind::Resource);
    if (resource == nullptr || !resource->texture) return;
    m_backend.flush();
    (void)m_backend.wait_idle();
    const u32 w = static_cast<u32>(resource->desc.width);
    const u32 h = resource->desc.height;
    const ::vitreo::graphics::PixelFormat host = resource->texture->desc().pixel_format;
    const u32 bpp = ::vitreo::graphics::format_table(host).bytes_per_pixel;
    float probe[4];
    int channels = 0;
    u8 zero[16] = {};
    if (w == 0 || h == 0 || bpp == 0 || bpp > 16 || !decode(host, zero, probe, channels)) return;
    std::vector<u8> raw(static_cast<usize>(w) * h * bpp);
    if (!resource->texture->readback(0, raw.data(), w * bpp)) return;
    static std::atomic<u32> dumps{0};
    const char* home = std::getenv("HOME");
    std::string dir = std::string(home != nullptr ? home : "/tmp") + "/.vitreo";
    ::mkdir(dir.c_str(), 0755);
    dir += "/rt-dump";
    ::mkdir(dir.c_str(), 0755);
    const std::string file = dir + "/present-" + std::to_string(::getpid()) + "-" +
                             std::to_string(dumps.fetch_add(1, std::memory_order_relaxed)) +
                             ".ppm";
    std::FILE* img = std::fopen(file.c_str(), "wb");
    if (img == nullptr) return;
    std::fprintf(img, "P6\n%u %u\n255\n", w, h);
    std::vector<u8> row(static_cast<usize>(w) * 3);
    for (u32 y = 0; y < h; ++y) {
        for (u32 x = 0; x < w; ++x) {
            float t[4] = {};
            int c = 0;
            (void)decode(host, raw.data() + (static_cast<usize>(y) * w + x) * bpp, t, c);
            for (int k = 0; k < 3; ++k) {
                const float v = std::min(std::max(std::isnan(t[k]) ? 1.0f : t[k], 0.0f), 1.0f);
                row[static_cast<usize>(x) * 3 + static_cast<usize>(k)] =
                    static_cast<u8>(v * 255.0f + 0.5f);
            }
        }
        std::fwrite(row.data(), 1, row.size(), img);
    }
    std::fclose(img);
    std::fprintf(stderr, "[d3d12-present-dump] %s\n", file.c_str());
}

namespace {

[[nodiscard]] std::string memory_marker() {
    return "/tmp/vitreo-d3d12-memory." + std::to_string(::getpid());
}

/// What the program holds (ID3D12Heap, committed and placed resources), the
/// memories the frontend keeps for it, and what the device has allocated. The
/// difference between the last two is the backend's own, or held by something
/// that outlived its resource.
void log_memory(Frontend& f) {
    struct Sum {
        u64 count{0};
        u64 bytes{0};
        void add(u64 more) { ++count; bytes += more; }
        [[nodiscard]] unsigned long long mib() const { return bytes >> 20; }
        [[nodiscard]] unsigned long long number() const { return count; }
    };
    Sum heaps, cpu_heaps, buffers, cpu_buffers, textures, placed, memories, unnamed, views, evicted;
    std::map<u64, u64> heap_sizes;
    std::unordered_set<const Memory*> named;
    for (const auto& [address, object] : f.m_objects) {
        if (object->kind == Kind::Heap) {
            const auto& heap = static_cast<const Heap&>(*object);
            if (!heap.memory) continue;
            named.insert(heap.memory.get());
            (heap.memory->cpu_visible ? cpu_heaps : heaps).add(heap.memory->size);
            if (!heap.memory->cpu_visible) ++heap_sizes[heap.memory->size];
            if (heap.residency.load(std::memory_order_relaxed) == 0) evicted.add(heap.memory->size);
        } else if (object->kind == Kind::DescriptorHeap) {
            views.add(static_cast<const DescriptorHeap&>(*object).records.size());
        } else if (object->kind == Kind::Resource) {
            const auto& resource = static_cast<const Resource&>(*object);
            if (resource.memory) named.insert(resource.memory.get());
            u64 own = 0;
            if (resource.placed) {
                placed.add(resource.placed_bytes);
            } else if (resource.memory) {
                own = resource.memory->size;
                (resource.memory->cpu_visible ? cpu_buffers : buffers).add(own);
            } else if (resource.texture || resource.texture3d) {
                const ResourceDescription& d = resource.desc;
                ResourceDesc desc{};
                desc.dimension = d.dimension;
                desc.width = d.width;
                desc.height = d.height;
                desc.depth_or_array_size = static_cast<u16>(d.depth_or_array_size);
                desc.mip_levels = static_cast<u16>(d.mip_levels);
                desc.format = d.format;
                desc.sample_count = d.sample_count;
                desc.sample_quality = d.sample_quality;
                desc.layout = d.layout;
                desc.flags = d.flags;
                own = resource_allocation_info(1, {desc}, {}, f.layout(), nullptr).size;
                textures.add(own);
            }
            if (own != 0 && resource.residency.load(std::memory_order_relaxed) == 0) evicted.add(own);
        }
    }
    for (const auto& [va, memory] : f.m_va_ranges) {
        memories.add(memory->size);
        if (!named.contains(memory)) unnamed.add(memory->size);
    }
    ::vitreo::graphics::BackendVideoMemoryInfo device{};
    (void)f.m_backend.query_video_memory(device);
    std::fprintf(stderr,
                 "[d3d12-memory] heaps %llu/%llu MiB, CPU-visible %llu/%llu MiB; committed: "
                 "textures %llu/%llu MiB, buffers %llu/%llu MiB, CPU-visible %llu/%llu MiB; "
                 "placed %llu/%llu MiB; memories %llu/%llu MiB, without an object %llu/%llu MiB; "
                 "descriptors %llu; evicted %llu/%llu MiB (MakeResident %llu calls/%llu objects, Evict "
                 "%llu/%llu); the device has %llu MiB, budget %llu MiB\n",
                 heaps.number(), heaps.mib(), cpu_heaps.number(), cpu_heaps.mib(),
                 textures.number(), textures.mib(), buffers.number(), buffers.mib(),
                 cpu_buffers.number(), cpu_buffers.mib(), placed.number(), placed.mib(),
                 memories.number(), memories.mib(), unnamed.number(), unnamed.mib(),
                 static_cast<unsigned long long>(views.bytes), evicted.number(), evicted.mib(),
                 static_cast<unsigned long long>(f.m_make_resident_calls.load()),
                 static_cast<unsigned long long>(f.m_make_resident_objects.load()),
                 static_cast<unsigned long long>(f.m_evict_calls.load()),
                 static_cast<unsigned long long>(f.m_evict_objects.load()),
                 static_cast<unsigned long long>(device.current_usage >> 20),
                 static_cast<unsigned long long>(device.budget >> 20));
    std::string sizes;
    for (const auto& [bytes, count] : heap_sizes) {
        sizes += " " + std::to_string(count) + "x" + std::to_string(bytes >> 10) + "K";
    }
    std::fprintf(stderr, "[d3d12-memory] heaps by size:%s\n", sizes.c_str());
}

}  // namespace

bool Frontend::dump_requested() const {
    if (m_stage_capturing) return true;
    static const std::array<std::string, 6> markers = [] {
        const std::string pid = "." + std::to_string(::getpid());
        return std::array<std::string, 6>{
            memory_marker(),
            "/tmp/vitreo-present-dump" + pid, "/tmp/vitreo-d3d12-stage-dump" + pid,
            "/tmp/vitreo-d3d12-stage-dump", "/tmp/vitreo-d3d12-rt-dump" + pid,
            "/tmp/vitreo-d3d12-rt-dump"};
    }();
    return std::any_of(markers.begin(), markers.end(), [](const std::string& marker) {
        struct stat st{};
        return ::stat(marker.c_str(), &st) == 0;
    });
}

void Frontend::maybe_rt_dump() {
    if (m_stage_capturing) {
        // The frame is captured: write it.
        m_stage_capturing = false;
        m_backend.flush();
        const char* home = std::getenv("HOME");
        std::string dir = std::string(home != nullptr ? home : "/tmp") + "/.vitreo/rt-dump";
        ::mkdir(dir.c_str(), 0755);
        dir += "/d3d12-stages-" + std::to_string(::getpid());
        ::mkdir(dir.c_str(), 0755);
        std::FILE* stats = std::fopen((dir + "/stats.txt").c_str(), "w");
        for (usize k = 0; k < m_stage_shots.size(); ++k) {
            StageShot& shot = m_stage_shots[k];
            const u32 bpp = ::vitreo::graphics::format_table(shot.host).bytes_per_pixel;
            std::vector<u8> raw(static_cast<usize>(shot.width) * shot.height * bpp);
            if (!shot.readback->wait() || !shot.readback->read(raw.data(), shot.width * bpp)) {
                if (stats) std::fprintf(stats, "exec %u %s: readback failed\n", shot.execute, shot.name.c_str());
                continue;
            }
            double sum[3]{};
            const u32 step = 2;
            const u32 iw = shot.width / step, ih = shot.height / step;
            char file[512];
            std::snprintf(file, sizeof(file), "%s/e%02u_%03zu_%s_%ux%u.ppm", dir.c_str(),
                          shot.execute, k, shot.name.empty() ? "unnamed" : shot.name.c_str(),
                          shot.width, shot.height);
            std::FILE* img = std::fopen(file, "wb");
            if (img) std::fprintf(img, "P6\n%u %u\n255\n", iw, ih);
            std::vector<u8> row(static_cast<usize>(iw) * 3);
            for (u32 y = 0; y + step <= shot.height; y += step) {
                for (u32 x = 0, o = 0; x + step <= shot.width; x += step, o += 3) {
                    float t[4];
                    int c = 0;
                    (void)decode(shot.host, raw.data() + (static_cast<usize>(y) * shot.width + x) * bpp, t, c);
                    for (int ch = 0; ch < 3; ++ch) {
                        float v = c == 1 ? t[0] : t[ch];
                        if (std::isnan(v)) v = 1.0f;
                        sum[ch] += v;
                        if (m_stage_filter.width != 0) v = compress(v);
                        v = std::min(std::max(v, 0.0f), 1.0f);
                        row[o + ch] = static_cast<u8>(v * 255.0f + 0.5f);
                    }
                }
                if (img) std::fwrite(row.data(), 1, row.size(), img);
            }
            if (img) std::fclose(img);
            const double n = static_cast<double>(iw) * ih;
            if (stats) {
                std::fprintf(stats, "exec %02u shot %03zu %-36s %ux%u host=%u mean %.4g %.4g %.4g\n",
                             shot.execute, k, shot.name.empty() ? "(unnamed)" : shot.name.c_str(),
                             shot.width, shot.height, static_cast<u32>(shot.host), sum[0] / n,
                             sum[1] / n, sum[2] / n);
            }
        }
        if (stats) std::fclose(stats);
        if (std::FILE* draws = std::fopen((dir + "/draws.txt").c_str(), "w")) {
            for (const std::string& line : m_stage_draws) std::fprintf(draws, "%s\n", line.c_str());
            std::fclose(draws);
        }
        m_stage_draws.clear();
        if (std::FILE* binds = std::fopen((dir + "/binds.txt").c_str(), "w")) {
            for (const std::string& line : m_stage_binds) std::fprintf(binds, "%s\n", line.c_str());
            std::fclose(binds);
        }
        m_stage_binds.clear();
        stage_write_textures(dir);
        m_stage_textures.clear();
        ::mkdir((dir + "/msl").c_str(), 0755);
        for (const auto& [digest, texts] : m_stage_msl) {
            static const char* const kStage[3] = {"vs", "ps", "cs"};
            for (int i = 0; i < 3; ++i) {
                if (texts[i].empty()) continue;
                char file[512];
                std::snprintf(file, sizeof(file), "%s/msl/%llx.%s.metal", dir.c_str(),
                              static_cast<unsigned long long>(digest), kStage[i]);
                if (std::FILE* out = std::fopen(file, "w")) {
                    std::fwrite(texts[i].data(), 1, texts[i].size(), out);
                    std::fclose(out);
                }
            }
        }
        m_stage_msl.clear();
        std::fprintf(stderr, "[d3d12-stage-dump] %zu shots over %u executes in %s\n",
                     m_stage_shots.size(), m_stage_executes, dir.c_str());
        m_stage_shots.clear();
    }
    static std::atomic<u32> presents{0};
    if (presents.fetch_add(1, std::memory_order_relaxed) % 30u != 0) return;
    if (::unlink(memory_marker().c_str()) == 0) log_memory(*this);
    {
        const std::string stage_marker =
            "/tmp/vitreo-d3d12-stage-dump." + std::to_string(::getpid());
        struct stat sst{};
        const char* found = ::stat(stage_marker.c_str(), &sst) == 0 ? stage_marker.c_str()
                            : ::stat("/tmp/vitreo-d3d12-stage-dump", &sst) == 0
                                ? "/tmp/vitreo-d3d12-stage-dump"
                                : nullptr;
        if (found != nullptr) {
            m_stage_filter = StageFilter{};
            if (std::FILE* text = std::fopen(found, "r")) {
                StageFilter read;
                if (std::fscanf(text, "%u %u %u %u", &read.width, &read.height, &read.first,
                                &read.last) == 4) {
                    m_stage_filter = read;
                }
                std::fclose(text);
            }
            (void)::unlink(found);
            m_stage_capturing = true;
            m_stage_executes = 0;
            m_stage_events = 0;
            m_stage_tracked.clear();
            m_stage_shots.clear();
            m_stage_draws.clear();
            m_stage_msl.clear();
            m_stage_binds.clear();
            m_stage_textures.clear();
        }
    }
    const std::string pid_marker = "/tmp/vitreo-d3d12-rt-dump." + std::to_string(::getpid());
    const char* marker = nullptr;
    struct stat st{};
    if (::stat(pid_marker.c_str(), &st) == 0) marker = pid_marker.c_str();
    else if (::stat("/tmp/vitreo-d3d12-rt-dump", &st) == 0) marker = "/tmp/vitreo-d3d12-rt-dump";
    if (marker == nullptr) return;
    (void)::unlink(marker);

    static std::atomic<u32> dumps{0};
    const char* home = std::getenv("HOME");
    std::string dir = std::string(home != nullptr ? home : "/tmp") + "/.vitreo";
    ::mkdir(dir.c_str(), 0755);
    dir += "/rt-dump";
    ::mkdir(dir.c_str(), 0755);
    dir += "/d3d12-" + std::to_string(::getpid()) + "-" +
           std::to_string(dumps.fetch_add(1, std::memory_order_relaxed));
    ::mkdir(dir.c_str(), 0755);
    std::FILE* stats = std::fopen((dir + "/stats.txt").c_str(), "w");
    if (stats == nullptr) {
        std::fprintf(stderr, "[d3d12-rt-dump] %s: %s\n", dir.c_str(), std::strerror(errno));
        return;
    }
    // The frame's GPU work, finished.
    m_backend.flush();
    (void)m_backend.wait_idle();

    unsigned index = 0;
    for (const auto& [address, object] : m_objects) {
        if (object->kind != Kind::Resource) continue;
        const auto& resource = static_cast<const Resource&>(*object);
        constexpr u32 kTargetFlags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                     D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                                     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        const bool is3d = resource.texture3d != nullptr;
        // Every 3D texture (sampled volumes too: a volumetric lightmap, a
        // colour-grading LUT); 2D ones only when the GPU writes them.
        if ((resource.desc.flags & kTargetFlags) == 0 && !is3d) continue;
        const u32 w = static_cast<u32>(resource.desc.width);
        const u32 h = resource.desc.height;
        // Small targets too: a 1x1 exposure or a 2x2 reduction holds the
        // value everything else is scaled by.
        if (is3d && (w < 4 || h < 4)) continue;
        if (!is3d && resource.texture == nullptr) continue;
        const ::vitreo::graphics::PixelFormat host =
            is3d ? resource.texture3d->desc().pixel_format : resource.texture->desc().pixel_format;
        const std::string name = ascii_name(resource);
        const u32 n = index++;
        std::vector<float> texels;  // 4 floats per texel
        int channels = 0;
        bool read = false;
        std::string why;
        if (!is3d && depth_format(host)) {
            std::vector<float> plane(static_cast<usize>(w) * h);
            read = resource.texture->readback_depth_stencil_plane(0, 0, false, plane.data(),
                                                                 w * sizeof(float));
            if (!read && host == ::vitreo::graphics::PixelFormat::D32Float) {
                read = resource.texture->readback(0, plane.data(), w * sizeof(float));
            }
            if (!read && host == ::vitreo::graphics::PixelFormat::D16Unorm) {
                // Depth-only 16-bit reads back like a colour format.
                std::vector<u16> d16(static_cast<usize>(w) * h);
                read = resource.texture->readback(0, d16.data(), w * sizeof(u16));
                for (usize i = 0; read && i < d16.size(); ++i) {
                    plane[i] = static_cast<float>(d16[i]) / 65535.0f;
                }
            }
            if (read) {
                texels.resize(plane.size() * 4);
                for (usize i = 0; i < plane.size(); ++i) {
                    texels[i * 4] = plane[i];
                    texels[i * 4 + 3] = 1.0f;
                }
                channels = 1;
            } else {
                why = "depth readback refused";
            }
        } else {
            const u32 bpp = ::vitreo::graphics::format_table(host).bytes_per_pixel;
            float probe[4];
            u8 zero[16] = {};
            if (bpp == 0 || bpp > 16 || !decode(host, zero, probe, channels)) {
                why = "format not decoded";
            } else {
                std::vector<u8> raw(static_cast<usize>(w) * h * bpp);
                read = is3d ? resource.texture3d->readback_w_slice(
                                  0, resource.desc.depth_or_array_size / 2, raw.data(), w * bpp)
                            : resource.texture->readback(0, raw.data(), w * bpp);
                if (read) {
                    texels.resize(static_cast<usize>(w) * h * 4);
                    for (usize i = 0; i < static_cast<usize>(w) * h; ++i) {
                        int c = 0;
                        (void)decode(host, raw.data() + i * bpp, &texels[i * 4], c);
                    }
                } else {
                    why = "readback refused";
                }
            }
        }
        std::fprintf(stats, "%03u %-40s %ux%u%s%u fmt=%u host=%u flags=0x%x",
                     n, name.empty() ? "(unnamed)" : name.c_str(), w, h,
                     is3d ? "x" : "[", resource.desc.depth_or_array_size,
                     resource.desc.format, static_cast<u32>(host), resource.desc.flags);
        if (!is3d) std::fputc(']', stats);
        if (!read) {
            std::fprintf(stats, "  -- %s\n", why.c_str());
            continue;
        }
        Stats s;
        const usize count = static_cast<usize>(w) * h;
        for (usize i = 0; i < count; ++i) {
            for (int c = 0; c < channels; ++c) {
                const float v = texels[i * 4 + c];
                if (std::isnan(v)) {
                    ++s.nans[c];
                    continue;
                }
                s.min[c] = std::min(s.min[c], v);
                s.max[c] = std::max(s.max[c], v);
                s.sum[c] += v;
            }
        }
        if (count <= 4) {
            std::fprintf(stats, "  texels");
            for (usize i = 0; i < count; ++i) {
                std::fprintf(stats, " (%.6g %.6g %.6g %.6g)", texels[i * 4], texels[i * 4 + 1],
                             texels[i * 4 + 2], texels[i * 4 + 3]);
            }
        }
        for (int c = 0; c < channels; ++c) {
            std::fprintf(stats, "  c%d[%.4g %.4g mean %.4g nan %llu]", c, s.min[c], s.max[c],
                         s.sum[c] / static_cast<double>(count - s.nans[c] > 0 ? count - s.nans[c] : 1),
                         static_cast<unsigned long long>(s.nans[c]));
        }
        std::fputc('\n', stats);
        // The image: every step-th texel, at most 2048 on a side.
        const u32 step = (std::max(w, h) + 2047u) / 2048u;
        const u32 iw = (w + step - 1) / step;
        const u32 ih = (h + step - 1) / step;
        char file[512];
        std::snprintf(file, sizeof(file), "%s/%03u_%s_%ux%u.ppm", dir.c_str(), n,
                      name.empty() ? "unnamed" : name.substr(0, 80).c_str(), w, h);
        std::FILE* img = std::fopen(file, "wb");
        if (img == nullptr) continue;
        std::fprintf(img, "P6\n%u %u\n255\n", iw, ih);
        std::vector<u8> row(static_cast<usize>(iw) * 3);
        for (u32 y = 0; y < h; y += step) {
            for (u32 x = 0, o = 0; x < w; x += step, o += 3) {
                const float* t = &texels[(static_cast<usize>(y) * w + x) * 4];
                for (int c = 0; c < 3; ++c) {
                    float v = channels == 1 ? t[0] : t[c];
                    if (std::isnan(v)) v = 1.0f;
                    v = std::min(std::max(v, 0.0f), 1.0f);
                    row[o + c] = static_cast<u8>(v * 255.0f + 0.5f);
                }
            }
            std::fwrite(row.data(), 1, row.size(), img);
        }
        std::fclose(img);
    }
    // Colour arrays and cubes: every slice of every mip level in stats.txt,
    // and one picture with six slices (a cube's faces) in a row, taken from
    // the first level that is at most 256 wide.
    std::fprintf(stats, "\n-- arrays: slice, mip, mean of each channel, max, NaN and infinite texels\n");
    for (const auto& [address, object] : m_objects) {
        if (object->kind != Kind::Resource) continue;
        const auto& resource = static_cast<const Resource&>(*object);
        const u32 slices = resource.desc.depth_or_array_size;
        if (resource.texture == nullptr || resource.texture3d != nullptr || slices < 2) continue;
        if ((resource.desc.flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) == 0) {
            continue;
        }
        const auto host = resource.texture->desc().pixel_format;
        const u32 bpp = ::vitreo::graphics::format_table(host).bytes_per_pixel;
        float probe[4];
        int channels = 0;
        const u8 zero[16] = {};
        if (depth_format(host) || bpp == 0 || bpp > 16 || !decode(host, zero, probe, channels)) {
            continue;
        }
        const u32 w0 = static_cast<u32>(resource.desc.width), h0 = resource.desc.height;
        const u32 mips = std::max<u32>(1u, resource.desc.mip_levels);
        u32 shown = 0;
        while (shown + 1u < mips && (w0 >> shown) > 256u) ++shown;
        const u32 pw = std::max(1u, w0 >> shown), ph = std::max(1u, h0 >> shown);
        const u32 rows = (slices + 5u) / 6u;
        std::vector<u8> atlas(static_cast<usize>(pw) * 6u * ph * rows * 3u);
        for (u32 slice = 0; slice < slices; ++slice) {
            for (u32 mip = 0; mip < mips; ++mip) {
                const u32 w = std::max(1u, w0 >> mip), h = std::max(1u, h0 >> mip);
                std::vector<u8> raw(static_cast<usize>(w) * h * bpp);
                if (!resource.texture->readback_slice(mip, slice, raw.data(), w * bpp)) break;
                double sum[3]{};
                float most = 0.0f;
                u32 nans = 0, infinite = 0;
                for (usize i = 0; i < static_cast<usize>(w) * h; ++i) {
                    float t[4];
                    int c = 0;
                    (void)decode(host, raw.data() + i * bpp, t, c);
                    for (int ch = 0; ch < 3; ++ch) {
                        float v = c == 1 ? t[0] : t[ch];
                        if (std::isnan(v)) {
                            ++nans;
                            continue;
                        }
                        if (std::isinf(v)) {
                            ++infinite;
                            continue;
                        }
                        sum[ch] += v;
                        most = std::max(most, v);
                        if (mip == shown) {
                            const usize x = (slice % 6u) * pw + i % w, y = (slice / 6u) * ph + i / w;
                            atlas[(y * pw * 6u + x) * 3u + static_cast<usize>(ch)] = static_cast<u8>(
                                std::min(std::max(compress(v), 0.0f), 1.0f) * 255.0f + 0.5f);
                        }
                    }
                }
                const double n = static_cast<double>(w) * h;
                std::fprintf(stats, "array %llx %ux%u fmt %u slice %u mip %u mean %.4g %.4g %.4g max %.4g nan %u inf %u\n",
                             static_cast<unsigned long long>(address), w0, h0, resource.desc.format,
                             slice, mip, sum[0] / n, sum[1] / n, sum[2] / n, most, nans, infinite);
            }
        }
        char file[512];
        std::snprintf(file, sizeof(file), "%s/array_%llx_%ux%u_mip%u.ppm", dir.c_str(),
                      static_cast<unsigned long long>(address), w0, h0, shown);
        if (std::FILE* img = std::fopen(file, "wb")) {
            std::fprintf(img, "P6\n%u %u\n255\n", pw * 6u, ph * rows);
            std::fwrite(atlas.data(), 1, atlas.size(), img);
            std::fclose(img);
        }
    }
    // Named UAV buffers: how much of each the frame left non-zero (a light
    // list a compute pass builds, a counter), as 32-bit words.
    std::fprintf(stats, "\n-- named UAV buffers: bytes, non-zero words, max word, first words\n");
    for (const auto& [address, object] : m_objects) {
        if (object->kind != Kind::Resource) continue;
        const auto& resource = static_cast<const Resource&>(*object);
        if (!resource.is_buffer() ||
            (resource.desc.flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0) {
            continue;
        }
        const std::string name = ascii_name(resource);
        if (name.empty()) continue;
        ::vitreo::graphics::BackendBuffer* buffer = resource.buffer();
        const u64 bytes = std::min<u64>(resource.desc.width, u64{256} << 20);
        if (buffer == nullptr || bytes < 4) continue;
        std::vector<u32> words(static_cast<usize>(bytes / 4));
        const usize offset = resource.tiled_buffer ? 0 : static_cast<usize>(resource.offset);
        if (!buffer->read(offset, words.data(), words.size() * 4)) {
            std::fprintf(stats, "%-44s %llu  -- read refused\n", name.c_str(),
                         static_cast<unsigned long long>(resource.desc.width));
            continue;
        }
        u64 nonzero = 0;
        u32 max_word = 0;
        for (u32 w : words) {
            if (w != 0) ++nonzero;
            max_word = std::max(max_word, w);
        }
        std::fprintf(stats, "%-44s %llu  nonzero %llu/%zu  max 0x%x  first", name.c_str(),
                     static_cast<unsigned long long>(resource.desc.width),
                     static_cast<unsigned long long>(nonzero), words.size(), max_word);
        for (usize i = 0; i < std::min<usize>(8, words.size()); ++i) {
            std::fprintf(stats, " %x", words[i]);
        }
        std::fputc('\n', stats);
    }
    std::fclose(stats);
    std::fprintf(stderr, "[d3d12-rt-dump] %u textures in %s\n", index, dir.c_str());
}

}  // namespace vitreo::winapi::d3d12
