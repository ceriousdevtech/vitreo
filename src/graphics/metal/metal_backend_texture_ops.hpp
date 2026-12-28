// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file metal_backend_texture_ops.hpp
/// @brief CPU uploads and texel fills recorded on the submit queue
///
/// Private to vitreo_graphics_metal, split out of metal_device.mm: included
/// only by that target's .mm files, after <Metal/Metal.h> (the layering
/// check keeps Apple framework imports out of headers).

#include <vitreo/common.hpp>
#include "graphics/contracts/format_converter.hpp"
#include "graphics/metal/graphics_metal_switches.hpp"
#include "graphics/metal/metal_device.hpp"
#include "graphics/metal/metal_submit_queue.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <utility>

namespace vitreo::graphics {

/// Texel rows per row of upload data: the compressed block height
/// (compressed_block_extent), 1 for uncompressed formats. A distinct type so a
/// bare bool cannot convert into it.
struct BlockHeight {
    unsigned rows{1};
};

/// Copy CPU pixels into a Private MTLTexture. `replaceRegion:` cannot target
/// Private storage; a Shared staging buffer plus a blit is the Metal contract.
/// The recorded upload op retains staging until it executes, so this need not
/// wait.
[[nodiscard]] inline bool blit_cpu_to_texture(void* command_queue, void* texture_handle,
                                              unsigned mip, unsigned slice,
                                              const void* data, usize row_pitch,
                                              unsigned width, unsigned height,
                                              unsigned depth, unsigned dest_x,
                                              unsigned dest_y,
                                              usize slice_pitch, BlockHeight block,
                                              unsigned dest_z = 0) {
    if (command_queue == nullptr || texture_handle == nullptr ||
        data == nullptr || row_pitch == 0 || width == 0 || height == 0 ||
        depth == 0) {
        return false;
    }
    if (block.rows == 0) return false;
    const usize rows = (static_cast<usize>(height) + block.rows - 1u) / block.rows;
    if (rows == 0) return false;
    const usize transfer_pitch = (row_pitch + 255u) & ~usize{255u};
    if (transfer_pitch == 0 || transfer_pitch > SIZE_MAX / rows) return false;
    const usize transfer_slice = transfer_pitch * rows;
    if (transfer_slice > SIZE_MAX / depth) return false;
    const usize staging_len = transfer_slice * depth;
    const usize src_slice =
        slice_pitch != 0 ? slice_pitch : row_pitch * rows;

    id<MTLCommandQueue> queue = (__bridge id<MTLCommandQueue>)command_queue;
    id<MTLTexture> texture = (__bridge id<MTLTexture>)texture_handle;
    if (queue == nil || texture == nil || queue.device == nil) return false;

    @autoreleasepool {
        id<MTLBuffer> staging =
            [queue.device newBufferWithLength:staging_len
                                      options:MTLResourceStorageModeShared];
        if (staging == nil) return false;
        auto* dest = static_cast<u8*>([staging contents]);
        const auto* src = static_cast<const u8*>(data);
        for (unsigned z = 0; z < depth; ++z) {
            for (usize y = 0; y < rows; ++y) {
                std::memcpy(dest + static_cast<usize>(z) * transfer_slice +
                                y * transfer_pitch,
                            src + static_cast<usize>(z) * src_slice +
                                y * row_pitch,
                            row_pitch);
            }
        }
        // Learn, ID3D11DeviceContext::UpdateSubresource: the update is
        // ordered in the command stream, so a draw recorded before it must
        // still sample the old texels. Committing a blit here ran it ahead
        // of every draw the submit queue had recorded but not yet committed
        // (measured with tools/oracle_probe/d3d11_upload_order_probe.c: the
        // first draw showed the new upload). Record the blit on the queue
        // instead; the op retains the staging buffer until it has executed.
        MetalSubmitQueue::instance().record_upload_texture(
            (__bridge void*)staging, (__bridge void*)texture,
            transfer_pitch, transfer_slice, width, height, depth, mip,
            slice, dest_x, dest_y, dest_z);
        return true;
    }
    return true;
}

/// The unsigned-integer format whose texel is `texel_bytes` long: a view in
/// it stores any texel's bits verbatim.
[[nodiscard]] inline PixelFormat uint_view_format(unsigned texel_bytes) {
    switch (texel_bytes) {
    case 1: return PixelFormat::R8Uint;
    case 2: return PixelFormat::R16Uint;
    case 4: return PixelFormat::R32Uint;
    case 8: return PixelFormat::RG32Uint;
    case 16: return PixelFormat::RGBA32Uint;
    default: return PixelFormat::Unknown;
    }
}

/// The channel kind of a typed fill kernel (MetalDevice::fill_typed_pipeline).
enum class TypedFillKind : unsigned { Float = 0, Uint = 1, Sint = 2 };

/// How a Metal colour format stores its channels, for a typed fill: a UAV
/// clear of a texture made without PixelFormatView writes through a view of
/// its own format (no reinterpretation, so lossless compression stays on).
struct TypedFillFormat {
    enum class Encoding : u8 {
        None, Unorm, Snorm, Half, Single, Uint, Sint,
        Packed1010102Unorm, Packed1010102Uint, Packed111110Float,
    };
    Encoding encoding{Encoding::None};
    u8 channels{0};
    u8 channel_bits{0};  // 0 for the packed encodings
    bool bgra{false};    // storage order B, G, R, A
    [[nodiscard]] unsigned texel_bytes() const noexcept {
        if (encoding == Encoding::None) return 0;
        return channel_bits == 0 ? 4u : channels * channel_bits / 8u;
    }
};

/// The typed-fill description of a Metal colour format, Encoding::None for
/// formats the typed fill does not cover (sRGB: a typed store would encode;
/// packed 16-bit, shared-exponent, compressed, depth). A UAV texture in an
/// uncovered format keeps PixelFormatView and the unsigned-view clear.
[[nodiscard]] inline TypedFillFormat typed_fill_format(u32 mtl_format) {
    using E = TypedFillFormat::Encoding;
    switch (static_cast<MTLPixelFormat>(mtl_format)) {
    case MTLPixelFormatR8Unorm: return {E::Unorm, 1, 8};
    case MTLPixelFormatRG8Unorm: return {E::Unorm, 2, 8};
    case MTLPixelFormatRGBA8Unorm: return {E::Unorm, 4, 8};
    case MTLPixelFormatBGRA8Unorm: return {E::Unorm, 4, 8, true};
    case MTLPixelFormatR16Unorm: return {E::Unorm, 1, 16};
    case MTLPixelFormatRG16Unorm: return {E::Unorm, 2, 16};
    case MTLPixelFormatRGBA16Unorm: return {E::Unorm, 4, 16};
    case MTLPixelFormatR8Snorm: return {E::Snorm, 1, 8};
    case MTLPixelFormatRG8Snorm: return {E::Snorm, 2, 8};
    case MTLPixelFormatRGBA8Snorm: return {E::Snorm, 4, 8};
    case MTLPixelFormatR16Snorm: return {E::Snorm, 1, 16};
    case MTLPixelFormatRG16Snorm: return {E::Snorm, 2, 16};
    case MTLPixelFormatRGBA16Snorm: return {E::Snorm, 4, 16};
    case MTLPixelFormatR16Float: return {E::Half, 1, 16};
    case MTLPixelFormatRG16Float: return {E::Half, 2, 16};
    case MTLPixelFormatRGBA16Float: return {E::Half, 4, 16};
    case MTLPixelFormatR32Float: return {E::Single, 1, 32};
    case MTLPixelFormatRG32Float: return {E::Single, 2, 32};
    case MTLPixelFormatRGBA32Float: return {E::Single, 4, 32};
    case MTLPixelFormatR8Uint: return {E::Uint, 1, 8};
    case MTLPixelFormatRG8Uint: return {E::Uint, 2, 8};
    case MTLPixelFormatRGBA8Uint: return {E::Uint, 4, 8};
    case MTLPixelFormatR16Uint: return {E::Uint, 1, 16};
    case MTLPixelFormatRG16Uint: return {E::Uint, 2, 16};
    case MTLPixelFormatRGBA16Uint: return {E::Uint, 4, 16};
    case MTLPixelFormatR32Uint: return {E::Uint, 1, 32};
    case MTLPixelFormatRG32Uint: return {E::Uint, 2, 32};
    case MTLPixelFormatRGBA32Uint: return {E::Uint, 4, 32};
    case MTLPixelFormatR8Sint: return {E::Sint, 1, 8};
    case MTLPixelFormatRG8Sint: return {E::Sint, 2, 8};
    case MTLPixelFormatRGBA8Sint: return {E::Sint, 4, 8};
    case MTLPixelFormatR16Sint: return {E::Sint, 1, 16};
    case MTLPixelFormatRG16Sint: return {E::Sint, 2, 16};
    case MTLPixelFormatRGBA16Sint: return {E::Sint, 4, 16};
    case MTLPixelFormatR32Sint: return {E::Sint, 1, 32};
    case MTLPixelFormatRG32Sint: return {E::Sint, 2, 32};
    case MTLPixelFormatRGBA32Sint: return {E::Sint, 4, 32};
    case MTLPixelFormatRGB10A2Unorm: return {E::Packed1010102Unorm, 4, 0};
    case MTLPixelFormatRGB10A2Uint: return {E::Packed1010102Uint, 4, 0};
    case MTLPixelFormatRG11B10Float: return {E::Packed111110Float, 3, 0};
    default: return {};
    }
}

/// A UAV texture in `mtl_format` needs MTLTextureUsagePixelFormatView for
/// its clear: the unsigned-integer view of fill_texels. Not when the typed
/// fill covers the format (VITREO_METAL_UAV_COMPRESSION, default on): Apple
/// GPUs turn lossless compression off for a texture with that usage
/// ("Optimizing texture data"), and D3D gives no other reason for it on a
/// UAV: a view in another format is legal only for TYPELESS resources or a
/// castable-format list, which the frontend requests as pixel_format_view.
[[nodiscard]] inline bool uav_needs_format_view(u32 mtl_format) {
    static const bool typed =
        switches::graphics_metal::metal_uav_compression.enabled();
    if (!typed) return true;
    // An R32_FLOAT UAV a shader runs bitwise atomics on is bound through an
    // R32_UINT view (D3D12 typed_uav_uint_views, Replayer::bind_view): Metal
    // has no float texture atomics, so that format keeps the flag.
    if (mtl_format == MTLPixelFormatR32Float) return true;
    const TypedFillFormat f = typed_fill_format(mtl_format);
    if (f.encoding == TypedFillFormat::Encoding::None) return true;
    // The unsigned view of this size is the format itself: no view needed.
    return false;
}

/// Channel values for a typed fill kernel.
struct TypedFillValue {
    TypedFillKind kind{TypedFillKind::Float};
    std::array<u32, 4> value{};  // float bits, uint or int per component
};

namespace typed_fill_detail {
[[nodiscard]] inline u32 float_bits(float f) {
    u32 b;
    std::memcpy(&b, &f, 4);
    return b;
}
/// A small unsigned float (sign bit `sign_bit` or none) with a 5-bit exponent
/// (bias 15) and `man_bits` of mantissa as float bits; false for NaN and
/// denormals, whose store through a typed view need not give back the same
/// bits (NaN payloads, flush to zero).
[[nodiscard]] inline bool small_float(u32 bits, unsigned man_bits,
                                      bool has_sign, u32& out) {
    const u32 man = bits & ((1u << man_bits) - 1u);
    const u32 exp = (bits >> man_bits) & 0x1Fu;
    const u32 sign = has_sign ? (bits >> (man_bits + 5)) & 1u : 0u;
    if (exp == 0x1Fu) {
        if (man != 0) return false;
        out = (sign << 31) | 0x7F800000u;
        return true;
    }
    if (exp == 0) {
        if (man != 0) return false;
        out = sign << 31;
        return true;
    }
    out = (sign << 31) | ((exp - 15u + 127u) << 23) | (man << (23u - man_bits));
    return true;
}
}  // namespace typed_fill_detail

/// Decode one storage texel (`texel_bytes` long, the format's byte layout)
/// into the channel values whose typed store gives back exactly these bits.
/// False when that cannot be promised: NaN or denormal floats, the SNORM
/// minimum (-128 / -32768, which reads as -1.0 and stores back as -127 /
/// -32767), or a size mismatch. The caller then fills by blit.
[[nodiscard]] inline bool typed_fill_value(const TypedFillFormat& f,
                                           const void* texel,
                                           unsigned texel_bytes,
                                           TypedFillValue& out) {
    using E = TypedFillFormat::Encoding;
    if (f.encoding == E::None || texel == nullptr ||
        texel_bytes != f.texel_bytes() || texel_bytes > 16) {
        return false;
    }
    std::array<u8, 16> raw{};
    std::memcpy(raw.data(), texel, texel_bytes);
    std::array<u32, 4> ch{};
    if (f.channel_bits == 0) {
        u32 p;
        std::memcpy(&p, raw.data(), 4);
        if (f.encoding == E::Packed111110Float) {
            ch = {p & 0x7FFu, (p >> 11) & 0x7FFu, (p >> 22) & 0x3FFu, 0};
        } else {
            ch = {p & 0x3FFu, (p >> 10) & 0x3FFu, (p >> 20) & 0x3FFu, p >> 30};
        }
    } else {
        const unsigned step = f.channel_bits / 8u;
        for (unsigned i = 0; i < f.channels; ++i) {
            u32 v = 0;
            std::memcpy(&v, raw.data() + i * step, step);  // little-endian
            ch[i] = v;
        }
    }
    out = TypedFillValue{};
    for (unsigned i = 0; i < f.channels; ++i) {
        const u32 c = ch[i];
        const unsigned bits = f.channel_bits;
        switch (f.encoding) {
        case E::Unorm:
            out.kind = TypedFillKind::Float;
            out.value[i] = typed_fill_detail::float_bits(
                static_cast<float>(c) /
                static_cast<float>((1u << bits) - 1u));
            break;
        case E::Packed1010102Unorm:
            out.kind = TypedFillKind::Float;
            out.value[i] = typed_fill_detail::float_bits(
                static_cast<float>(c) / (i == 3 ? 3.0f : 1023.0f));
            break;
        case E::Snorm: {
            out.kind = TypedFillKind::Float;
            const i32 s = static_cast<i32>(c << (32u - bits)) >>
                          static_cast<i32>(32u - bits);
            const i32 max = (1 << (bits - 1)) - 1;
            if (s < -max) return false;
            out.value[i] = typed_fill_detail::float_bits(
                static_cast<float>(s) / static_cast<float>(max));
            break;
        }
        case E::Half:
            out.kind = TypedFillKind::Float;
            if (!typed_fill_detail::small_float(c, 10, true, out.value[i])) {
                return false;
            }
            break;
        case E::Packed111110Float:
            out.kind = TypedFillKind::Float;
            if (!typed_fill_detail::small_float(c, i == 2 ? 5u : 6u, false,
                                                out.value[i])) {
                return false;
            }
            break;
        case E::Single: {
            out.kind = TypedFillKind::Float;
            const u32 exp = (c >> 23) & 0xFFu;
            if ((exp == 0xFFu || exp == 0) && (c & 0x7FFFFFu) != 0) {
                return false;
            }
            out.value[i] = c;
            break;
        }
        case E::Uint:
        case E::Packed1010102Uint:
            out.kind = TypedFillKind::Uint;
            out.value[i] = c;
            break;
        case E::Sint:
            out.kind = TypedFillKind::Sint;
            out.value[i] = bits == 32
                ? c
                : static_cast<u32>(static_cast<i32>(c << (32u - bits)) >>
                                   static_cast<i32>(32u - bits));
            break;
        case E::None:
            return false;
        }
    }
    if (f.bgra) std::swap(out.value[0], out.value[2]);
    return true;
}

/// Record one fill dispatch of `pipeline` (a fill_texels or fill_typed
/// kernel) into `view_handle`: texture2d_array, or texture3d when `volume`.
/// `words` are the kernel's texel constant.
[[nodiscard]] inline bool record_fill_dispatch_with(
    void* pipeline, void* view_handle, const std::array<u32, 4>& words,
    unsigned x, unsigned y, unsigned z, unsigned width, unsigned height,
    unsigned depth);

/// Inline constants of the fill kernels (kFillTexelsKernel).
struct FillTexelsArgs {
    std::array<u32, 4> texel{};
    std::array<u32, 4> origin{};
    std::array<u32, 4> extent{};
};

/// Record one fill dispatch into `view_handle`, an unsigned-integer view
/// (texture2d_array, or texture3d when `volume`) of the level being filled.
/// The box is in that level's texels; z is the array slice or the W plane.
[[nodiscard]] inline bool record_fill_dispatch(bool volume, void* view_handle,
                                               const void* texel,
                                               unsigned texel_bytes, unsigned x,
                                               unsigned y, unsigned z,
                                               unsigned width, unsigned height,
                                               unsigned depth) {
    void* pipeline = MetalDevice::instance().fill_texels_pipeline(volume);
    if (pipeline == nullptr || view_handle == nullptr || texel_bytes > 16) {
        return false;
    }
    std::array<u32, 4> words{};
    std::memcpy(words.data(), texel, texel_bytes);
    return record_fill_dispatch_with(pipeline, view_handle, words, x, y, z,
                                     width, height, depth);
}

inline bool record_fill_dispatch_with(void* pipeline, void* view_handle,
                                      const std::array<u32, 4>& words,
                                      unsigned x, unsigned y, unsigned z,
                                      unsigned width, unsigned height,
                                      unsigned depth) {
    if (pipeline == nullptr || view_handle == nullptr) return false;
    FillTexelsArgs args{};
    args.texel = words;
    args.origin = {x, y, z, 0};
    args.extent = {width, height, depth, 0};
    CsCompute compute{};
    compute.pipeline = pipeline;
    compute.textures[0] = view_handle;
    compute.constants.resize(sizeof(args));
    std::memcpy(compute.constants.data(), &args, sizeof(args));
    compute.tx = 8;
    compute.ty = 8;
    compute.tz = 1;
    compute.gx = (width + 7u) / 8u;
    compute.gy = (height + 7u) / 8u;
    compute.gz = depth;
    MetalSubmitQueue::instance().record_compute(std::move(compute));
    return true;
}

/// A buffer of at least @p bytes repeating @p texel. Its contents never change
/// once written, so later fills with the same texel share it while the GPU
/// still reads it: a rectangle cleared every frame costs one copy, not a new
/// allocation and a CPU fill of its whole size. The few last used are kept,
/// up to 64 MB of them; a queued copy retains the one it reads.
[[nodiscard]] inline id<MTLBuffer> fill_pattern_buffer(id<MTLDevice> device,
                                                       const void* texel,
                                                       unsigned texel_bytes,
                                                       usize bytes) {
    struct Entry {
        id<MTLBuffer> buffer{nil};
        std::array<u8, 16> texel{};
        unsigned texel_bytes{0};
        u64 used{0};
    };
    static constexpr usize kKeptBytes = 64u << 20;
    static std::mutex mutex;
    static auto* entries = new std::array<Entry, 8>();
    static u64 clock = 0;
    std::array<u8, 16> key{};
    const bool keep = texel_bytes <= key.size() && bytes <= kKeptBytes / 2;
    if (keep) std::memcpy(key.data(), texel, texel_bytes);
    std::lock_guard<std::mutex> lock(mutex);
    if (keep) {
        for (Entry& entry : *entries) {
            if (entry.buffer != nil && entry.texel_bytes == texel_bytes &&
                entry.texel == key && entry.buffer.device == device &&
                entry.buffer.length >= bytes) {
                entry.used = ++clock;
                return entry.buffer;
            }
        }
    }
    id<MTLBuffer> buffer =
        [device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    if (buffer == nil) return nil;
    auto* out = static_cast<u8*>([buffer contents]);
    for (usize at = 0; at < bytes; at += texel_bytes) {
        std::memcpy(out + at, texel, texel_bytes);
    }
    if (!keep) return buffer;
    // Replace a smaller buffer of the same texel, else the least recently
    // used, and let go of old ones until the rest fits.
    Entry* slot = nullptr;
    for (Entry& entry : *entries) {
        if (entry.buffer != nil && entry.texel_bytes == texel_bytes &&
            entry.texel == key && entry.buffer.device == device) {
            slot = &entry;
            break;
        }
        if (slot == nullptr || entry.used < slot->used) slot = &entry;
    }
    *slot = Entry{buffer, key, texel_bytes, ++clock};
    for (;;) {
        usize held = 0;
        Entry* oldest = nullptr;
        for (Entry& entry : *entries) {
            if (entry.buffer == nil) continue;
            held += entry.buffer.length;
            if (&entry != slot && (oldest == nullptr || entry.used < oldest->used)) {
                oldest = &entry;
            }
        }
        if (held <= kKeptBytes || oldest == nullptr) break;
        *oldest = Entry{};
    }
    return buffer;
}

/// Fill by blitting a buffer of repeated texels into each slice (or W plane)
/// of the box: for textures a kernel cannot write.
[[nodiscard]] inline bool record_fill_blit(void* texture_handle, const void* texel,
                                           unsigned texel_bytes, unsigned mip,
                                           unsigned first_slice, unsigned slices,
                                           unsigned first_z, unsigned x, unsigned y,
                                           unsigned width, unsigned height,
                                           unsigned depth = 1, u32 blit_options = 0) {
    if (texture_handle == nullptr || texel == nullptr || texel_bytes == 0) {
        return false;
    }
    const usize row = static_cast<usize>(width) * texel_bytes;
    const usize bytes = row * height;
    @autoreleasepool {
        id<MTLTexture> texture = (__bridge id<MTLTexture>)texture_handle;
        id<MTLBuffer> pattern =
            fill_pattern_buffer(texture.device, texel, texel_bytes, bytes);
        if (pattern == nil) return false;
        for (unsigned slice = first_slice; slice < first_slice + slices;
             ++slice) {
            for (unsigned z = first_z; z < first_z + depth; ++z) {
                MetalSubmitQueue::instance().record_upload_texture(
                    (__bridge void*)pattern, texture_handle, row, bytes,
                    width, height, 1, mip, slice, x, y, z, blit_options);
            }
        }
    }
    return true;
}

/// Bytes a texture occupies: every mip of every layer and sample. Block
/// formats count 4x4 blocks. Initial data adds the transient upload staging
/// copy, which is host memory too until the GPU retires the blit.
inline u64 estimated_texture_bytes(PixelFormat format, unsigned width,
                                   unsigned height, unsigned depth, unsigned mips,
                                   unsigned layers, unsigned samples,
                                   bool initial_data) {
    const FormatInfo info = format_table(format);
    const u32 block = info.is_compressed ? compressed_block_bytes(format) : 0;
    const u64 pixel = info.is_compressed ? 0 : std::max<u8>(1, info.bytes_per_pixel);
    u64 total = 0;
    for (unsigned mip = 0; mip < std::max(1u, mips); ++mip) {
        const u64 w = std::max(1u, width >> mip);
        const u64 h = std::max(1u, height >> mip);
        const u64 d = std::max(1u, depth >> mip);
        total += info.is_compressed
            ? u64{block_columns(format, static_cast<u32>(w))} * block_rows(format, static_cast<u32>(h)) * d *
                  std::max<u32>(block, 8)
            : w * h * d * pixel;
    }
    total *= std::max(1u, layers) * std::max(1u, samples);
    return initial_data ? total * 2 : total;
}

} // namespace vitreo::graphics
