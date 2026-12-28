// SPDX-License-Identifier: LGPL-2.1-only

/// @file metal_submit_queue_list_join.mm
/// @brief Joining a closed command list's passes on the thread that closes it.

#import <Metal/Metal.h>

#include "graphics/metal/metal_submit_queue.hpp"
#include "graphics/metal/metal_submit_queue_internal.hpp"

#include <cstdio>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace vitreo::graphics {

bool MetalSubmitQueue::join_command_list_passes(CommandListId id, const CommandListAccess& access) {
    auto* store = static_cast<CommandListStore*>(access.get());
    // Relocations and splices name operations by index.
    if (store == nullptr || store->id != id || store->spliced || !store->relocs.empty() ||
        t_capture == &store->ops) {
        return false;
    }
    if (store->joined || store->ops.empty()) return true;
    const BlockRecycler::GiveBatch batch;
    MetalSubmitQueue* joiner = nullptr;
    {
        std::lock_guard<std::mutex> lock(m_lists_mutex);
        if (!m_joiners.empty()) {
            joiner = m_joiners.back();
            m_joiners.pop_back();
        }
    }
    if (joiner == nullptr) joiner = new MetalSubmitQueue(LaneTag{});
    store->joined = joiner->join_ops(store->ops);
    std::lock_guard<std::mutex> lock(m_lists_mutex);
    m_joiners.push_back(joiner);
    return true;
}

std::shared_ptr<MetalSubmitQueue::JoinedPasses> MetalSubmitQueue::join_ops(std::vector<Op>& ops) {
    auto joined = std::make_shared<JoinedPasses>();
    std::lock_guard<std::mutex> lock(m_mu);
    const u64 folded = m_passes_folded;
    const u64 split = m_folds_split;
    const u64 clears = m_clears_folded.load(std::memory_order_relaxed);
    append_folded_locked(ops);
    // Not settled: the list submitted next may go on in the last pass.
    materialize_end_locked();
    ops.clear();
    ops.insert(ops.end(), std::make_move_iterator(m_recording.begin()),
               std::make_move_iterator(m_recording.end()));
    m_recording.clear();
    joined->folded = m_passes_folded - folded;
    joined->split = m_folds_split - split;
    joined->clears = m_clears_folded.load(std::memory_order_relaxed) - clears;
    if (m_fold.pass_id != 0) {
        usize at = ops.size() - 1;
        while (!ops[at].begin || &*ops[at].begin != m_fold.begin) --at;
        joined->tail_begin = at;
    }
    joined->tail = std::move(m_fold);
    joined->tail.begin = nullptr;
    m_fold = FoldState{};
    // Its entries hold their handles, and the next list may be long in coming.
    m_fold_roots.flush();
    return joined;
}

void MetalSubmitQueue::append_joined_locked(std::vector<Op>& ops, const JoinedPasses& joined) {
    // The stream can change what joining the list alone gave in two ways: its
    // last pass takes the list's first one in, or clears at its end become
    // load actions of that one. So the rules run up to the first pass that
    // begins, with a draw, as it did there; from it on they would only
    // repeat themselves.
    const auto begins_dirty = [](const CsBeginPass& pass) {
        return !pass.preserve || pass.clear_color || pass.color_clear_mask != 0 || pass.color_undefined != 0;
    };
    PassIds ids;
    usize at = 0;
    bool apart = false;
    // The pass the operations are in: as captured, and in the stream. A list
    // that runs again gives its passes ids of their own each time.
    u64 captured = 0;
    u64 pass = 0;
    for (; at < ops.size() && !apart; ++at) {
        Op& op = ops[at];
        if (op.kind != OpKind::BeginPass || !op.begin) {
            join_op_locked(op, ids);
            continue;
        }
        const bool draws = at + 1 < ops.size() && ops[at + 1].kind != OpKind::EndPass;
        const bool dirty = begins_dirty(*op.begin);
        captured = op.pass_id;
        join_op_locked(op, ids);
        pass = m_fold.pass_id;
        apart = draws && !m_fold.reopened && m_fold.color_dirty == dirty;
    }
    if (apart) {
        break_delta_chain_locked();
        for (; at < ops.size(); ++at) {
            Op& op = ops[at];
            if (op.kind == OpKind::BeginPass && op.pass_id != captured) {
                captured = op.pass_id;
                pass = next_record_pass_id();
            }
            if (op.pass_id == captured) op.pass_id = pass;
            m_recording.push_back(std::move(op));
        }
        m_fold = joined.tail;
        if (m_fold.pass_id != 0) {
            m_fold.pass_id = pass;
            m_fold.begin = &*m_recording[m_recording.size() - (ops.size() - joined.tail_begin)].begin;
        }
    }
    m_passes_folded += joined.folded;
    m_folds_split += joined.split;
    m_clears_folded.fetch_add(joined.clears, std::memory_order_relaxed);
}

std::vector<std::string> MetalSubmitQueue::recording_for_test() {
    std::lock_guard<std::mutex> lock(m_mu);
    std::vector<std::string> out;
    std::unordered_map<u64, usize> passes;  // ids are only ever compared
    char line[512];
    for (const Op& op : m_recording) {
        const auto pass = static_cast<unsigned long long>(passes.try_emplace(op.pass_id, passes.size()).first->second);
        if (op.kind == OpKind::BeginPass && op.begin) {
            const CsBeginPass& b = *op.begin;
            int used = std::snprintf(line, sizeof(line), "begin %llu depth=%p preserve=%d d=%d:%g s=%d:%u undef=%u",
                                     pass, b.depth, b.preserve, b.clear_depth, double(b.depth_clear),
                                     b.clear_stencil, unsigned(b.stencil_clear), unsigned(b.color_undefined));
            for (u32 i = 0; i < b.color_count && used > 0 && usize(used) < sizeof(line); ++i) {
                const bool clears = b.clear_color || ((b.color_clear_mask >> i) & 1u) != 0;
                const auto& c = b.clear_color ? b.color_clear : b.color_clears[i];
                used += std::snprintf(line + used, sizeof(line) - usize(used), " %p:%d:%g,%g,%g", b.colors[i], clears,
                                      double(clears ? c[0] : 0), double(clears ? c[1] : 0), double(clears ? c[2] : 0));
            }
        } else if (op.kind == OpKind::Draw && op.draw) {
            std::snprintf(line, sizeof(line), "draw %llu %016llx", pass,
                          static_cast<unsigned long long>(cs_draw_state_hash(*op.draw)));
        } else {
            std::snprintf(line, sizeof(line), "%s %llu", op.kind == OpKind::EndPass ? "end" : "other",
                          op.kind == OpKind::EndPass ? pass : static_cast<unsigned long long>(op.kind));
        }
        out.emplace_back(line);
    }
    if (m_fold.end_pending) {
        out.push_back("end " + std::to_string(passes.try_emplace(m_fold.pass_id, passes.size()).first->second));
    }
    return out;
}

}  // namespace vitreo::graphics
