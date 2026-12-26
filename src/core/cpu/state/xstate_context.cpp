// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - extended-state (XState) CONTEXT records

/// @file xstate_context.cpp
/// @brief See xstate_context.hpp for the measured contract.

#include "core/cpu/state/xstate_context.hpp"

#include "core/cpu/cpuid_synth.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"

#include <cstring>

namespace vitreo::cpu {
namespace {

constexpr u32 kAmd64Flag = 0x00100000;
constexpr u32 kI386Flag = 0x00010000;
constexpr u32 kArchMask = kAmd64Flag | kI386Flag;
constexpr u32 kKernelCet = 0x80;
constexpr u32 kExceptionActive = 0x08000000;
constexpr u32 kServiceActive = 0x10000000;
constexpr u32 kUnwoundToCall = 0x20000000;
constexpr u32 kExceptionRequest = 0x40000000;
constexpr u32 kExceptionReporting = 0x80000000;
constexpr u32 kExtendedRegisters = 0x20;  // i386 CONTEXT_EXTENDED_REGISTERS
constexpr u32 kFloatingPoint = 0x08;
constexpr u32 kAvxFeature = 2;            // XSTATE_AVX: YMM0-15 upper halves
constexpr u32 kNoXStateOffset = 0x21;     // measured XState chunk offset w/o XState

struct Range {
    u32 offset;
    u32 bytes;
};
struct Group {
    u32 bit;
    Range ranges[4];
};

/// winnt.h CONTEXT layouts. The groups are the fields winnt.h assigns to each
/// CONTEXT_* flag (CopyContext copies exactly those).
struct ArchInfo {
    u32 arch_flag;
    u32 size;
    u32 flags_offset;
    u32 align;
    u32 fx_offset;   // the FXSAVE image: FltSave (AMD64) / ExtendedRegisters (i386)
    u32 xmm_bytes;   // XMM registers in the legacy SSE area
    u32 groups;      // valid group bits besides XSTATE
    u32 control;     // accepted control bits
    Group group[6];
};

constexpr ArchInfo kX64{
    kAmd64Flag, 0x4D0, 0x30, 16, 0x100, 16 * 16, 0x1F,
    kExceptionActive | kServiceActive | kUnwoundToCall | kExceptionRequest |
        kExceptionReporting,
    {
        {0x01, {{0x38, 2}, {0x42, 6}, {0x98, 8}, {0xF8, 8}}},  // SegCs, SegSs+EFlags, Rsp, Rip
        {0x02, {{0x78, 0x20}, {0xA0, 0x58}}},  // Rax..Rbx, Rbp..R15
        {0x04, {{0x3A, 0x08}, {0, 0}}},      // SegDs, SegEs, SegFs, SegGs
        {0x08, {{0x34, 0x04}, {0x100, 0x200}}},  // MxCsr, FltSave
        {0x10, {{0x48, 0x30}, {0x4A8, 0x28}}},  // Dr0-3/6/7, DebugControl, LastBranch/Exception
        {0, {}},
    }};

constexpr ArchInfo kX86{
    kI386Flag, 0x2CC, 0x00, 4, 0xCC, 8 * 16, 0x3F,
    kExceptionActive | kServiceActive | kExceptionRequest | kExceptionReporting,
    {
        {0x01, {{0xB4, 0x18}, {0, 0}}},   // Ebp, Eip, SegCs, EFlags, Esp, SegSs
        {0x02, {{0x9C, 0x18}, {0, 0}}},   // Edi, Esi, Ebx, Edx, Ecx, Eax
        {0x04, {{0x8C, 0x10}, {0, 0}}},   // SegGs, SegFs, SegEs, SegDs
        {0x08, {{0x1C, 0x70}, {0, 0}}},   // FloatSave
        {0x10, {{0x04, 0x18}, {0, 0}}},   // Dr0-3, Dr6, Dr7
        {0x20, {{0xCC, 0x200}, {0, 0}}},  // ExtendedRegisters
    }};

const ArchInfo& info(ContextArch arch) { return arch == ContextArch::X64 ? kX64 : kX86; }

u64 align_up(u64 v, u64 a) { return (v + a - 1) & ~(a - 1); }

/// Offset of @p feature from the XSAVE header in compacted form for
/// @p mask (Intel SDM Vol. 1 13.4.3), or the end of the area for feature 64.
u32 compacted_offset(const XStateConfig& c, u64 mask, u32 feature) {
    u32 off = kXStateLegacyBytes + kXStateHeaderBytes;
    for (u32 i = 2; i < feature && i < 64; ++i) {
        if (((mask >> i) & 1u) == 0) continue;
        if ((c.aligned >> i) & 1u) off = static_cast<u32>(align_up(off, 64));
        off += c.size[i];
    }
    if (feature < 64 && ((c.aligned >> feature) & 1u)) {
        off = static_cast<u32>(align_up(off, 64));
    }
    return off - kXStateLegacyBytes;
}

/// XState.Length for an area holding @p mask (compacted) or every enabled
/// feature (standard form).
u32 xstate_length(const XStateConfig& c, u64 mask) {
    if (c.compaction) return compacted_offset(c, mask, 64);
    return c.standard_size - kXStateLegacyBytes;
}

u32 feature_offset(const XStateConfig& c, u64 compaction_mask, u32 feature) {
    if (c.compaction) return compacted_offset(c, compaction_mask, feature);
    return c.offset[feature] - kXStateLegacyBytes;
}

/// The XSAVE header of a record, as its CONTEXT_EX describes it.
struct XArea {
    GuestAddr header = 0;
    u32 length = 0;
    u64 mask = 0;
    u64 compaction = 0;
};

bool read_area(const GuestMemory& memory, GuestAddr record, u32 context_size, XArea& a) {
    const GuestAddr ex = record + context_size;
    const auto off = memory.read_u32(ex + 16);
    const auto len = memory.read_u32(ex + 20);
    if (!off || !len) return false;
    a.length = len.value();
    if (a.length < kXStateHeaderBytes) return false;
    a.header = static_cast<GuestAddr>(
        static_cast<i64>(ex) + static_cast<i32>(off.value()));
    const auto mask = memory.read_u64(a.header);
    const auto comp = memory.read_u64(a.header + 8);
    if (!mask || !comp) return false;
    a.mask = mask.value();
    a.compaction = comp.value();
    return true;
}

/// Features the area can hold.
u64 area_features(const XStateConfig& c, const XArea& a) {
    u64 have = c.enabled & ~kXStateLegacyMask;
    if (c.compaction) {
        if ((a.compaction & kXStateCompactionFlag) == 0) return 0;
        have &= a.compaction;
    }
    return have;
}

bool feature_fits(const XStateConfig& c, const XArea& a, u32 feature) {
    return feature_offset(c, a.compaction, feature) + c.size[feature] <= a.length;
}

bool read_flags(const GuestMemory& memory, GuestAddr context, ContextArch process,
                u32& flags) {
    const auto f = memory.read_u32(context + info(process).flags_offset);
    if (!f) return false;
    flags = f.value();
    return true;
}

bool has_xstate(const ArchInfo& a, u32 flags) {
    return (flags & (a.arch_flag | kContextXState)) == (a.arch_flag | kContextXState);
}

} // namespace

XStateConfig xstate_config_from_cpuid(bool long_mode) noexcept {
    XStateConfig c;
    u32 a = 0, b = 0, cx = 0, d = 0;
    ops::synth_cpuid(1, 0, long_mode, a, b, cx, d);
    const bool osxsave = ((cx >> 27) & 1u) != 0;
    if (!osxsave) return c;
    ops::synth_cpuid(0x0D, 0, long_mode, a, b, cx, d);
    c.enabled = (static_cast<u64>(d) << 32 | a) | kXStateLegacyMask;
    c.standard_size = b;
    ops::synth_cpuid(0x0D, 1, long_mode, a, b, cx, d);
    c.compaction = ((a >> 1) & 1u) != 0;
    for (u32 i = 2; i < 64; ++i) {
        if (((c.enabled >> i) & 1u) == 0) continue;
        ops::synth_cpuid(0x0D, i, long_mode, a, b, cx, d);
        c.size[i] = a;
        c.offset[i] = b;
        if ((cx >> 1) & 1u) c.aligned |= 1ull << i;
    }
    return c;
}

const XStateConfig& guest_xstate_config(bool long_mode) noexcept {
    static const XStateConfig k64 = xstate_config_from_cpuid(true);
    static const XStateConfig k32 = xstate_config_from_cpuid(false);
    return long_mode ? k64 : k32;
}

XStateStatus check_context_flags(u32 flags, ContextArch& arch) noexcept {
    const u32 archbits = flags & kArchMask;
    if (archbits != kAmd64Flag && archbits != kI386Flag) {
        return XStateStatus::InvalidParameter;
    }
    arch = archbits == kAmd64Flag ? ContextArch::X64 : ContextArch::X86;
    const ArchInfo& a = info(arch);
    u32 rest = flags & ~a.arch_flag;
    if (arch == ContextArch::X64 && (rest & kKernelCet) != 0) {
        return XStateStatus::NotSupported;
    }
    rest &= ~(a.groups | kContextXState | a.control);
    return rest == 0 ? XStateStatus::Ok : XStateStatus::InvalidParameter;
}

InitializeContextResult initialize_context(GuestMemory& memory, GuestAddr buffer, u32 flags,
                                           u32 length, const u64* compaction_mask,
                                           const XStateConfig& config) noexcept {
    InitializeContextResult r;
    ContextArch arch{};
    r.status = check_context_flags(flags, arch);
    if (r.status != XStateStatus::Ok) return r;
    const ArchInfo& a = info(arch);
    // Learn InitializeContext2: bits the system does not support may be
    // absent from the initialised ContextFlags. XState without any extended
    // feature enabled is such a bit.
    const u64 extended = config.enabled & ~kXStateLegacyMask;
    if (extended == 0) flags &= ~kContextXState;
    const bool xstate = (flags & kContextXState) != 0;
    const u64 cmask = (compaction_mask ? *compaction_mask : config.enabled) & config.enabled;
    const u32 xlen = xstate ? xstate_length(config, cmask) : 0;
    r.required = a.size + kContextExBytes + (xstate ? 63 + xlen : a.align - 1);
    if (buffer == 0 || length < r.required) {
        r.status = XStateStatus::InsufficientBuffer;
        return r;
    }
    const GuestAddr ctx = align_up(buffer, a.align);
    const GuestAddr ex = ctx + a.size;
    const i32 neg = -static_cast<i32>(a.size);
    u32 legacy = a.size;
    if (arch == ContextArch::X86 && (flags & kExtendedRegisters) == 0) {
        legacy = kX86.fx_offset;
    }
    u32 chunks[6] = {static_cast<u32>(neg), 0, static_cast<u32>(neg), legacy, kNoXStateOffset, 0};
    bool ok = true;
    if (xstate) {
        const GuestAddr header = align_up(ex + kContextExBytes, 64);
        chunks[4] = static_cast<u32>(header - ex);
        chunks[5] = xlen;
        chunks[1] = static_cast<u32>(header + xlen - ctx);
        u8 zeros[kXStateHeaderBytes] = {};
        ok = memory.write_bytes(header, zeros, sizeof(zeros)).is_ok();
        const u64 comp = config.compaction ? (kXStateCompactionFlag | cmask) : 0;
        ok = ok && memory.write_u64(header + 8, comp).is_ok();
    } else {
        chunks[1] = a.size + kContextExBytes;
    }
    for (u32 i = 0; i < 6 && ok; ++i) ok = memory.write_u32(ex + i * 4, chunks[i]).is_ok();
    ok = ok && memory.write_u32(ctx + a.flags_offset, flags).is_ok();
    if (!ok) {
        r.status = XStateStatus::Fault;
        return r;
    }
    r.context = ctx;
    return r;
}

GuestAddr locate_xstate_feature(GuestMemory& memory, GuestAddr context, ContextArch process,
                                u32 feature, u32& length,
                                const XStateConfig& config) noexcept {
    const ArchInfo& a = info(process);
    u32 flags = 0;
    if (context == 0 || !read_flags(memory, context, process, flags)) return 0;
    if ((flags & a.arch_flag) != a.arch_flag) return 0;
    // The legacy areas are the CONTEXT's own FXSAVE image (measured: present
    // whichever groups the record selects).
    if (feature == 0) {
        length = 160;
        return context + a.fx_offset;
    }
    if (feature == 1) {
        length = a.xmm_bytes;
        return context + a.fx_offset + 160;
    }
    if (feature >= 64 || !has_xstate(a, flags)) return 0;
    XArea area;
    if (!read_area(memory, context, a.size, area)) return 0;
    if (((area_features(config, area) >> feature) & 1u) == 0) return 0;
    if (!feature_fits(config, area, feature)) return 0;
    length = config.size[feature];
    return area.header + feature_offset(config, area.compaction, feature);
}

XStateStatus get_xstate_features_mask(GuestMemory& memory, GuestAddr context,
                                      ContextArch process, u64& mask,
                                      const XStateConfig& config) noexcept {
    const ArchInfo& a = info(process);
    u32 flags = 0;
    if (!read_flags(memory, context, process, flags)) return XStateStatus::Fault;
    if ((flags & a.arch_flag) != a.arch_flag) return XStateStatus::NotSupported;
    // Measured (xstate_context_groups_probe): the legacy bits follow the
    // group holding the FXSAVE image -- FLOATING_POINT on AMD64,
    // EXTENDED_REGISTERS on i386.
    const u32 legacy_group = process == ContextArch::X64 ? kFloatingPoint : kExtendedRegisters;
    u64 result = (flags & legacy_group) ? kXStateLegacyMask : 0;
    if (has_xstate(a, flags)) {
        XArea area;
        if (!read_area(memory, context, a.size, area)) return XStateStatus::Fault;
        result |= area.mask & area_features(config, area);
    }
    mask = result;
    return XStateStatus::Ok;
}

XStateStatus set_xstate_features_mask(GuestMemory& memory, GuestAddr context,
                                      ContextArch process, u64 mask,
                                      const XStateConfig& config) noexcept {
    const ArchInfo& a = info(process);
    u32 flags = 0;
    if (!read_flags(memory, context, process, flags)) return XStateStatus::Fault;
    if ((flags & a.arch_flag) != a.arch_flag) return XStateStatus::NotSupported;
    // Learn: features the processor does not enable are silently ignored;
    // the legacy bits are the CONTEXT's own groups and are not recorded.
    const u64 wanted = mask & config.enabled & ~kXStateLegacyMask;
    if (!has_xstate(a, flags)) {
        return wanted == 0 ? XStateStatus::Ok : XStateStatus::InvalidParameter;
    }
    XArea area;
    if (!read_area(memory, context, a.size, area)) return XStateStatus::Fault;
    const u64 stored = wanted & area_features(config, area);
    return memory.write_u64(area.header, stored).is_ok() ? XStateStatus::Ok
                                                         : XStateStatus::Fault;
}

XStateStatus copy_context(GuestMemory& memory, GuestAddr destination, u32 flags,
                          GuestAddr source, ContextArch process,
                          const XStateConfig& config) noexcept {
    ContextArch arch{};
    const XStateStatus check = check_context_flags(flags, arch);
    if (check != XStateStatus::Ok) return check;
    if (arch != process) return XStateStatus::InvalidParameter;
    const ArchInfo& a = info(process);
    u32 sflags = 0, dflags = 0;
    if (!read_flags(memory, source, process, sflags) ||
        !read_flags(memory, destination, process, dflags)) {
        return XStateStatus::Fault;
    }
    // Learn: data the source does not hold, or the caller did not ask for,
    // stays as it is in the destination.
    const u32 groups = flags & sflags & (a.groups | kContextXState);
    XArea src_area, dst_area;
    u64 copy_mask = 0;
    if ((groups & kContextXState) != 0) {
        if (!has_xstate(a, dflags)) return XStateStatus::MoreData;
        if (!read_area(memory, source, a.size, src_area) ||
            !read_area(memory, destination, a.size, dst_area)) {
            return XStateStatus::Fault;
        }
        copy_mask = src_area.mask & area_features(config, src_area);
        for (u32 i = 2; i < 64; ++i) {
            if (((copy_mask >> i) & 1u) == 0) continue;
            if (((area_features(config, dst_area) >> i) & 1u) == 0 ||
                !feature_fits(config, dst_area, i) || !feature_fits(config, src_area, i)) {
                return XStateStatus::MoreData;
            }
        }
    }
    u8 bytes[0x200];
    for (const Group& g : a.group) {
        if (g.bit == 0 || (groups & g.bit) == 0) continue;
        for (const Range& r : g.ranges) {
            if (r.bytes == 0) continue;
            if (!memory.read_bytes(source + r.offset, bytes, r.bytes).is_ok() ||
                !memory.write_bytes(destination + r.offset, bytes, r.bytes).is_ok()) {
                return XStateStatus::Fault;
            }
        }
    }
    if ((groups & kContextXState) != 0) {
        for (u32 i = 2; i < 64; ++i) {
            if (((copy_mask >> i) & 1u) == 0) continue;
            for (u32 done = 0; done < config.size[i]; done += sizeof(bytes)) {
                const u32 n = std::min<u32>(sizeof(bytes), config.size[i] - done);
                const u32 so = feature_offset(config, src_area.compaction, i) + done;
                const u32 dofs = feature_offset(config, dst_area.compaction, i) + done;
                if (!memory.read_bytes(src_area.header + so, bytes, n).is_ok() ||
                    !memory.write_bytes(dst_area.header + dofs, bytes, n).is_ok()) {
                    return XStateStatus::Fault;
                }
            }
        }
        if (!memory.write_u64(dst_area.header, copy_mask).is_ok()) return XStateStatus::Fault;
    }
    const u32 new_flags = dflags | a.arch_flag | groups;
    if (!memory.write_u32(destination + a.flags_offset, new_flags).is_ok()) {
        return XStateStatus::Fault;
    }
    return XStateStatus::Ok;
}

bool store_xstate(GuestMemory& memory, GuestAddr record, u32 context_size,
                  const CpuState& cpu, const XStateConfig& config) noexcept {
    XArea area;
    if (!read_area(memory, record, context_size, area)) return false;
    const u64 requested = area.mask & area_features(config, area);
    u64 in_use = 0;
    if ((requested >> kAvxFeature) & 1u) {
        if (!feature_fits(config, area, kAvxFeature)) return false;
        // XINUSE[2] (Intel SDM Vol. 1 13.6): clear only when the upper
        // halves are in their initial (zero) configuration.
        u8 image[sizeof(cpu.avx.ymm_high)];
        std::memcpy(image, cpu.avx.ymm_high, sizeof(image));
        bool zero = true;
        for (u8 b : image) zero = zero && b == 0;
        if (!zero) {
            in_use |= 1ull << kAvxFeature;
            const u32 n = std::min<u32>(sizeof(image), config.size[kAvxFeature]);
            if (!memory.write_bytes(area.header +
                                        feature_offset(config, area.compaction, kAvxFeature),
                                    image, n).is_ok()) {
                return false;
            }
        }
    }
    return memory.write_u64(area.header, requested & in_use).is_ok();
}

bool load_xstate(GuestMemory& memory, GuestAddr record, u32 context_size, CpuState& cpu,
                 const XStateConfig& config) noexcept {
    XArea area;
    if (!read_area(memory, record, context_size, area)) return false;
    const u64 present = area.mask & area_features(config, area);
    if ((present >> kAvxFeature) & 1u) {
        if (!feature_fits(config, area, kAvxFeature)) return false;
        u8 image[sizeof(cpu.avx.ymm_high)] = {};
        const u32 n = std::min<u32>(sizeof(image), config.size[kAvxFeature]);
        if (!memory.read_bytes(area.header +
                                   feature_offset(config, area.compaction, kAvxFeature),
                               image, n).is_ok()) {
            return false;
        }
        std::memcpy(cpu.avx.ymm_high, image, sizeof(image));
    }
    return true;
}

} // namespace vitreo::cpu
