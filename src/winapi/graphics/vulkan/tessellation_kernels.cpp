// SPDX-License-Identifier: LGPL-2.1-only
#include "winapi/graphics/vulkan/tessellation_kernels.hpp"

#include "graphics/shaders/tessellator.hpp"

namespace vitreo::winapi::inline vulkan::tess_kernels {
namespace {

namespace g = ::vitreo::graphics;

/// The shared memory in Metal's words. Its constants are defined ahead of
/// it, from tessellation_kernels.hpp and the shader rewrites' headers.
constexpr const char* kShared = R"(
struct DrawBlock {
    uint head[16];
    uint params[8];
    uint after_params[8];
    uint command[5];
    uint unused[3];
    uint uncounted[8];
    ulong counts;
    ulong indices;
    ulong unused_words[6];
    ulong after[12];
    ulong unused_table[4];
    ulong table[11];
};
struct Setup {
    ulong draw;
    ulong args;
    ulong control;
    ulong arena;
    ulong command;
    uint arena_slots;
    uint factor_units;
    uint indexed;
    uint index_elements;
    uint control_points;
    uint input_slots;
    uint patch_slots;
    uint patches_per_group;
    uint factor_words;
    uint form;
    uint domain;
    uint partitioning;
    uint primitive;
    uint evaluated_slots;
    uint invocations;
    uint max_vertices;
    uint indices;
    uint record_slots;
    uint position_slot;
    uint write;
};
inline device uint* words_at(ulong address) { return reinterpret_cast<device uint*>(address); }
)";

constexpr const char* kArena = R"(
// `slots` of the arena's 16-byte slots (or factor units): all of them, or
// none and false. A failed exchange means another draw got its own, so the
// loop is as long as the draws beside this one are many.
inline bool take(device uint* control, uint counter, uint limit, ulong slots, thread uint& at) {
    device atomic_uint* used = reinterpret_cast<device atomic_uint*>(control + counter);
    at = atomic_load_explicit(used, memory_order_relaxed);
    for (uint tries = 0u; tries < 65536u; ++tries) {
        if (at > limit || slots > ulong(limit - at)) break;
        if (atomic_compare_exchange_weak_explicit(used, &at, at + uint(slots), memory_order_relaxed,
                                                  memory_order_relaxed)) return true;
    }
    atomic_fetch_add_explicit(reinterpret_cast<device atomic_uint*>(control + CONTROL_MISSING),
                              uint(min(slots >> 12, ulong(0x00FFFFFFu))) + 1u, memory_order_relaxed);
    return false;
}
inline void groups(device uint* args, uint at, ulong threads, uint local) {
    args[at] = uint((threads + local - 1u) / local);
    args[at + 1u] = 1u;
    args[at + 2u] = 1u;
}
)";

constexpr const char* kFill = R"(
struct Fill {
    ulong address;
    uint count;
    uint unused;
    uint words[8];
};
kernel void vitreo_vk_tess_fill(constant Fill& fill [[buffer(0)]]) {
    for (uint i = 0u; i < min(fill.count, 8u); ++i) words_at(fill.address)[i] = fill.words[i];
}
)";

