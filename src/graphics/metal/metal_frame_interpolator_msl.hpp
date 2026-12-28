// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
/// @file metal_frame_interpolator_msl.hpp
/// @brief The GPU programs of MetalFrameInterpolator.
///
/// Two finished frames go in, the picture half way between them comes out.
/// Nothing else is known about them: no depth, no motion from the program.
///
///  1. fi_luma, fi_smaller   half-size luminance and four smaller levels
///  2. fi_search             where every cell of 8x8 pixels went, from the
///                           smallest level to the largest, both ways
///  3. fi_median, fi_check   lone vectors go; a cell whose partner does not
///                           point back is seen in one frame only
///  4. fi_project            the cells of both frames, moved half their way
///  5. fi_sort               blocks one motion explains, and the others
///  6. fi_tiles, fi_fixed    for the others: two motions for each 4x4 pixels,
///                           and the pixels of a fixed picture on top
///  7. fi_plain, fi_busy     the picture: both frames, moved and mixed; in the
///                           other blocks the best of several motions for each
///                           pixel, one frame only where the other hides it
///
/// Most blocks are of the first kind and cost little; frames that do not
/// differ stop after step 1, cuts after step 3. What has a frame's size is
/// drawn, not computed: a render pass writes it several times faster.

namespace vitreo::graphics {

constexpr const char* kFrameInterpolatorMsl = R"MSL(
#include <metal_stdlib>
using namespace metal;

constexpr sampler kSmooth(filter::linear, address::clamp_to_edge, coord::pixel);
constexpr sampler kNearest(filter::nearest, address::clamp_to_edge, coord::pixel);
constant half3 kLuma = half3(0.2126h, 0.7152h, 0.0722h);
constant float kPlain = 4096.0;   // choice.z of a tile with one motion
constant uint kEmpty = 0xffffffffu;
// A block is plain when one motion explains it this well: the mean difference
// of the two frames there (0 to 1). Less is asked of it where the vectors
// around it are within kAlike pixels of its own.
constant half kFitsAlike = 0.03h, kFits = 0.012h;
constant float kAlike = 2.5;

struct Shape { uint2 size; uint2 cells; };
struct Level { float scale; float penalty; };   // frame pixels in one of this level; cost of a step away from the coarser level

// Shared with the CPU: arguments of the indirect dispatches and draws first.
struct Counters {
    uint busy;        // blocks one motion does not explain
    uint tiles[3];    // threadgroups: 16 busy blocks each
    uint screen[4];   // a triangle over everything, if there is a picture
    uint quads[4];    // a quad for each busy block
    uint changed;     // half-size pixels that differ between the frames
    uint unmatched;   // cells of both frames without a partner in the other
};
enum : uint { kBusy = 0, kChanged = 12, kUnmatched = 13 };

static inline void count(device atomic_uint* counters, uint which, uint mine) {
    const uint all = simd_sum(mine);
    if (simd_is_first() && all != 0) atomic_fetch_add_explicit(&counters[which], all, memory_order_relaxed);
}

// Whether the frames are worth a picture: they differ, and are of one scene.
static inline bool one_scene(uint changed, uint unmatched, uint2 cells) {
    return changed != 0 && unmatched * 10 <= cells.x * cells.y * 2 * 7;
}

// --- 1. Luminance ---------------------------------------------------------------

kernel void fi_luma(texture2d<half> frame [[texture(0)]], texture2d<half> earlier [[texture(1)]],
                    texture2d<half, access::write> out [[texture(2)]],
                    device atomic_uint* counters [[buffer(0)]], uint2 p [[thread_position_in_grid]]) {
    const half y = dot(frame.sample(kSmooth, float2(p) * 2.0 + 1.0).rgb, kLuma);
    out.write(half4(y), p);
    count(counters, kChanged, abs(y - earlier.read(p).r) > 0.6h / 255.0h ? 1 : 0);
}

kernel void fi_smaller(texture2d<half> in [[texture(0)]], texture2d<half, access::write> out [[texture(1)]],
                       uint2 p [[thread_position_in_grid]]) {
    const float2 c = float2(p) * 2.0 + 1.0;
    const half sum = in.sample(kSmooth, c + float2(-0.75, -0.75)).r + in.sample(kSmooth, c + float2(0.75, -0.75)).r +
                     in.sample(kSmooth, c + float2(-0.75, 0.75)).r + in.sample(kSmooth, c + float2(0.75, 0.75)).r;
    out.write(half4(sum * 0.25h), p);
}

// --- 2. Motion of cells ----------------------------------------------------------

constant bool kFirstLevel [[function_constant(0)]];   // the smallest: no field to start from
constant bool kLastLevel [[function_constant(1)]];    // the largest: to a fraction of a pixel

// 8x8 level pixels as 4x4 means of 2x2.
static inline half4 row_of_means(texture2d<half> image, float2 at) {
    return half4(image.sample(kSmooth, at + float2(-3, 0)).r, image.sample(kSmooth, at + float2(-1, 0)).r,
                 image.sample(kSmooth, at + float2(1, 0)).r, image.sample(kSmooth, at + float2(3, 0)).r);
}
struct Window { half4 a, b, c, d; };
static inline Window window_at(texture2d<half> image, float2 c) {
    return {row_of_means(image, c + float2(0, -3)), row_of_means(image, c + float2(0, -1)),
            row_of_means(image, c + float2(0, 1)), row_of_means(image, c + float2(0, 3))};
}
static inline half difference(Window w, texture2d<half> image, float2 c) {
    const Window o = window_at(image, c);
    return dot(abs(w.a - o.a) + abs(w.b - o.b) + abs(w.c - o.c) + abs(w.d - o.d), half4(1.0h / 16.0h));
}

// Two rows of eight texels around the corner c.
static inline void texel_rows(texture2d<half> image, float2 c, float y, thread half4* upper, thread half4* lower) {
    const half4 a = image.gather(kSmooth, c + float2(-3, y)), b = image.gather(kSmooth, c + float2(-1, y));
    const half4 d = image.gather(kSmooth, c + float2(1, y)), e = image.gather(kSmooth, c + float2(3, y));
    upper[0] = half4(a.wz, b.wz);
    upper[1] = half4(d.wz, e.wz);
    lower[0] = half4(a.xy, b.xy);
    lower[1] = half4(d.xy, e.xy);
}

// Part of a pixel by which `there` around c + d still differs from `here`
// around c: one step along the gradient the two share. d is whole pixels.
static inline float2 fraction(texture2d<half> here, texture2d<half> there, float2 c, float2 d) {
    half4 f[8][2], t[8][2];
    for (int k = 0; k < 4; ++k) {
        texel_rows(here, c, k * 2 - 3, f[k * 2], f[k * 2 + 1]);
        texel_rows(there, c + d, k * 2 - 3, t[k * 2], t[k * 2 + 1]);
    }
    float a = 1e-5, b = 0, e = 1e-5, u = 0, v = 0;
    for (int y = 0; y < 8; ++y) {
        const int up = max(y - 1, 0), down = min(y + 1, 7);
        const half reach = (y == 0 || y == 7) ? 0.5h : 0.25h;
        const half4 l = f[y][0] + t[y][0], r = f[y][1] + t[y][1];
        const half4 gx0 = (half4(l.yzw, r.x) - half4(l.x, l.xyz)) * half4(0.5h, 0.25h, 0.25h, 0.25h);
        const half4 gx1 = (half4(r.yzw, r.w) - half4(l.w, r.xyz)) * half4(0.25h, 0.25h, 0.25h, 0.5h);
        const half4 gy0 = (f[down][0] + t[down][0] - f[up][0] - t[up][0]) * reach;
        const half4 gy1 = (f[down][1] + t[down][1] - f[up][1] - t[up][1]) * reach;
        const half4 d0 = f[y][0] - t[y][0], d1 = f[y][1] - t[y][1];
        a += dot(float4(gx0), float4(gx0)) + dot(float4(gx1), float4(gx1));
        b += dot(float4(gx0), float4(gy0)) + dot(float4(gx1), float4(gy1));
        e += dot(float4(gy0), float4(gy0)) + dot(float4(gy1), float4(gy1));
        u += dot(float4(gx0), float4(d0)) + dot(float4(gx1), float4(d1));
        v += dot(float4(gy0), float4(d0)) + dot(float4(gy1), float4(d1));
    }
    const float det = a * e - b * b;
    if (det <= 1e-7) return 0;
    return clamp(float2(e * u - b * v, a * v - b * u) / det, -1.0, 1.0);
}

// Cells of 4x4 pixels of this level; vectors in frame pixels, z their cost.
kernel void fi_search(texture2d<half> here [[texture(0)]], texture2d<half> there [[texture(1)]],
                      texture2d<float> coarse [[texture(2)]], texture2d<float, access::write> field [[texture(3)]],
                      constant Counters& counted [[buffer(0)]], constant Level& level [[buffer(1)]],
                      uint2 g [[thread_position_in_grid]]) {
    if (counted.changed == 0) return;
    const float2 c = float2(g) * 4.0 + 2.0;
    const Window want = window_at(here, c);
    float2 best = 0;   // standing still is always a candidate
    half fit = difference(want, there, c);
    if (fit <= (kLastLevel ? 1.0h / 255.0h : 0.1h / 255.0h)) {
        field.write(float4(0, 0, float(fit), 0), g);
        return;
    }
    if (kFirstLevel) {
        for (int y = -5; y <= 5; ++y) for (int x = -5; x <= 5; ++x) {
            const float2 d = float2(x, y);
            const half q = difference(want, there, c + d) + half(level.penalty * length(d));
            if (q < fit) { fit = q; best = d; }
        }
    } else {
        const int2 last = int2(coarse.get_width(), coarse.get_height()) - 1, own = int2(g) / 2;
        const int2 s = int2((g.x & 1) ? 1 : -1, (g.y & 1) ? 1 : -1);
        const int2 around[5] = {int2(0), int2(s.x, 0), int2(0, s.y), s, -s};
        const float to_level = 1.0 / level.scale;
        const float2 expected = coarse.read(uint2(clamp(own, int2(0), last))).xy * to_level;
        fit += half(level.penalty * min(length(expected), 8.0));
        float2 tried[5];
        for (int i = 0; i < 5; ++i) {
            const float2 d = coarse.read(uint2(clamp(own + around[i], int2(0), last))).xy * to_level;
            bool known = all(d == 0.0);
            for (int j = 0; j < i; ++j) known = known || all(d == tried[j]);
            tried[i] = d;
            if (known) continue;
            const half q = difference(want, there, c + d) + half(level.penalty * min(length(d - expected), 8.0));
            if (q < fit) { fit = q; best = d; }
        }
        const float2 from = best;
        for (int y = -1; y <= 1; ++y) for (int x = -1; x <= 1; ++x) {
            if (x == 0 && y == 0) continue;
            const float2 d = from + float2(x, y);
            const half q = difference(want, there, c + d) + half(level.penalty * min(length(d - expected), 8.0));
            if (q < fit) { fit = q; best = d; }
        }
    }
    if (kLastLevel) {
        fit = difference(want, there, c + best);
        const float2 finer = best + fraction(here, there, c, best);
        const half q = difference(want, there, c + finer);
        if (q < fit) { fit = q; best = finer; }
    }
    field.write(float4(best * level.scale, float(fit), 0), g);
}

// --- 3. Which vectors to believe -------------------------------------------------

// The vector of a cell's surroundings closest to all of them; its own when it
// fits clearly better, for small things that move their own way.
kernel void fi_median(texture2d<float> in [[texture(0)]], texture2d<float, access::write> out [[texture(1)]],
                      constant Counters& counted [[buffer(0)]], uint2 g [[thread_position_in_grid]]) {
    if (counted.changed == 0) return;
    const int2 last = int2(in.get_width(), in.get_height()) - 1;
    float3 v[9];
    for (int i = 0; i < 9; ++i) v[i] = in.read(uint2(clamp(int2(g) + int2(i % 3 - 1, i / 3 - 1), int2(0), last))).xyz;
    float least = 1e9, own = 0;
    int middle = 4;
    for (int i = 0; i < 9; ++i) {
        float sum = 0;
        for (int j = 0; j < 9; ++j) sum += min(length(v[i].xy - v[j].xy), 16.0);
        if (i == 4) own = sum;
        if (sum < least) { least = sum; middle = i; }
    }
    const bool keep = own < least + 6.0 || v[4].z < 0.6 * v[middle].z;
    out.write(float4(keep ? v[4].xy : v[middle].xy, v[4].z, 0), g);
}

// w = 1: the partner's vector leads back. 0: seen in this frame only.
kernel void fi_check(texture2d<float> field [[texture(0)]], texture2d<float> back [[texture(1)]],
                     texture2d<float, access::write> out [[texture(2)]],
                     device atomic_uint* counters [[buffer(0)]], uint2 g [[thread_position_in_grid]]) {
    if (atomic_load_explicit(&counters[kChanged], memory_order_relaxed) == 0) return;
    const float3 v = field.read(g).xyz;
    const float2 q = float2(g) + 0.5 + v.xy / 8.0;
    const float error = min(length(v.xy + back.sample(kNearest, q).xy), length(v.xy + back.sample(kSmooth, q).xy));
    const bool inside = all(q >= 0.0) && q.x <= field.get_width() && q.y <= field.get_height();
    const bool matched = inside && error < 1.5 + 0.06 * length(v.xy) && v.z < 0.12;
    count(counters, kUnmatched, matched ? 0 : 1);
    out.write(float4(v, matched ? 1.0 : 0.0), g);
}

// --- 4. Half way --------------------------------------------------------------------

kernel void fi_clear(device uint* from_earlier [[buffer(0)]], device uint* from_later [[buffer(1)]],
                     uint i [[thread_position_in_grid]]) {
    from_earlier[i] = kEmpty;
    from_later[i] = kEmpty;
}

// The best fitting cell wins a place: matched ones first, then the least cost.
kernel void fi_project(texture2d<float> field [[texture(0)]], constant Counters& counted [[buffer(0)]],
                       device atomic_uint* middle [[buffer(1)]], uint2 g [[thread_position_in_grid]]) {
    if (counted.changed == 0) return;
    const int2 cells = int2(field.get_width(), field.get_height());
    const float4 v = field.read(g);
    const uint cost = uint(clamp(v.z * 2048.0, 0.0, 1023.0)) + (v.w > 0.5 ? 0 : 1024);
    const uint key = (cost << 20) | (g.y * cells.x + g.x);
    const int2 at = int2(floor(float2(g) + v.xy / 16.0));
    for (int i = 0; i < 4; ++i) {
        const int2 t = at + int2(i & 1, i >> 1);
        if (all(t >= 0) && all(t < cells)) atomic_fetch_min_explicit(&middle[t.y * cells.x + t.x], key, memory_order_relaxed);
    }
}

// --- 5. What a vector joins ------------------------------------------------------

// Mean difference of 8x8 pixels around half-size position h, both frames moved
// to the middle.
static inline half meeting(texture2d<half> earlier, texture2d<half> later, float2 h, float2 v) {
    const float2 a = h - v * 0.25, b = h + v * 0.25;
    half sum = 0;
    for (int y = 0; y < 4; ++y) for (int x = 0; x < 4; ++x) {
        const float2 o = float2(x - 1.5, y - 1.5) * 1.25;
        sum += abs(earlier.sample(kSmooth, a + o).r - later.sample(kSmooth, b + o).r);
    }
    return sum * (1.0h / 16.0h);
}

// Which frames show what is at x half way, if it moves by v.
enum Seen : uint { kBoth = 0, kEarlierOnly = 1, kLaterOnly = 2, kNeither = 3 };
static inline Seen seen(texture2d<float> there, texture2d<float> back, float2 x, float2 v, thread float& cost) {
    const float4 a = there.sample(kNearest, (x - v * 0.5) / 8.0), b = back.sample(kNearest, (x + v * 0.5) / 8.0);
    const float near = 2.0 + 0.08 * length(v);
    const bool in_earlier = a.w > 0.5, in_later = b.w > 0.5;
    cost = 0;
    if ((in_earlier && length(a.xy - v) < near) || (in_later && length(b.xy + v) < near)) return kBoth;
    cost = 0.012;
    if (!in_earlier && in_later) return kEarlierOnly;
    if (in_earlier && !in_later) return kLaterOnly;
    if (!in_earlier) return kBoth;
    cost = 0.03;
    return kNeither;
}

static inline bool cell_vector(texture2d<float> field, uint key, uint across, thread float2& v) {
    if (key == kEmpty) return false;
    const uint id = key & 0xfffff;
    v = field.read(uint2(id % across, id / across)).xy;
    return true;
}

// Whether a half-size pixel stands still where the motion v would have changed it.
static inline bool stands_still(texture2d<half> earlier, texture2d<half> later, uint2 h, float2 v) {
    const half a = earlier.read(h).r, b = later.read(h).r;
    const float2 x = float2(h) + 0.5;
    const half moved = min(abs(a - earlier.sample(kSmooth, x - v * 0.5).r), abs(b - later.sample(kSmooth, x + v * 0.5).r));
    return moved > 10.0h / 255.0h && abs(a - b) <= max(3.0h / 255.0h, 0.35h * moved);
}

kernel void fi_sort(texture2d<half> earlier [[texture(0)]], texture2d<half> later [[texture(1)]],
                    texture2d<float> there [[texture(2)]], texture2d<float> back [[texture(3)]],
                    texture2d<float, access::write> choice [[texture(4)]],
                    device atomic_uint* counters [[buffer(0)]], constant Shape& shape [[buffer(1)]],
                    device uint* busy [[buffer(2)]], device const uint* from_earlier [[buffer(3)]],
                    device const uint* from_later [[buffer(4)]], uint2 g [[thread_position_in_grid]]) {
    if (!one_scene(atomic_load_explicit(&counters[kChanged], memory_order_relaxed),
                   atomic_load_explicit(&counters[kUnmatched], memory_order_relaxed), shape.cells)) return;
    const int2 last = int2(shape.cells) - 1;
    float2 v = 0;
    bool any_vector = false, alike = true;
    for (int i = 0; i < 9; ++i) {
        const int k = (i + 4) % 9;   // its own cell first
        const int2 q = int2(g) + int2(k % 3 - 1, k / 3 - 1);
        if (any(q < 0) || any(q > last)) continue;
        const uint at = q.y * shape.cells.x + q.x;
        float2 w;
        if (cell_vector(there, from_earlier[at], shape.cells.x, w)) {
            if (!any_vector) { v = w; any_vector = true; }
            alike = alike && all(abs(w - v) < kAlike);
        }
        if (cell_vector(back, from_later[at], shape.cells.x, w)) {
            if (!any_vector) { v = -w; any_vector = true; }
            alike = alike && all(abs(w + v) < kAlike);
        }
    }
    const float2 x = float2(g) * 8.0 + 4.0;
    float cost;
    const half q = meeting(earlier, later, x * 0.5, v);
    bool plain = q < (alike ? kFitsAlike : kFits) && seen(there, back, x, v, cost) == kBoth;
    if (plain && length_squared(v) > 0.01) plain = q < meeting(earlier, later, x * 0.5, 0) + 0.001h;
    if (plain && length_squared(v) > 1.0) {
        for (uint i = 0; i < 16 && plain; ++i) plain = !stands_still(earlier, later, g * 4 + uint2(i & 3, i >> 2), v);
    }
    if (plain) {
        for (uint i = 0; i < 4; ++i) choice.write(float4(v, kPlain, 0), g * 2 + uint2(i & 1, i >> 1));
    }
    const uint mine = plain ? 0 : 1, all = simd_sum(mine), before = simd_prefix_exclusive_sum(mine);
    uint at = 0;
    if (simd_is_first() && all != 0) at = atomic_fetch_add_explicit(&counters[kBusy], all, memory_order_relaxed);
    at = simd_broadcast_first(at);
    if (!plain) busy[at + before] = g.x | (g.y << 16);
}

kernel void fi_arguments(device Counters& counters [[buffer(0)]], constant Shape& shape [[buffer(1)]]) {
    counters.tiles[0] = (counters.busy + 15) / 16;
    counters.quads[1] = counters.busy;
    counters.screen[1] = one_scene(counters.changed, counters.unmatched, shape.cells) ? 1 : 0;
}

// --- 6. Several motions ------------------------------------------------------------

// The two best vectors of each 4x4 tile of the busy blocks.
kernel void fi_tiles(texture2d<half> earlier [[texture(0)]], texture2d<half> later [[texture(1)]],
                     texture2d<float> there [[texture(2)]], texture2d<float> back [[texture(3)]],
                     texture2d<float, access::write> choice [[texture(4)]],
                     constant Counters& counted [[buffer(0)]], constant Shape& shape [[buffer(1)]],
                     device const uint* busy [[buffer(2)]], device const uint* from_earlier [[buffer(3)]],
                     device const uint* from_later [[buffer(4)]], uint i [[thread_position_in_grid]]) {
    if (i / 4 >= counted.busy) return;
    const uint block = busy[i / 4];
    const uint2 t = uint2(block & 0xffff, block >> 16) * 2 + uint2(i & 1, (i >> 1) & 1);
    const float2 x = float2(t) * 4.0 + 2.0;
    const int2 g = int2(t / 2), last = int2(shape.cells) - 1;
    const int2 s = int2((t.x & 1) ? 1 : -1, (t.y & 1) ? 1 : -1);
    const int2 around[5] = {int2(0), int2(s.x, 0), int2(0, s.y), s, -s};
    float2 motion[11];
    uint n = 0;
    motion[n++] = 0;
    for (int k = 0; k < 5; ++k) {
        const int2 q = clamp(g + around[k], int2(0), last);
        const uint at = q.y * shape.cells.x + q.x;
        float2 w[2];
        const bool has[2] = {cell_vector(there, from_earlier[at], shape.cells.x, w[0]), cell_vector(back, from_later[at], shape.cells.x, w[1])};
        w[1] = -w[1];
        for (int m = 0; m < 2; ++m) {
            if (!has[m]) continue;
            bool known = false;
            for (uint j = 0; j < n; ++j) known = known || all(abs(motion[j] - w[m]) < 0.35);
            if (!known) motion[n++] = w[m];
        }
    }
    float first = 1e9, second = 1e9;
    float2 a = 0, b = 0;
    for (uint k = 0; k < n; ++k) {
        float cost;
        const Seen who = seen(there, back, x, motion[k], cost);
        const float q = float(meeting(earlier, later, x * 0.5, motion[k]));
        // one motion all around, and it fits
        if (n <= 2 && k == n - 1 && who == kBoth && q < 0.02 && (k == 0 || q < first + 0.001)) {
            choice.write(float4(motion[k], kPlain, 0), t);
            return;
        }
        const float total = ((who == kEarlierOnly || who == kLaterOnly) ? min(q, 0.05) : q) + cost;
        const bool another = length(motion[k] - a) > 1.5;
        if (total < first) {
            if (another) { second = first; b = a; }
            first = total;
            a = motion[k];
        } else if (total < second && another) {
            second = total;
            b = motion[k];
        }
    }
    choice.write(float4(a, second > 1e8 ? a : b), t);
}

struct Corner { float4 position [[position]]; };

vertex Corner fi_screen(uint i [[vertex_id]]) {
    return {float4(i == 1 ? 3.0 : -1.0, i == 2 ? -3.0 : 1.0, 0, 1)};
}

vertex Corner fi_block(uint i [[vertex_id]], uint block_at [[instance_id]], constant Shape& shape [[buffer(1)]],
                       device const uint* busy [[buffer(2)]]) {
    const uint block = busy[block_at];
    const uint2 p = min((uint2(block & 0xffff, block >> 16) + uint2(i & 1, i >> 1)) * 8, shape.size);
    return {float4(float2(p) / float2(shape.size) * float2(2, -2) + float2(-1, 1), 0, 1)};
}

// Pixels of a picture on top that does not move with the scene: they changed
// far less than the motion behind them would have changed them.
fragment half4 fi_fixed(Corner in [[stage_in]], texture2d<half> earlier [[texture(0)]], texture2d<half> later [[texture(1)]],
                        texture2d<float> choice [[texture(4)]]) {
    const float2 x = in.position.xy;
    const uint2 p = uint2(x);
    float4 c = choice.read(p / 4);
    if (c.z == kPlain) c.zw = c.xy;
    const float2 v = length_squared(c.xy) >= length_squared(c.zw) ? c.xy : c.zw;
    if (length_squared(v) <= 1.0) return 0;
    const half3 a = earlier.read(p).rgb, b = later.read(p).rgb, d = abs(a - b);
    const half3 ma = abs(a - earlier.sample(kSmooth, x - v).rgb), mb = abs(b - later.sample(kSmooth, x + v).rgb);
    const half moved = min(max3(ma.r, ma.g, ma.b), max3(mb.r, mb.g, mb.b));
    return moved > 14.0h / 255.0h && max3(d.r, d.g, d.b) <= max(3.0h / 255.0h, 0.2h * moved) ? 1.0h : 0.0h;
}

// --- 7. The picture ----------------------------------------------------------------

// Catmull-Rom in five bilinear taps: a moved picture stays as sharp as it was.
static inline half3 crisp(texture2d<half> image, float2 p) {
    const float2 c = floor(p - 0.5) + 0.5, f = p - c;
    const float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f)), w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    const float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f)), w3 = f * f * (-0.5 + 0.5 * f);
    const float2 w = w1 + w2, middle = c + w2 / w, before = c - 1.0, after = c + 2.0;
    const half up = half(w.x * w0.y), left = half(w0.x * w.y), here = half(w.x * w.y), right = half(w3.x * w.y), down = half(w.x * w3.y);
    const half3 sum = image.sample(kSmooth, float2(middle.x, before.y)).rgb * up + image.sample(kSmooth, float2(before.x, middle.y)).rgb * left +
                      image.sample(kSmooth, middle).rgb * here + image.sample(kSmooth, float2(after.x, middle.y)).rgb * right +
                      image.sample(kSmooth, float2(middle.x, after.y)).rgb * down;
    return saturate(sum / (up + left + here + right + down));
}

