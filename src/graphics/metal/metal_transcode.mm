// SPDX-License-Identifier: LGPL-2.1-only

/// @file metal_transcode.mm
/// @brief GPU-timeline transcoding between a guest texel encoding and the
/// storage the backend keeps for it (format_422.hpp: DXGI R8G8_B8G8 /
/// G8R8_G8B8 held as decoded RGBA8).
///
/// Buffer to buffer only: a copy into a texture decodes the guest blocks into
/// a scratch buffer of storage texels that the ordinary blit then uploads; a
/// copy out of one blits into scratch and encodes from there. Both are
/// recorded in command order with the copies around them.

#import <Metal/Metal.h>

#include "graphics/metal/metal_internal_pipeline.hpp"
#include "graphics/metal/metal_transcode.hpp"

#include "graphics/contracts/format_422.hpp"
#include "graphics/contracts/format_emulated.hpp"
#include "graphics/metal/metal_device.hpp"
#include "graphics/metal/metal_submit_queue.hpp"

#include <cstdio>
#include <cstring>
#include <mutex>

namespace vitreo::graphics {

namespace {

const char* const kTranscodeSource = R"MSL(
#include <metal_stdlib>
using namespace metal;
struct Args {
    uint blocks; uint width; uint height; uint depth;
    uint in_row; uint in_slice; uint out_row; uint out_slice;
    uint in_offset; uint out_offset; uint decode; uint pad0;
    uint r; uint g0; uint b; uint g1;
};
kernel void transcode_422(constant Args& a [[buffer(0)]],
                          const device uchar* src [[buffer(1)]],
                          device uchar* dst [[buffer(2)]],
                          uint3 gid [[thread_position_in_grid]]) {
    if (gid.x >= a.blocks || gid.y >= a.height || gid.z >= a.depth) return;
    const uint px = gid.x * 2u;
    if (a.decode != 0u) {
        const device uchar* blk =
            src + a.in_offset + gid.z * a.in_slice + gid.y * a.in_row + gid.x * 4u;
        device uchar* out =
            dst + a.out_offset + gid.z * a.out_slice + gid.y * a.out_row + px * 4u;
        const uchar r = blk[a.r], g0 = blk[a.g0], b = blk[a.b], g1 = blk[a.g1];
        out[0] = r; out[1] = g0; out[2] = b; out[3] = g1;
        if (px + 1u < a.width) { out[4] = r; out[5] = g1; out[6] = b; out[7] = g0; }
        return;
    }
    const device uchar* in =
        src + a.in_offset + gid.z * a.in_slice + gid.y * a.in_row + px * 4u;
    device uchar* blk =
        dst + a.out_offset + gid.z * a.out_slice + gid.y * a.out_row + gid.x * 4u;
    blk[a.r] = in[0]; blk[a.g0] = in[1]; blk[a.b] = in[2]; blk[a.g1] = in[3];
}
)MSL";

struct Args {
    u32 blocks, width, height, depth;
    u32 in_row, in_slice, out_row, out_slice;
    u32 in_offset, out_offset, decode, pad0;
    u32 r, g0, b, g1;
};

class TranscodePrograms {
public:
    static TranscodePrograms& instance() {
        static TranscodePrograms* programs = new TranscodePrograms();
        return *programs;
    }
    void* pipeline(void* device) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_pipeline != nullptr || m_failed) return m_pipeline;
        @autoreleasepool {
            NSError* error = nil;
            id<MTLLibrary> library = [(__bridge id<MTLDevice>)device
                newLibraryWithSource:[NSString stringWithUTF8String:kTranscodeSource]
                             options:nil
                               error:&error];
            id<MTLFunction> fn =
                library != nil ? [library newFunctionWithName:@"transcode_422"] : nil;
            id<MTLComputePipelineState> pso =
                fn != nil ? new_internal_compute_pipeline((__bridge id<MTLDevice>)device, fn, &error)
                          : nil;
            if (pso == nil) {
                m_failed = true;
                std::fprintf(stderr,
                             "[metal] 4:2:2 transcode kernel did not compile: %s\n",
                             error ? error.localizedDescription.UTF8String : "unknown");
                return nullptr;
            }
            m_pipeline = (__bridge_retained void*)pso;
        }
        return m_pipeline;
    }

private:
    std::mutex m_mutex;
    void* m_pipeline{nullptr};
    bool m_failed{false};
};