constexpr const char* kResolve = R"(
kernel void vitreo_vk_tess_resolve(constant Setup& d [[buffer(0)]]) {
    device DrawBlock& draw = *reinterpret_cast<device DrawBlock*>(d.draw);
    device uint* args = words_at(d.args);
    device uint* control = words_at(d.control);
    device const uint* command = words_at(d.command);
    const uint first = command[2];
    // An incomplete last patch is ignored; so is one whose indices lie past
    // the index buffer.
    uint per_instance = command[0] / d.control_points;
    if (d.indexed != 0u) {
        const uint left = first < d.index_elements ? d.index_elements - first : 0u;
        per_instance = min(per_instance, left / d.control_points);
    }
    ulong patches = ulong(per_instance) * command[1];
    const bool native = d.form == FORM_PATCH;
    const uint per_unit = FACTOR_UNIT_WORDS / d.factor_words;
    ulong records = 0ul, blocks = 0ul, factors = 0ul;
    uint at = 0u, unit = 0u;
    bool dropped = patches == 0ul;
    if (patches > 0x0FFFFFFFul) {
        atomic_fetch_add_explicit(reinterpret_cast<device atomic_uint*>(control + CONTROL_MISSING), 0x00FFFFFFu,
                                  memory_order_relaxed);
        dropped = true;
    }
    if (!dropped) {
        const ulong run = d.patches_per_group;
        records = patches * d.control_points * d.input_slots;
        blocks = (patches + run - 1ul) / run * run * d.patch_slots;
        ulong slots = records + blocks;
        if (!native) {
            factors = (patches * d.factor_words + 3ul) / 4ul;
            slots += factors + (patches * 2ul + 3ul) / 4ul;
        }
        dropped = !take(control, CONTROL_USED, d.arena_slots, slots, at);
        if (!dropped && native) {
            const uint units = uint((patches + per_unit - 1u) / per_unit);
            dropped = !take(control, CONTROL_FACTORS, d.factor_units, units, unit);
        }
    }
    if (dropped) patches = 0ul;
    const uint count = uint(patches);
    const uint start = native ? unit * per_unit : 0u;
    draw.head[HEAD_POSITIONS] = per_instance * d.control_points;
    draw.head[HEAD_INSTANCES] = dropped ? 0u : command[1];
    draw.head[HEAD_FIRST] = first;
    draw.head[HEAD_VERTEX_OFFSET] = d.indexed != 0u ? command[3] : 0u;
    draw.head[HEAD_FIRST_INSTANCE] = command[d.indexed != 0u ? 4u : 3u];
    draw.head[HEAD_POINTS] = 0u;
    draw.head[HEAD_INDICES] = 0u;
    draw.head[HEAD_PRIMITIVES] = 0u;
    draw.head[HEAD_PATCHES] = count;
    draw.head[HEAD_PATCHES_PER_INSTANCE] = max(per_instance, 1u);
    draw.head[HEAD_FIRST_PATCH] = start;
    draw.params[PARAM_THREADS] = count * d.control_points;
    const ulong base = d.arena + ulong(at) * 16ul;
    const ulong patch_blocks = base + records * 16ul;
    draw.table[SLOT_RECORDS_IN] = base;
    draw.table[SLOT_PATCHES] = patch_blocks;
    if (native) {
        draw.table[SLOT_FACTORS] = d.arena + ulong(unit) * (FACTOR_UNIT_WORDS * 4u);
    } else {
        draw.table[SLOT_FACTORS] = patch_blocks + blocks * 16ul;
        draw.counts = patch_blocks + (blocks + factors) * 16ul;
    }
    groups(args, ARGS_VERTEX, ulong(count) * d.control_points, STAGE_THREADS);
    groups(args, ARGS_CONTROL, count, d.patches_per_group);
    groups(args, ARGS_PATCHES, count, PATCH_THREADS);
    groups(args, ARGS_EVALUATE, 0ul, STAGE_THREADS);
    groups(args, ARGS_GEOMETRY, 0ul, STAGE_THREADS);
    // {patches, instances, first patch, first instance}, or an indexed
    // draw's, which `place` writes.
    args[ARGS_DRAW] = native ? count : 0u;
    args[ARGS_DRAW + 1u] = 1u;
    args[ARGS_DRAW + 2u] = native ? start : 0u;
    args[ARGS_DRAW + 3u] = 0u;
    args[ARGS_DRAW + 4u] = 0u;
}
)";

