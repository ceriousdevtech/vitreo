// SPDX-License-Identifier: LGPL-2.1-only

/// @file d3d12_replay_access.cpp
/// @brief What draws, dispatches, clears and copies reach of the memory the
///        GPU writes (graphics::GpuAccess).
///
/// A barrier says which stages may read a resource, seldom which draw does:
/// ordering by barriers alone makes a vertex stage wait for work it reads
/// nothing of. What it can read is known, though. A shader reads through the
/// views its root signature binds: of an array, those of the descriptor range
/// it indexes (a whole range where its offsets are not known), and through
/// root descriptors; the input assembler reads the vertex, index and argument
/// buffers. Each resource the GPU can write has marks that keep where that
/// happened last (Resource::write_marks), and the vertex stage waits for the
/// marks of what it reads.
///
/// Whatever is not known here falls back to the barriers: a draw that says
/// nothing, memory written without a mark, an address no buffer holds, an
/// array that reaches too many views to look at.

#include "winapi/graphics/d3d12/d3d12_replay_internal.hpp"

#include "graphics/common/frame_profile.hpp"
#include "winapi/graphics/common/dxgi_format_traits.hpp"

#include <algorithm>
#include <bit>
#include <utility>

namespace vitreo::winapi::inline d3d12 {

namespace {

using ::vitreo::graphics::GpuAccess;
using ::vitreo::graphics::GpuWriteMark;
namespace fp = ::vitreo::graphics::frame_profile;

/// Views the GPU writes that are looked at for one access object: more take
/// longer than the wait saves.
constexpr u32 kMaxViews = 1024;
/// Runs of slots longer than this are remembered apart, and only of them
/// what overlaps an earlier one is left out.
constexpr u64 kLongRun = 4 * DescriptorSlotGroup::kSlots;
/// ReachedVa::serial of memory the GPU does not write.
constexpr u64 kNeverWritten = ~u64{0};

}  // namespace

std::shared_ptr<GpuAccess> Replayer::new_access() {
    // It may get the address of the object told last.
    reach_last_ = nullptr;
    return std::make_shared<GpuAccess>();
}

Replayer::NoteReach::NoteReach(Replayer& replayer, std::shared_ptr<GpuAccess> access,
                               std::shared_ptr<const std::vector<u64>> targets)
    : m_replayer(replayer),
      m_access(std::exchange(replayer.reach_, std::move(access))),
      m_targets(std::exchange(replayer.reach_targets_, std::move(targets))) {
    if (replayer.reach_ == nullptr || replayer.reach_.get() == replayer.reach_last_) return;
    replayer.reach_last_ = replayer.reach_.get();
    ++replayer.reach_serial_;
    replayer.reach_views_ = 0;
}

Replayer::NoteReach::~NoteReach() {
    m_replayer.reach_ = std::move(m_access);
    m_replayer.reach_targets_ = std::move(m_targets);
}

const std::shared_ptr<GpuAccess>& Replayer::pass_access(ReplayState& st) {
    update_pass_memo(st);
    ReplayState::PassMemo& memo = st.pass_memo;
    if (memo.access != nullptr) return memo.access;
    memo.access = new_access();
    auto unread = std::make_shared<std::vector<u64>>();
    // @p whole: every plane of the subresource is written.
    const auto written = [&](const Resource& r, bool whole) {
        const ResourceDescription& desc = r.desc;
        if (!r.writes_marked || r.write_marks.empty()) memo.access->write_anything();
        for (GpuWriteMark* const mark : r.write_marks) {
            if (whole) memo.access->attach(mark);
            else memo.access->write(mark);
        }
        const bool one_subresource =
            desc.mip_levels == 1 &&
            (desc.dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D || desc.depth_or_array_size == 1);
        // Learn (ALLOW_SIMULTANEOUS_ACCESS): other texels may be read
        // meanwhile.
        if (whole && one_subresource &&
            (desc.flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS) == 0) {
            unread->push_back(r.serial);
        }
    };
    for (u32 index = 0; index < memo.count; ++index) {
        const Resource* const r = resource(memo.keys[index].resource, memo.keys[index].serial);
        if (r != nullptr) written(*r, dxgi_plane_count(r->desc.format) == 1);
    }
    if (memo.has_dsv) {
        const ReplayState::PassTargetKey& dsv = memo.keys[8];
        if (const Resource* const r = resource(dsv.resource, dsv.serial); r != nullptr) {
            const bool has_stencil = dxgi_plane_count(r->desc.format) == 2;
            const bool depth = (dsv.flags & D3D12_DSV_FLAG_READ_ONLY_DEPTH) == 0;
            const bool stencil = has_stencil && (dsv.flags & D3D12_DSV_FLAG_READ_ONLY_STENCIL) == 0;
            if (depth || stencil) written(*r, depth && stencil == has_stencil);
        }
    }
    memo.unread_targets = std::move(unread);
    return memo.access;
}

Replayer::WritesOnly::WritesOnly(const Resource* written) {
    if (written == nullptr || !written->writes_marked) return;
    // A copy may write a resource that has no mark, which nobody could tell
    // then. No shader reads a READBACK heap.
    if (written->write_marks.empty() &&
        written->heap_properties.type != D3D12_HEAP_TYPE_READBACK) {
        return;
    }
    auto access = std::make_shared<GpuAccess>();
    for (GpuWriteMark* const mark : written->write_marks) access->write(mark);
    m_scope.emplace(std::move(access));
}

void Replayer::reach_anything(bool writes, const char* why) {
    if (writes ? reach_->writes_anything() : reach_->reads_anything()) return;
    if (writes) reach_->write_anything();
    else reach_->read_anything();
    if (fp::enabled()) [[unlikely]] {
        fp::note_internal(writes ? "gpu-writes-anything" : "gpu-reads-anything");
        fp::note_internal(why);
    }
}

void Replayer::reach_marks(std::span<GpuWriteMark* const> marks, bool writes) {
    for (GpuWriteMark* const mark : marks) {
        if (writes) reach_->write(mark);
        else reach_->read(mark);
    }
}

void Replayer::reach_va(u64 va, bool writes) {
    if (va == 0) return;  // a null descriptor
    ReachedVa& seen = reached_vas_[(va >> 16) % reached_vas_.size()];
    if (!writes && va >= seen.begin && va < seen.end &&
        (seen.serial == reach_serial_ || seen.serial == kNeverWritten)) {
        return;
    }
    using Kind = Frontend::VaWrites::Kind;
    const Frontend::VaWrites found = f.writes_at(va);
    if (found.kind == Kind::Unmarked || (writes && found.kind == Kind::None)) {
        reach_anything(writes, "gpu-reach:address");
        return;
    }
    reach_marks(found.marks, writes);
    if (!writes) {
        seen = {found.begin, found.end, found.kind == Kind::None ? kNeverWritten : reach_serial_};
    }
}

void Replayer::reach_view(const Descriptor& view, const ArrayViews& as) {
    if (view.type != as.type || !view.reaches_gpu_writes()) return;
    if (view.type == DescriptorType::Cbv) {
        reach_va(view.first_element, false);
        return;
    }
    const bool writes = view.type == DescriptorType::Uav;
    if (view.resource == 0) {
        // The view of an acceleration structure, which is neither.
        if (as.buffers && as.textures) reach_anything(writes, "gpu-reach:acceleration-structure");
        return;
    }
    const auto reach = [&](GuestAddr address, u64 serial, bool any_kind) {
        const std::pair now{serial * 2u + (writes ? 1u : 0u), reach_serial_};
        auto& seen = reached_resources_[serial % reached_resources_.size()];
        if (seen == now) return;
        const Resource* const r = resource(address, serial);
        // Released since, or not of the kind the array is declared for.
        if (r == nullptr || !(any_kind || (r->is_buffer() ? as.buffers : as.textures))) return;
        if (!writes && reach_targets_ != nullptr &&
            std::find(reach_targets_->begin(), reach_targets_->end(), serial) != reach_targets_->end()) {
            return;
        }
        if (!r->writes_marked || (writes && r->write_marks.empty())) {
            reach_anything(writes, "gpu-reach:unmarked");
        }
        reach_marks(r->write_marks, writes);
        seen = now;
    };
    reach(view.resource, view.resource_serial, false);
    if (writes && view.counter != 0) reach(view.counter, view.counter_serial, true);
}

void Replayer::reach_sources(u32 stage, const CompiledShader& shader) {
    using Kind = BindingSource::Kind;
    const auto each = [&](u32 set, DescriptorType type, std::span<const u64> declared) {
        const bool writes = type == DescriptorType::Uav;
        const auto reach = [&](const BindingSource& source) {
            if (source.kind == Kind::Record && source.record != nullptr) {
                reach_view(*source.record, {.type = type});
            } else if (source.kind == Kind::View) {
                reach_va(source.va, writes);
            } else if (!writes && (source.kind == Kind::Direct || source.kind == Kind::Translation)) {
                reach_anything(false, "gpu-reach:acceleration-structure");
            }
        };
        const auto& sources = m_binding_sources[set];
        if (shader.table_mode) {
            for (const BindingSource& source : sources) reach(source);
            return;
        }
        // The root signature may bind registers that are not the shader's.
        for (usize word = 0; word < declared.size(); ++word) {
            for (u64 bits = declared[word]; bits != 0; bits &= bits - 1u) {
                const usize reg = word * 64u + static_cast<usize>(std::countr_zero(bits));
                if (reg < sources.size()) reach(sources[reg]);
            }
        }
    };
    if (stage == STAGE_VERTEX) {
        each(SET_CBV, DescriptorType::Cbv, shader.declared.cbv);
        each(SET_SRV, DescriptorType::Srv, shader.declared.srv);
    }
    if (shader.declared.any_uav) each(SET_UAV, DescriptorType::Uav, shader.declared.uav);
}

void Replayer::reach_input(const ReplayState& st, bool indexed, bool indirect) {
    const GraphicsState& gs = st.pso->graphics;
    for (u32 stream = 0; stream < gs.stream_count; ++stream) {
        reach_va(st.vbs[gs.stream_slot[stream]].va, false);
    }
    if (indexed) reach_va(st.ib.va, false);
    if (!indirect) return;
    if (indirect_marks_) reach_marks(*indirect_marks_, false);
    else reach_anything(false, "gpu-reach:indirect-arguments");
}

void Replayer::reach_run(ReachedRun run) {
    constexpr u64 kGroup = DescriptorSlotGroup::kSlots;
    const bool writes = run.views.type == DescriptorType::Uav;
    run.end = std::min<u64>(run.end, run.heap->records.size());
    if (run.first >= run.end || (writes ? reach_->writes_anything() : reach_->reads_anything())) {
        return;
    }
    if (translation_ == nullptr && run.bound_va != 0) {
        u32 value = 0;
        if (f.read_upload_va(run.bound_va, &value, sizeof(value), true)) run.end = run.end_for(value);
        run.bound_va = 0;
        if (fp::enabled()) [[unlikely]] fp::note_internal("gpu-reach:bounded-array");
    }
    if (run.bound_va == 0 && run.end - run.first <= kLongRun) {
        ReachedSlots& seen = reached_tables_[run.first % reached_tables_.size()];
        if (seen.serial == reach_serial_ && seen.first == run.first && seen.end >= run.end &&
            seen.heap == run.heap && seen.views == run.views) {
            return;
        }
        seen = {reach_serial_, run.heap, run.first, run.end, run.views};
    } else if (run.bound_va == 0) {
        ReachedSlots* goes_on = nullptr;
        for (ReachedSlots& seen : reached_arrays_) {
            if (seen.serial != reach_serial_ || seen.heap != run.heap || seen.views != run.views ||
                run.end < seen.first || run.end > seen.end) {
                continue;
            }
            if (run.first >= seen.first) return;
            goes_on = &seen;
        }
        if (goes_on != nullptr) {
            // Only the slots before it are new.
            run.end = std::exchange(goes_on->first, run.first);
        } else {
            reached_arrays_[reached_arrays_next_++ % reached_arrays_.size()] = {
                reach_serial_, run.heap, run.first, run.end, run.views};
        }
        if (run.first >= run.end) return;
    }
    if (translation_ != nullptr) {
        auto& all = translation_->reached_by;
        if (all.empty() || all.back().access != reach_ || all.back().targets != reach_targets_) {
            all.push_back({reach_, reach_targets_});
        }
        run.by = static_cast<u32>(all.size() - 1u);
    }
    if (run.bound_va != 0) {
        // Draws in a row repeat it.
        const auto& runs = translation_->reach;
        const usize recent = std::min<usize>(runs.size(), 8);
        for (auto it = runs.end() - static_cast<std::ptrdiff_t>(recent); it != runs.end(); ++it) {
            if (it->by == run.by && it->heap == run.heap && it->first == run.first &&
                it->end == run.end && it->views == run.views && it->bound_va == run.bound_va &&
                it->bound_scale == run.bound_scale && it->bound_add == run.bound_add &&
                it->bound_least == run.bound_least) {
                return;
            }
        }
    }
    if (translation_ != nullptr) {
        // One look at a few slots now saves most looks when the list runs.
        if (run.bound_va == 0 && run.first / kGroup == (run.end - 1u) / kGroup) {
            run.looked = run.heap->slot_group(run.first).writes.load(std::memory_order_acquire);
        }
        if (translation_->reach.empty()) translation_->reach.reserve(64);
        translation_->reach.push_back(run);
        if (!run.looked) return;
    }
    reach_slots(run);
}

void Replayer::reach_slots(const ReachedRun& run) {
    constexpr u64 kGroup = DescriptorSlotGroup::kSlots;
    const bool writes = run.views.type == DescriptorType::Uav;
    if (run.end - run.first > kLongRun && fp::enabled()) [[unlikely]] {
        fp::note_internal("gpu-reach:long-array");
    }
    for (u64 at = run.first; at < run.end;) {
        const u64 count = std::min(kGroup - at % kGroup, run.end - at);
        const u64 mask = DescriptorSlotGroup::mask(at, count);
        DescriptorSlotGroup& group = run.heap->slot_group(at);
        const std::atomic<u64>& flagged = run.heap->gpu_written[at / kGroup];
        const u64 base = at - at % kGroup;
        at += count;
        // During a translation the program may be writing these slots. `looked`
        // can already count such a write, whose bits are only sure to be visible
        // once its hold has ended: hold the slots while reading the bits.
        if (translation_ != nullptr) group.hold(mask);
        u64 slots = flagged.load(std::memory_order_relaxed) & mask;
        if (translation_ != nullptr) group.release(mask);
        for (; slots != 0; slots &= slots - 1u) {
            if (++reach_views_ > kMaxViews) {
                reach_anything(writes, "gpu-reach:many-views");
                return;
            }
            const u64 slot = base + static_cast<u64>(std::countr_zero(slots));
            const u64 bit = slots & (~slots + 1u);
            group.hold(bit);
            const Descriptor view = run.heap->records[slot];
            group.release(bit);
            reach_view(view, run.views);
        }
    }
}

void Replayer::reach_again(const CloseTranslation& translation) {
    for (const ReachedRun& run : translation.reach) {
        if (run.looked && run.heap->slot_group(run.first).writes.load(std::memory_order_acquire) == *run.looked) {
            continue;
        }
        const ReachedBy& by = translation.reached_by[run.by];
        const NoteReach reach(*this, by.access, by.targets);
        if (run.looked) reach_slots(run);
        else reach_run(run);
    }
}

}  // namespace vitreo::winapi::inline d3d12
