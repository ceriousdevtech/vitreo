// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_transform_enum.hpp
/// @brief Transform enumeration: MFTEnum, MFTEnumEx, MFTEnum2 and
/// MFGetMFTMerit. The selection and ordering rules are a pure function over
/// a registration snapshot (no guest access, no locks), so every recorded
/// rule is unit-testable; the export-facing wrappers read and write the
/// guest arguments and build one new IMFActivate per result.
///
/// Contract sources: Learn MFTEnum, MFTEnumEx (flags, "Hardware Codecs",
/// sorting), MFTEnum2, MFGetMFTMerit; mfapi.h _MFT_ENUM_FLAG;
/// mf_m2_registry_probe "== Enumeration order", "== Matching", "== Enum
/// arguments", "== Local registration" ("local kinds", "local kinds2"),
/// "== Plugin control", "== MFGetMFTMerit"; mf_video_mft_probe /
/// mf_audio_mft_probe "Enumeration" rows. The rules each follows are listed
/// at enumerate_transforms().

#pragma once

#include <vitreo/common.hpp>
#include "winapi/core/marshaler.hpp"
#include "winapi/media/mfplat/mf_plugin_control.hpp"
#include "winapi/media/mfplat/mf_transform_registry.hpp"

#include <optional>
#include <vector>

namespace vitreo::winapi::inline mfplat {

struct MftEnumQuery {
    MfGuid category{};
    u32 flags{0};
    std::optional<MftTypeInfo> input, output;
    std::optional<std::vector<u8>> adapter_luid;  // MFTEnum2 MFT_ENUM_ADAPTER_LUID blob
    bool legacy_clsid_list{false};                // MFTEnum
};

/// HKLM\SOFTWARE\Microsoft\Windows Media Foundation\HardwareMFT
/// EnableDecoders / EnableEncoders / EnableVideoProcessors (Learn MFTEnumEx
/// "Hardware Codecs"): a missing value enables, 0 disables.
struct MftHardwareGate {
    bool decoders{true}, encoders{true}, video_processors{true};
};
[[nodiscard]] MftHardwareGate mft_read_hardware_gate(MfRegistry* reg, bool wow32);

/// Filters and orders @p s for @p q. Rules:
///  1. Flags 0 mean SYNCMFT|LOCALMFT|SORTANDFILTER (Learn). The query's
///     processing model is flags & (SYNCMFT|ASYNCMFT|HARDWARE), SYNCMFT when
///     none of the three is set (recorded "flags 0x10/0x8/0x400 ->
///     count=1 [CLSID_CMSH264DecoderMFT]", "MFT_ENUM_FLAG_HARDWARE -> count=0").
///  2. An entry's model is its flags & (SYNCMFT|ASYNCMFT), SYNCMFT for flags
///     0; a registry or packaged entry's HARDWARE bit is matched by a
///     HARDWARE query too (Learn), a local entry's never is (recorded "local
///     kinds2 MFTEnumEx(MFT_ENUM_FLAG_HARDWARE|MFT_ENUM_FLAG_LOCALMFT) ->
///     count=0" with SYNC|HARDWARE and ASYNC|HARDWARE locals). An entry with
///     no model (HARDWARE, FIELDOFUSE or TRANSCODE_ONLY alone) never matches
///     ("local kinds MFTEnumEx(ALL) -> [probe-c,factory-b,factory-a,...]").
///  3. Local entries only with LOCALMFT; FIELDOFUSE entries only with
///     FIELDOFUSE; TRANSCODE_ONLY entries are not excluded (recorded "local
///     kinds2 MFTEnumEx(MFT_ENUM_FLAG_LOCALMFT) -> [probe-f,...]"); hardware
///     entries only while the gate for their category is on; with an
///     adapter LUID only hardware entries whose MFT_ENUM_ADAPTER_LUID blob
///     equals it.
///  4. Types by mft_type_matches on input and output.
///  5. Without SORTANDFILTER: locals newest first ("local three factories
///     and probe-c unsorted -> [probe-c,factory-c,factory-b,factory-a,...]"),
///     then the registry in Categories order, then packaged entries
///     ("order video decoder flags 0x1 part 0: [...,packaged*8]").
///  6. With SORTANDFILTER: entries the plug-in control disables are dropped
///     ("plugin disabled MFTEnumEx(H264, SORTANDFILTER) -> count=0", "...
///     (H264, SYNCMFT) -> count=1"); order is locals in registration order,
///     then entries with MFT_CODEC_MERIT_Attribute by merit, highest first
///     (Learn), then the plug-in control's preferred CLSID for the query's
///     input subtype (or, for an output-only query, MFT_MatchOutputType for
///     its output subtype) (Learn), then packaged entries ("order video
///     decoder flags 0x41 part 0: [packaged*8,...]"), then the rest of the
///     registry in step-5 order. APPROVED_ONLY / WEB_ONLY / the process
///     policy remove nothing Vitreo registers (recorded "plugin policy N
///     SORTANDFILTER_APPROVED_ONLY|LOCALMFT -> [probe-a,CLSID_CMSH264DecoderMFT]").
///  7. MFTEnum (legacy): registry entries only, SYNCMFT model without
///     ASYNCMFT, HARDWARE or FIELDOFUSE, unsorted, nothing disabled removed
///     ("MFTEnum(legacy, H264) with locals -> count=1 probe clsids=0",
///     "MFTEnum(legacy, HEVC) -> count=0", "plugin disabled MFTEnum(legacy,
///     H264) count -> 1").
[[nodiscard]] std::vector<MftRegistration> enumerate_transforms(const MfTransformRegistry::Snapshot& s,
                                                                const MftEnumQuery& q, const MfPluginControl& pc,
                                                                const MftHardwareGate& hw);

class MfTransformEnum {
public:
    MfTransformEnum(MfRuntime& rt, MfTransformRegistry& reg, MfPluginControl& pc) : m_rt(rt), m_reg(reg), m_pc(pc) {}

    [[nodiscard]] u32 enum_clsids(Marshaler& m, const MfGuid& cat, u32 flags, GuestAddr in, GuestAddr out,
                                  GuestAddr attrs, GuestAddr pp_clsid, GuestAddr pc);          // MFTEnum
    [[nodiscard]] u32 enum_ex(Marshaler& m, const MfGuid& cat, u32 flags, GuestAddr in, GuestAddr out,
                              GuestAddr ppp, GuestAddr pnum);                                 // MFTEnumEx
    [[nodiscard]] u32 enum2(Marshaler& m, const MfGuid& cat, u32 flags, GuestAddr in, GuestAddr out,
                            GuestAddr attrs, GuestAddr ppp, GuestAddr pnum);                  // MFTEnum2
    [[nodiscard]] u32 get_mft_merit(Marshaler& m, GuestAddr mft, u32 cb, GuestAddr verifier, GuestAddr merit);

private:
    [[nodiscard]] u32 enumerate_activates(Marshaler& m, MftEnumQuery q, GuestAddr in, GuestAddr out, GuestAddr ppp,
                                          GuestAddr pnum, bool luid_query);

    MfRuntime& m_rt;
    MfTransformRegistry& m_reg;
    MfPluginControl& m_pc;
};

} // namespace vitreo::winapi::mfplat