constexpr const char* kPlace = R"(
kernel void vitreo_vk_tess_place(constant Setup& d [[buffer(0)]], uint t [[thread_index_in_threadgroup]]) {
    threadgroup uint sums[PLACE_THREADS][2];
    threadgroup uint dropped;
    device DrawBlock& draw = *reinterpret_cast<device DrawBlock*>(d.draw);
    device uint* counts = words_at(draw.counts);
    const uint patches = draw.head[HEAD_PATCHES];
    const uint chunk = (patches + PLACE_THREADS - 1u) / PLACE_THREADS;
    const uint begin = min(t * chunk, patches);
    const uint end = min(begin + chunk, patches);
    uint points = 0u, indices = 0u;
    for (uint i = begin; i < end; ++i) {
        points += counts[2u * i];
        indices += counts[2u * i + 1u];
    }
    sums[t][0] = points;
    sums[t][1] = indices;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (t == 0u) {
        ulong all_points = 0ul, all_indices = 0ul;
        for (uint i = 0u; i < PLACE_THREADS; ++i) {
            const uint p = sums[i][0], n = sums[i][1];
            sums[i][0] = uint(all_points);
            sums[i][1] = uint(all_indices);
            all_points += p;
            all_indices += n;
        }
        const uint corners = d.primitive == 1u ? 1u : d.primitive == 2u ? 2u : 3u;
        const bool expands = d.form == FORM_KERNEL;
        const ulong primitives = all_indices / corners;
        // A geometry kernel reads the indices as its assembled primitives,
        // after a header of its own.
        const ulong index_slots = (HEAD_WORDS + all_indices + 3ul) / 4ul;
        const ulong evaluated = expands ? all_points * d.evaluated_slots : 0ul;
        const ulong threads = expands ? primitives * d.invocations : 0ul;
        const ulong emitted = expands ? (1ul + threads * d.max_vertices) * d.record_slots : 0ul;
        const ulong listed = (threads * d.indices + 3ul) / 4ul;
        uint at = 0u;
        bool over = all_points == 0ul;
        if (!over) {
            over = threads > 0xFFFFFFFFul ||
                   !take(words_at(d.control), CONTROL_USED, d.arena_slots,
                         all_points + index_slots + evaluated + emitted + listed, at);
        }
        dropped = over ? 1u : 0u;
        device uint* args = words_at(d.args);
        if (over) {
            args[ARGS_PATCHES] = 0u;
        } else {
            const ulong point_words = d.arena + ulong(at) * 16ul;
            const ulong header = point_words + all_points * 16ul;
            const ulong evaluated_words = header + index_slots * 16ul;
            const ulong emitted_words = evaluated_words + evaluated * 16ul;
            const ulong listed_words = emitted_words + emitted * 16ul;
            draw.head[HEAD_POINTS] = uint(all_points);
            draw.head[HEAD_INDICES] = uint(all_indices);
            draw.head[HEAD_PRIMITIVES] = uint(primitives);
            draw.table[SLOT_POINTS] = point_words;
            draw.indices = header + HEAD_WORDS * 4u;
            ulong drawn_from = draw.indices;
            ulong drawn = all_indices;
            if (expands) {
                device uint* words = words_at(header);
                for (uint i = 0u; i < HEAD_WORDS; ++i) words[i] = 0u;
                words[HEAD_POSITIONS] = uint(all_points);
                words[HEAD_INSTANCES] = 1u;
                words[HEAD_PRIMITIVES_IN] = uint(primitives);
                draw.table[SLOT_RECORDS_OUT] = evaluated_words;
                draw.after[SLOT_RECORDS_IN] = evaluated_words;
                draw.after[SLOT_ASSEMBLY] = header;
                draw.after[SLOT_RECORDS_OUT] = emitted_words;
                draw.after[SLOT_INDICES_OUT] = listed_words;
                draw.after_params[PARAM_THREADS] = uint(threads);
                // Record 0 is the dead vertex every unused index names: x =
                // 2w lies outside the clip volume whatever the depth clamp.
                device float4* dead = reinterpret_cast<device float4*>(emitted_words);
                for (uint i = 0u; i < d.record_slots; ++i) dead[i] = float4(0.0f);
                dead[d.position_slot] = float4(2.0f, 0.0f, 0.0f, 1.0f);
                groups(args, ARGS_EVALUATE, all_points, STAGE_THREADS);
                groups(args, ARGS_GEOMETRY, threads, STAGE_THREADS);
                drawn_from = listed_words;
                drawn = threads * d.indices;
            }
            args[ARGS_DRAW] = uint(drawn);
            args[ARGS_DRAW + 2u] = uint((drawn_from - d.arena) / 4ul);
        }
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (dropped != 0u) return;
    uint point = sums[t][0], index = sums[t][1];
    for (uint i = begin; i < end; ++i) {
        const uint p = counts[2u * i], n = counts[2u * i + 1u];
        counts[2u * i] = point;
        counts[2u * i + 1u] = index;
        point += p;
        index += n;
    }
}
)";

constexpr const char* kPatch = R"(
kernel void vitreo_vk_tess_patch(constant Setup& d [[buffer(0)]], uint patch_index [[thread_position_in_grid]]) {
    device DrawBlock& draw = *reinterpret_cast<device DrawBlock*>(d.draw);
    if (patch_index >= draw.head[HEAD_PATCHES]) return;
    device const float* factors = reinterpret_cast<device const float*>(draw.table[SLOT_FACTORS]);
    device uint* counts = words_at(draw.counts);
    float levels[8];
    for (uint i = 0u; i < 8u; ++i) levels[i] = i < d.factor_words ? factors[patch_index * d.factor_words + i] : 0.0f;
    TessState s;
    s.sink.points = words_at(draw.table[SLOT_POINTS]);
    s.sink.indices = words_at(draw.indices);
    s.sink.primitive_ids = nullptr;
    s.sink.point_base = d.write != 0u ? counts[2u * patch_index] : 0u;
    s.sink.index_base = d.write != 0u ? counts[2u * patch_index + 1u] : 0u;
    s.sink.patch_index = patch_index;
    s.sink.primitive_id = patch_index % draw.head[HEAD_PATCHES_PER_INSTANCE];
    s.sink.write = d.write;
    s.sink.write_primitive_ids = 0u;
    tess_patch(s, d.domain, d.partitioning, d.primitive, levels);
    if (d.write == 0u) {
        counts[2u * patch_index] = uint(s.numPoints);
        counts[2u * patch_index + 1u] = uint(s.numIndices);
    }
}
)";

