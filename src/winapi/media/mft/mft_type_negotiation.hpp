// SPDX-License-Identifier: LGPL-2.1-only

/// @file mft_type_negotiation.hpp
/// @brief Type negotiation helpers the Source Reader (M5) and the topology
/// loader (M6) share: an MFT's available output types, the in-box converters
/// by CLSID, MFTEnumEx candidates activated one at a time, and the completion
/// of an uncompressed audio / video type (Learn "Uncompressed Audio Media
/// Types", MFGetStrideForBitmapInfoHeader, MFCalculateImageSize). Moved out of
/// mf_reader_chain.cpp unchanged; the rows each rule cites are in the .cpp.

#pragma once

#include <vitreo/common.hpp>
#include "winapi/media/mfplat/mf_attribute_store.hpp"
#include "winapi/media/mfplat/mf_transform_types.hpp"

#include <utility>
#include <vector>
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline mft {

namespace mftneg {

using Item = MfAttributeStore::Item;
using Items = std::vector<Item>;

/// Sets (or replaces) a UINT32 item.
void put_u32(Items& it, const MfGuid& key, u32 v);
/// Every item of @p over replaces or joins @p base.
void overlay(Items& base, const Items& over);
/// GetOutputAvailableType(0, i) for every i: (type cell, its items), each
/// cell one reference.
std::vector<std::pair<GuestAddr, Items>> available_outputs(MfRuntime& rt, Marshaler& m, GuestAddr t);
void release_all(MfRuntime& rt, Marshaler& m, std::vector<std::pair<GuestAddr, Items>>& v);
/// GetOutputCurrentType(0) (one reference) or 0.
GuestAddr current_output(MfRuntime& rt, Marshaler& m, GuestAddr t);
/// A built-in converter by CLSID as IMFTransform (one reference) or 0.
GuestAddr create_converter(MfPlatManager& mgr, Marshaler& m, const MfGuid& clsid);

/// MFTEnumEx's candidates for a category and input type, activated one at a
/// time as IMFTransform. The reader's flags: SYNCMFT | LOCALMFT |
/// SORTANDFILTER, with @p hardware also ASYNCMFT | HARDWARE.
class Candidates {
public:
    Candidates(MfPlatManager& mgr, Marshaler& m, const MfGuid& category, const MftTypeInfo& input, bool hardware);
    /// @p flags: the MFT_ENUM_FLAG_* set passed to the enumeration as is.
    Candidates(MfPlatManager& mgr, Marshaler& m, const MfGuid& category, const MftTypeInfo& input, u32 flags, int);
    ~Candidates();
    Candidates(const Candidates&) = delete;
    Candidates& operator=(const Candidates&) = delete;
    [[nodiscard]] usize size() const { return m_activates.size(); }
    /// Candidate @p i as IMFTransform (one reference) or 0.
    [[nodiscard]] GuestAddr activate(usize i);
    /// Candidate @p i's IMFActivate (no reference added).
    [[nodiscard]] GuestAddr activate_object(usize i) const { return m_activates[i]; }

private:
    void build(const MfGuid& category, const MftTypeInfo& input, u32 flags);
    MfPlatManager& m_mgr;
    Marshaler& m_m;
    std::vector<GuestAddr> m_activates;
};

/// The completed audio output of a converter: @p req over @p from.
Items complete_audio(const Items& req, const Items& from);
/// Adds the stride and image size of an uncompressed video type.
void complete_video(Items& it);
bool is_uncompressed_audio(const MfGuid& sub);

}  // namespace mftneg
}  // namespace vitreo::winapi::mft
