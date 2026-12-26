// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - extended-state (XState) CONTEXT records: CONTEXT_EX and the
// XSAVE area behind a CONTEXT

#pragma once

/// @file xstate_context.hpp
/// @brief The CONTEXT_EX / XSAVE-area contract of InitializeContext(2),
///        LocateXStateFeature, Get/SetXStateFeaturesMask and CopyContext, and
///        the CONTEXT_XSTATE group of Get/SetThreadContext.
///
/// Every number that depends on the processor comes from an XStateConfig,
/// and the guest's comes from Vitreo's own CPUID (leaf 1 OSXSAVE, leaf 0Dh),
/// the same identity XGETBV and KUSER_SHARED_DATA.XState report.
///
/// Measured on Windows 11 (tools/oracle_probe/xstate_context_probe.c and
/// xstate_context_groups_probe.c, x64 and x86, .expected alongside):
///  - CONTEXT_EX {All, Legacy, XState} chunks (LONG Offset, DWORD Length)
///    follow the CONTEXT; the structure occupies 0x20 bytes. All and Legacy
///    start at -sizeof(CONTEXT). Legacy.Length is 0x4D0 for an AMD64 record,
///    and 0x2CC (with CONTEXT_EXTENDED_REGISTERS) or 0xCC for an i386 one.
///    Without XState, XState = {0x21, 0} and All.Length = CONTEXT + 0x20.
///  - The CONTEXT is aligned to 16 (AMD64) or 4 (i386); the XSAVE header to 64.
///    The required length is CONTEXT + 0x20 + (XState ? 63 + XState.Length :
///    alignment - 1), and a successful call stores it back.
///  - XState.Length is the XSAVE area minus the 512-byte legacy region (the
///    legacy state lives in the CONTEXT). With compaction (XSAVEC) the header
///    CompactionMask is bit 63 | (mask & enabled), and InitializeContext2's
///    mask selects which components get space; without compaction Learn says
///    the mask is unused and the area has the standard layout.
///  - Either process accepts a record of the other architecture.
#include <vitreo/types.hpp>

namespace vitreo {
class GuestMemory;
}

namespace vitreo::cpu {

struct CpuState;

inline constexpr u32 kContextXState = 0x40;         // CONTEXT_XSTATE group bit
inline constexpr u32 kContextExBytes = 0x20;        // measured CONTEXT_EX extent
inline constexpr u64 kXStateLegacyMask = 0x3;       // x87 | SSE
inline constexpr u64 kXStateCompactionFlag = 1ull << 63;
inline constexpr u32 kXStateLegacyBytes = 512;
inline constexpr u32 kXStateHeaderBytes = 64;

/// The processor's XSAVE identity, as CPUID leaf 0Dh describes it.
struct XStateConfig {
    u64 enabled = kXStateLegacyMask;  ///< XCR0: GetEnabledXStateFeatures
    bool compaction = false;          ///< CPUID.0D.1:EAX[1] (XSAVEC)
    u32 standard_size = kXStateLegacyBytes + kXStateHeaderBytes;  ///< 0D.0:EBX
    u64 aligned = 0;                  ///< 0D.i:ECX[1]: 64-aligned when compacted
    u32 offset[64] = {};              ///< 0D.i:EBX, standard-format offset
    u32 size[64] = {};                ///< 0D.i:EAX
};

/// The configuration Vitreo's synthesised CPUID reports.
[[nodiscard]] XStateConfig xstate_config_from_cpuid(bool long_mode) noexcept;
/// Cached xstate_config_from_cpuid.
[[nodiscard]] const XStateConfig& guest_xstate_config(bool long_mode) noexcept;

enum class ContextArch { X86, X64 };

enum class XStateStatus {
    Ok,
    InvalidParameter,    ///< ERROR_INVALID_PARAMETER
    NotSupported,        ///< ERROR_NOT_SUPPORTED
    InsufficientBuffer,  ///< ERROR_INSUFFICIENT_BUFFER
    MoreData,            ///< ERROR_MORE_DATA
    Fault,               ///< the record is not accessible guest memory
};

/// Validates ContextFlags for InitializeContext / CopyContext (measured):
/// exactly one architecture bit; groups 0x1F|0x40 (AMD64) or 0x3F|0x40 (i386);
/// CONTEXT_KERNEL_CET (0x80) on AMD64 is NotSupported; the control bits
/// EXCEPTION_ACTIVE, SERVICE_ACTIVE, EXCEPTION_REQUEST, EXCEPTION_REPORTING
/// (and UNWOUND_TO_CALL on AMD64 only) are accepted; anything else is
/// InvalidParameter. @p arch receives the record's architecture.
[[nodiscard]] XStateStatus check_context_flags(u32 flags, ContextArch& arch) noexcept;

struct InitializeContextResult {
    XStateStatus status = XStateStatus::Ok;
    u32 required = 0;       ///< stored to *ContextLength when status is Ok
                            ///< or InsufficientBuffer
    GuestAddr context = 0;  ///< the aligned CONTEXT inside the buffer
};

/// InitializeContext (@p compaction_mask == nullptr) / InitializeContext2.
/// @p buffer 0 is the size query.
[[nodiscard]] InitializeContextResult initialize_context(
    GuestMemory& memory, GuestAddr buffer, u32 flags, u32 length,
    const u64* compaction_mask, const XStateConfig& config) noexcept;

/// LocateXStateFeature: the feature's address, or 0 (then @p length is not
/// written). @p process is the calling process's architecture, which says
/// where the record's ContextFlags are.
[[nodiscard]] GuestAddr locate_xstate_feature(GuestMemory& memory, GuestAddr context,
                                              ContextArch process, u32 feature,
                                              u32& length,
                                              const XStateConfig& config) noexcept;

[[nodiscard]] XStateStatus get_xstate_features_mask(GuestMemory& memory, GuestAddr context,
                                                    ContextArch process, u64& mask,
                                                    const XStateConfig& config) noexcept;

[[nodiscard]] XStateStatus set_xstate_features_mask(GuestMemory& memory, GuestAddr context,
                                                    ContextArch process, u64 mask,
                                                    const XStateConfig& config) noexcept;

[[nodiscard]] XStateStatus copy_context(GuestMemory& memory, GuestAddr destination,
                                        u32 flags, GuestAddr source, ContextArch process,
                                        const XStateConfig& config) noexcept;

/// The CONTEXT_XSTATE group of a thread-context store: writes the features
/// the record's XSAVE header Mask selects (enabled ones only) and sets Mask to
/// those of them in use. @p context_size is sizeof(CONTEXT) for the record.
[[nodiscard]] bool store_xstate(GuestMemory& memory, GuestAddr record, u32 context_size,
                                const CpuState& cpu, const XStateConfig& config) noexcept;

/// The CONTEXT_XSTATE group of a thread-context load: features in the header
/// Mask are loaded; the others keep their values (Learn SetXStateFeaturesMask).
[[nodiscard]] bool load_xstate(GuestMemory& memory, GuestAddr record, u32 context_size,
                               CpuState& cpu, const XStateConfig& config) noexcept;

} // namespace vitreo::cpu