fragment half4 fi_plain(Corner in [[stage_in]], texture2d<half> earlier [[texture(0)]], texture2d<half> later [[texture(1)]],
                        texture2d<float> choice [[texture(4)]], constant Shape& shape [[buffer(1)]]) {
    const float2 x = in.position.xy;
    const uint2 p = uint2(x);
    const float2 v = choice.read(p / 4).xy;
    if (all(v == 0.0)) return half4((earlier.read(p).rgb + later.read(p).rgb) * 0.5h, 1);
    const float2 a = x - v * 0.5, b = x + v * 0.5;
    const half3 ca = crisp(earlier, a), cb = crisp(later, b);
    half later_share = 0.5h;
    if (any(a < 0.0) || any(a > float2(shape.size))) later_share = 1.0h;
    else if (any(b < 0.0) || any(b > float2(shape.size))) later_share = 0.0h;
    const half3 d = abs(ca - cb);
    if (max3(d.r, d.g, d.b) > 0.1h) {   // a fixed picture may cover one of the two places
        const half3 ea = abs(ca - later.sample(kSmooth, a).rgb), eb = abs(cb - earlier.sample(kSmooth, b).rgb);
        const bool still_a = max3(ea.r, ea.g, ea.b) < 0.03h, still_b = max3(eb.r, eb.g, eb.b) < 0.03h;
        if (still_a != still_b) later_share = still_a ? 1.0h : 0.0h;
    }
    return half4(mix(ca, cb, later_share), 1);
}