const char* const kEmulatedSource = R"MSL(
#include <metal_stdlib>
using namespace metal;
struct Args {
    uint width; uint height; uint depth; uint codec;
    uint in_row; uint in_slice; uint out_row; uint out_slice;
    uint guest_bytes; uint comp_bytes; uint channels; uint swap_rb;
    uint is_signed; uint normalized; uint alpha; uint store_bytes;
    uint store_channels; uint decode; uint pad0; uint pad1;
};
inline uint ld(const device uchar* p, uint n) {
    uint v = 0u;
    for (uint i = 0u; i < n; ++i) v |= uint(p[i]) << (8u * i);
    return v;
}
inline void st(device uchar* p, uint n, uint v) {
    for (uint i = 0u; i < n; ++i) p[i] = uchar(v >> (8u * i));
}
inline int sext(uint v, uint bits) { return int(v << (32u - bits)) >> (32u - bits); }
inline float load_store_component(const device uchar* p, uint bytes) {
    return bytes == 2u ? float(as_type<half>(ushort(ld(p, 2u)))) : as_type<float>(ld(p, 4u));
}
inline void store_float_component(device uchar* p, uint bytes, float x) {
    if (bytes == 2u) st(p, 2u, uint(as_type<ushort>(half(x))));
    else st(p, 4u, as_type<uint>(x));
}
kernel void transcode_emulated(constant Args& a [[buffer(0)]],
                               const device uchar* src [[buffer(1)]],
                               device uchar* dst [[buffer(2)]],
                               uint3 gid [[thread_position_in_grid]]) {
    if (gid.x >= a.width || gid.y >= a.height || gid.z >= a.depth) return;
    const uint in_t = a.decode != 0u ? a.guest_bytes : a.store_bytes;
    const uint out_t = a.decode != 0u ? a.store_bytes : a.guest_bytes;
    const device uchar* in = src + gid.z * a.in_slice + gid.y * a.in_row + gid.x * in_t;
    device uchar* out = dst + gid.z * a.out_slice + gid.y * a.out_row + gid.x * out_t;
    switch (a.codec) {
    case 1u: {  // ExpandRgb: storage components are the guest's width.
        const uint c = a.comp_bytes;
        uint r = ld(in, c), g = ld(in + c, c), b = ld(in + 2u * c, c);
        if (a.swap_rb != 0u) { const uint t = r; r = b; b = t; }
        st(out, c, r); st(out + c, c, g); st(out + 2u * c, c, b);
        if (a.decode != 0u) st(out + 3u * c, c, a.alpha);
        break;
    }
    case 2u: {  // SwapRb32
        const uint v = ld(in, 4u);
        st(out, 4u, (v & 0xFF00FF00u) | ((v & 0xFFu) << 16) | ((v >> 16) & 0xFFu));
        break;
    }
    case 3u: {  // Swap565
        const uint v = ld(in, 2u);
        st(out, 2u, ((v & 0x1Fu) << 11) | (v & 0x7E0u) | ((v >> 11) & 0x1Fu));
        break;
    }
    case 4u: {  // Swap5551
        const uint v = ld(in, 2u);
        st(out, 2u, (v & 0x07C1u) | ((v & 0x3Eu) << 10) | ((v >> 10) & 0x3Eu));
        break;
    }
    case 5u: {  // Swap4444
        const uint v = ld(in, 2u);
        st(out, 2u, (v & 0x0F0Fu) | ((v & 0xF0u) << 8) | ((v >> 8) & 0xF0u));
        break;
    }
    case 6u: {  // Swap2101010
        const uint v = ld(in, 4u);
        st(out, 4u, (v & 0xC00FFC00u) | ((v & 0x3FFu) << 20) | ((v >> 20) & 0x3FFu));
        break;
    }
    case 7u: {  // R4G4 <-> RG8
        if (a.decode != 0u) {
            const uint v = in[0];
            out[0] = uchar((v >> 4) * 17u);
            out[1] = uchar((v & 15u) * 17u);
        } else {
            const uint r = (uint(in[0]) * 15u + 127u) / 255u;
            const uint g = (uint(in[1]) * 15u + 127u) / 255u;
            out[0] = uchar((r << 4) | g);
        }
        break;
    }
    case 8u: {  // Signed2101010 <-> 16-bit snorm / sint
        if (a.decode != 0u) {
            const uint v = ld(in, 4u);
            const int f0 = sext(v & 0x3FFu, 10u), f1 = sext((v >> 10) & 0x3FFu, 10u);
            const int f2 = sext((v >> 20) & 0x3FFu, 10u), fa = sext(v >> 30, 2u);
            const int comp[4] = {a.swap_rb != 0u ? f2 : f0, f1, a.swap_rb != 0u ? f0 : f2, fa};
            for (uint i = 0u; i < 4u; ++i) {
                int o = comp[i];
                if (a.normalized != 0u) {
                    const float scale = i == 3u ? 1.0f : 511.0f;
                    o = int(rint(max(float(comp[i]) / scale, -1.0f) * 32767.0f));
                }
                st(out + 2u * i, 2u, uint(o) & 0xFFFFu);
            }
        } else {
            int comp[4];
            for (uint i = 0u; i < 4u; ++i) {
                const int s = sext(ld(in + 2u * i, 2u), 16u);
                const int lo = i == 3u ? -2 : -512, hi = i == 3u ? 1 : 511;
                if (a.normalized != 0u) {
                    const float scale = i == 3u ? 1.0f : 511.0f;
                    comp[i] = int(rint(clamp(float(s) / 32767.0f, -1.0f, 1.0f) * scale));
                } else {
                    comp[i] = clamp(s, lo, hi);
                }
            }
            const int f0 = a.swap_rb != 0u ? comp[2] : comp[0];
            const int f2 = a.swap_rb != 0u ? comp[0] : comp[2];
            st(out, 4u, (uint(f0) & 0x3FFu) | ((uint(comp[1]) & 0x3FFu) << 10) |
                        ((uint(f2) & 0x3FFu) << 20) | ((uint(comp[3]) & 3u) << 30));
        }
        break;
    }
    case 9u: {  // Scaled: integers <-> half/float storage
        const uint sc = a.store_bytes / a.store_channels;
        if (a.decode != 0u) {
            float comp[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            if (a.comp_bytes == 0u) {
                const uint v = ld(in, 4u);
                const uint f[4] = {v & 0x3FFu, (v >> 10) & 0x3FFu, (v >> 20) & 0x3FFu, v >> 30};
                for (uint i = 0u; i < 4u; ++i) {
                    const uint bits = i == 3u ? 2u : 10u;
                    comp[i] = a.is_signed != 0u ? float(sext(f[i], bits)) : float(f[i]);
                }
            } else {
                for (uint i = 0u; i < a.channels; ++i) {
                    const uint raw = ld(in + i * a.comp_bytes, a.comp_bytes);
                    comp[i] = a.is_signed != 0u ? float(sext(raw, a.comp_bytes * 8u)) : float(raw);
                }
            }
            if (a.swap_rb != 0u) { const float t = comp[0]; comp[0] = comp[2]; comp[2] = t; }
            for (uint i = 0u; i < a.store_channels; ++i) {
                if (i >= a.channels) st(out + i * sc, sc, a.alpha);
                else store_float_component(out + i * sc, sc, comp[i]);
            }
        } else {
            float comp[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            for (uint i = 0u; i < a.store_channels && i < 4u; ++i) comp[i] = load_store_component(in + i * sc, sc);
            if (a.swap_rb != 0u) { const float t = comp[0]; comp[0] = comp[2]; comp[2] = t; }
            if (a.comp_bytes == 0u) {
                uint v = 0u;
                for (uint i = 0u; i < 4u; ++i) {
                    const uint bits = i == 3u ? 2u : 10u;
                    const float hi = a.is_signed != 0u ? float((1u << (bits - 1u)) - 1u) : float((1u << bits) - 1u);
                    const float lo = a.is_signed != 0u ? -float(1u << (bits - 1u)) : 0.0f;
                    const int q = int(rint(clamp(comp[i], lo, hi)));
                    v |= (uint(q) & ((1u << bits) - 1u)) << (i * 10u);
                }
                st(out, 4u, v);
            } else {
                const uint bits = a.comp_bytes * 8u;
                const float hi = a.is_signed != 0u ? float((1u << (bits - 1u)) - 1u) : float((1u << bits) - 1u);
                const float lo = a.is_signed != 0u ? -float(1u << (bits - 1u)) : 0.0f;
                for (uint i = 0u; i < a.channels; ++i) {
                    st(out + i * a.comp_bytes, a.comp_bytes, uint(int(rint(clamp(comp[i], lo, hi)))));
                }
            }
        }
        break;
    }
    default:
        break;
    }
}
)MSL";

struct EmulatedArgs {
    u32 width, height, depth, codec;
    u32 in_row, in_slice, out_row, out_slice;
    u32 guest_bytes, comp_bytes, channels, swap_rb;
    u32 is_signed, normalized, alpha, store_bytes;
    u32 store_channels, decode, pad0, pad1;
};

void* emulated_pipeline(void* device) {
    static std::mutex mutex;
    static void* pipeline = nullptr;
    static bool failed = false;
    std::lock_guard<std::mutex> lock(mutex);
    if (pipeline != nullptr || failed) return pipeline;
    @autoreleasepool {
        NSError* error = nil;
        id<MTLLibrary> library = [(__bridge id<MTLDevice>)device
            newLibraryWithSource:[NSString stringWithUTF8String:kEmulatedSource]
                         options:nil
                           error:&error];
        id<MTLFunction> fn = library != nil ? [library newFunctionWithName:@"transcode_emulated"] : nil;
        id<MTLComputePipelineState> pso =
            fn != nil ? new_internal_compute_pipeline((__bridge id<MTLDevice>)device, fn, &error) : nil;
        if (pso == nil) {
            failed = true;
            std::fprintf(stderr, "[metal] emulated-format transcode kernel did not compile: %s\n",
                         error ? error.localizedDescription.UTF8String : "unknown");
            return nullptr;
        }
        pipeline = (__bridge_retained void*)pso;
    }
    return pipeline;
}

}  // namespace