std::string constants() {
    std::string text;
    const auto define = [&](const char* name, u32 value) {
        text += std::string("#define ") + name + " " + std::to_string(value) + "u\n";
    };
    define("HEAD_POSITIONS", g::kGsHeadPositions);
    define("HEAD_INSTANCES", g::kGsHeadInstances);
    define("HEAD_PRIMITIVES_IN", g::kGsHeadPrimitives);
    define("HEAD_FIRST", g::kGsHeadFirst);
    define("HEAD_VERTEX_OFFSET", g::kGsHeadVertexOffset);
    define("HEAD_FIRST_INSTANCE", g::kGsHeadFirstInstance);
    define("HEAD_WORDS", g::kGsHeadWords);
    define("HEAD_POINTS", g::kTessHeadPoints);
    define("HEAD_INDICES", g::kTessHeadIndices);
    define("HEAD_PRIMITIVES", g::kTessHeadPrimitives);
    define("HEAD_PATCHES", g::kTessHeadPatches);
    define("HEAD_PATCHES_PER_INSTANCE", g::kTessHeadPatchesPerInstance);
    define("HEAD_FIRST_PATCH", g::kTessHeadFirstPatch);
    define("PARAM_THREADS", g::kGsParamThreads);
    define("SLOT_RECORDS_IN", slot_of(g::kGsBindingRecordsIn));
    define("SLOT_ASSEMBLY", slot_of(g::kGsBindingAssembly));
    define("SLOT_RECORDS_OUT", slot_of(g::kGsBindingRecordsOut));
    define("SLOT_INDICES_OUT", slot_of(g::kGsBindingIndicesOut));
    define("SLOT_PATCHES", slot_of(g::kTessBindingPatches));
    define("SLOT_FACTORS", slot_of(g::kTessBindingFactors));
    define("SLOT_POINTS", slot_of(g::kTessBindingPoints));
    define("ARGS_VERTEX", kArgsVertex);
    define("ARGS_CONTROL", kArgsControl);
    define("ARGS_PATCHES", kArgsPatches);
    define("ARGS_EVALUATE", kArgsEvaluate);
    define("ARGS_GEOMETRY", kArgsGeometry);
    define("ARGS_DRAW", kArgsDraw);
    define("CONTROL_USED", kControlUsed);
    define("CONTROL_FACTORS", kControlFactors);
    define("CONTROL_MISSING", kControlMissing);
    define("FACTOR_UNIT_WORDS", kFactorUnitBytes / 4);
    define("FORM_PATCH", static_cast<u32>(g::TessellationForm::Patch));
    define("FORM_KERNEL", static_cast<u32>(g::TessellationForm::Kernel));
    define("STAGE_THREADS", g::kGsKernelLocalSize);
    define("PATCH_THREADS", kPatchThreads);
    define("PLACE_THREADS", kPlaceThreads);
    return text;
}

} // namespace

const char* entry_point(Kernel kernel) {
    switch (kernel) {
    case Kernel::Fill: return "vitreo_vk_tess_fill";
    case Kernel::Resolve: return "vitreo_vk_tess_resolve";
    case Kernel::Patch: return "vitreo_vk_tess_patch";
    case Kernel::Place: return "vitreo_vk_tess_place";
    }
    return "";
}

std::string source(Kernel kernel) {
    // The tessellator only where it runs: it takes a while to compile.
    std::string text = kernel == Kernel::Patch ? g::tess::tessellator_msl()
                                               : std::string("#include <metal_stdlib>\nusing namespace metal;\n");
    text += constants();
    text += kShared;
    if (kernel == Kernel::Resolve || kernel == Kernel::Place) text += kArena;
    text += kernel == Kernel::Fill      ? kFill
            : kernel == Kernel::Resolve ? kResolve
            : kernel == Kernel::Patch   ? kPatch
                                        : kPlace;
    return text;
}

} // namespace vitreo::winapi::vulkan::tess_kernels