// How unlike the frames are around the two places a vector joins, and what is there.
static inline half unlike(texture2d<half> earlier, texture2d<half> later, float2 a, float2 b, thread half3& ca, thread half3& cb) {
    const float2 around[4] = {float2(-1.5, -0.5), float2(0.5, -1.5), float2(1.5, 0.5), float2(-0.5, 1.5)};
    ca = earlier.sample(kSmooth, a).rgb;
    cb = later.sample(kSmooth, b).rgb;
    half3 sum = abs(ca - cb) * 2.0h;
    for (int i = 0; i < 4; ++i) sum += abs(earlier.sample(kSmooth, a + around[i]).rgb - later.sample(kSmooth, b + around[i]).rgb);
    return (sum.r + sum.g + sum.b) * (1.0h / 18.0h);
}

// How much of the later frame to take: what one frame does not show, or a
// fixed picture hides in it, comes from the other.
static inline half share_of_later(half differs, Seen who, half hidden_a, half hidden_b) {
    if (hidden_a > 0.05h && hidden_b <= 0.05h) return 1.0h;
    if (hidden_b > 0.05h && hidden_a <= 0.05h) return 0.0h;
    if (differs > 0.03h && who == kEarlierOnly) return 0.0h;
    if (differs > 0.03h && who == kLaterOnly) return 1.0h;
    return 0.5h;
}