bool record_transcode_422(PixelFormat format, bool decode, void* src, usize src_offset,
                          void* dst, usize dst_offset, const Transcode422Region& region) {
    void* device = MetalDevice::instance().device_ptr();
    if (device == nullptr || src == nullptr || dst == nullptr || !is_422_storage(format) ||
        region.width == 0 || region.height == 0 || region.depth == 0) {
        return false;
    }
    const u64 limits[] = {region.in_row, region.in_slice, region.out_row, region.out_slice};
    for (const u64 v : limits) {
        if (v > UINT32_MAX) return false;
    }
    void* pipeline = TranscodePrograms::instance().pipeline(device);
    if (pipeline == nullptr) return false;
    const Block422Layout l = block_422_layout(format);
    Args args{};
    args.blocks = (region.width + 1u) / 2u;
    args.width = region.width;
    args.height = region.height;
    args.depth = region.depth;
    args.in_row = static_cast<u32>(region.in_row);
    args.in_slice = static_cast<u32>(region.in_slice);
    args.out_row = static_cast<u32>(region.out_row);
    args.out_slice = static_cast<u32>(region.out_slice);
    args.decode = decode ? 1u : 0u;
    args.r = l.r;
    args.g0 = l.g0;
    args.b = l.b;
    args.g1 = l.g1;
    CsCompute compute{};
    compute.pipeline = pipeline;
    compute.buffers[1] = src;
    compute.buffer_off[1] = src_offset;
    compute.buffers[2] = dst;
    compute.buffer_off[2] = dst_offset;
    compute.constants.resize(sizeof(args));
    std::memcpy(compute.constants.data(), &args, sizeof(args));
    compute.tx = 8;
    compute.ty = 8;
    compute.tz = 1;
    compute.gx = (args.blocks + 7u) / 8u;
    compute.gy = (region.height + 7u) / 8u;
    compute.gz = region.depth;
    MetalSubmitQueue::instance().record_compute(std::move(compute));
    return true;
}

bool record_transcode_emulated(PixelFormat format, bool decode, void* src, usize src_offset,
                               void* dst, usize dst_offset, const Transcode422Region& region) {
    void* device = MetalDevice::instance().device_ptr();
    const EmulatedFormat e = emulated_format(format);
    if (device == nullptr || src == nullptr || dst == nullptr || e.codec == EmulatedCodec::None ||
        region.width == 0 || region.height == 0 || region.depth == 0) {
        return false;
    }
    const u64 limits[] = {region.in_row, region.in_slice, region.out_row, region.out_slice};
    for (const u64 v : limits) {
        if (v > UINT32_MAX) return false;
    }
    void* pipeline = emulated_pipeline(device);
    if (pipeline == nullptr) return false;
    EmulatedArgs args{};
    args.width = region.width;
    args.height = region.height;
    args.depth = region.depth;
    args.codec = static_cast<u32>(e.codec);
    args.in_row = static_cast<u32>(region.in_row);
    args.in_slice = static_cast<u32>(region.in_slice);
    args.out_row = static_cast<u32>(region.out_row);
    args.out_slice = static_cast<u32>(region.out_slice);
    args.guest_bytes = e.guest_bytes;
    args.comp_bytes = e.comp_bytes;
    args.channels = e.channels;
    args.swap_rb = e.swap_rb ? 1u : 0u;
    args.is_signed = e.is_signed ? 1u : 0u;
    args.normalized = e.normalized ? 1u : 0u;
    args.alpha = e.alpha;
    args.store_bytes = e.store_bytes;
    args.store_channels = e.store_channels;
    args.decode = decode ? 1u : 0u;
    CsCompute compute{};
    compute.pipeline = pipeline;
    compute.buffers[1] = src;
    compute.buffer_off[1] = src_offset;
    compute.buffers[2] = dst;
    compute.buffer_off[2] = dst_offset;
    compute.constants.resize(sizeof(args));
    std::memcpy(compute.constants.data(), &args, sizeof(args));
    compute.tx = 8;
    compute.ty = 8;
    compute.tz = 1;
    compute.gx = (region.width + 7u) / 8u;
    compute.gy = (region.height + 7u) / 8u;
    compute.gz = region.depth;
    MetalSubmitQueue::instance().record_compute(std::move(compute));
    return true;
}

}  // namespace vitreo::graphics