fragment half4 fi_busy(Corner in [[stage_in]], texture2d<half> earlier [[texture(0)]], texture2d<half> later [[texture(1)]],
                       texture2d<float> there [[texture(2)]], texture2d<float> back [[texture(3)]],
                       texture2d<float> choice [[texture(4)]], texture2d<half> fixed [[texture(5)]],
                       constant Shape& shape [[buffer(1)]]) {
    const float2 x = in.position.xy;
    const uint2 p = uint2(x);
    const half3 at_a = earlier.read(p).rgb, at_b = later.read(p).rgb;
    const half beside = fixed.sample(kSmooth, x + float2(-0.7, -0.7)).r + fixed.sample(kSmooth, x + float2(0.7, -0.7)).r +
                        fixed.sample(kSmooth, x + float2(-0.7, 0.7)).r + fixed.sample(kSmooth, x + float2(0.7, 0.7)).r;
    if (beside > 1.0h) {   // in a fixed picture, or on its soft edge
        const half3 d = abs(at_a - at_b);
        if (fixed.read(p).r > 0.5h || max3(d.r, d.g, d.b) < 0.12h + 0.1h * beside) {
            return half4((at_a + at_b) * 0.5h, 1);
        }
    }
    const int2 t = int2(p / 4), last = int2(choice.get_width(), choice.get_height()) - 1;
    const int2 s = int2((p.x & 2) ? 1 : -1, (p.y & 2) ? 1 : -1);
    const float4 own = choice.read(uint2(t));
    const float2 across = choice.read(uint2(clamp(t + int2(s.x, 0), int2(0), last))).xy;
    const float2 along = choice.read(uint2(clamp(t + int2(0, s.y), int2(0), last))).xy;
    const bool plain = own.z == kPlain;
    float2 v = own.xy;
    Seen who = kBoth;
    half differs = 0, hidden_a = 0, hidden_b = 0, weight = 0, top = 0;
    half3 sum = 0;
    if (plain && all(abs(across - v) < 0.5) && all(abs(along - v) < 0.5)) {
        hidden_a = fixed.sample(kSmooth, x - v * 0.5).r;
        hidden_b = fixed.sample(kSmooth, x + v * 0.5).r;
    } else {
        const float2 motion[5] = {own.xy, plain ? own.xy : own.zw, float2(0), across, along};
        float best = 1e9;
        for (int k = 0; k < 5; ++k) {
            const float2 m = motion[k];
            if (k > 0 && all(abs(m - motion[0]) < 0.35)) continue;
            if (k == 4 && all(abs(m - motion[3]) < 0.35)) continue;
            const float2 a = x - m * 0.5, b = x + m * 0.5;
            const half ha = fixed.sample(kSmooth, a).r, hb = fixed.sample(kSmooth, b).r;
            float cost;
            const Seen sees = seen(there, back, x, m, cost);
            half3 ca, cb;
            const half q = unlike(earlier, later, a, b, ca, cb);
            const bool hidden = ha > 0.1h || hb > 0.1h;
            float total = ((sees == kEarlierOnly || sees == kLaterOnly) ? min(float(q), 0.05) : float(q)) + cost;
            if (hidden) total = min(total, 0.05) + (ha > 0.1h && hb > 0.1h ? 0.05 : 0.0);
            const half w = half(exp(-min(total, 0.12) / 0.012));
            sum += mix(ca, cb, share_of_later(q, sees, ha, hb)) * w;
            weight += w;
            top = max(top, w);
            if (total < best) { best = total; v = m; who = sees; differs = q; hidden_a = ha; hidden_b = hb; }
        }
    }
    const float2 a = x - v * 0.5, b = x + v * 0.5, size = float2(shape.size);
    const bool inside_a = all(a >= 0.0) && all(a <= size), inside_b = all(b >= 0.0) && all(b <= size);
    half later_share = share_of_later(differs, who, hidden_a, hidden_b);
    if (inside_a != inside_b) later_share = inside_b ? 1.0h : 0.0h;
    half3 colour = mix(crisp(earlier, a), crisp(later, b), later_share);
    // several motions fit alike: their mean instead of a torn choice
    if (weight > 0.0h) colour = mix(sum / weight, colour, saturate((top / weight - 0.5h) * 2.5h));
    return half4(colour, 1);
}
)MSL";

}  // namespace vitreo::graphics
