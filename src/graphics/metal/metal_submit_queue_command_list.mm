// SPDX-License-Identifier: LGPL-2.1-only

/// @file metal_submit_queue_command_list.mm
/// @brief Command-list capture and replay, and the relocated capture D3D11
///        deferred contexts translate their draws into (splice_captured).

#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <CoreFoundation/CoreFoundation.h>
#import <pthread.h>

#include <cmath>
#include "graphics/metal/graphics_metal_switches.hpp"
#include "graphics/metal/metal_submit_queue.hpp"
#include "graphics/metal/metal_submit_queue_internal.hpp"
#include "graphics/metal/metal_tiled.hpp"
#include "graphics/metal/metal_shared_resource.hpp"
#include "graphics/metal/metal_command.hpp"
#include "graphics/metal/metal_device.hpp"
#include "graphics/metal/metal_swapchain.hpp"
#include "graphics/metal/metal_texture.hpp"
#include "graphics/metal/metal_backend_buffer.hpp"
#include "graphics/metal/metal_argument_slab_pool.hpp"
#include "graphics/metal/metal_backend_descriptor_table.hpp"
#include "graphics/contracts/backend_draw_call.hpp"

#include <vitreo/present_cpu.hpp>
#include "graphics/contracts/delta_record.hpp"
#include "graphics/contracts/slim_record.hpp"

#include <algorithm>
#include <limits>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <utility>

namespace vitreo::graphics {

MetalSubmitQueue::CommandListId MetalSubmitQueue::create_command_list(CommandListAccess* access) {
    std::lock_guard<std::mutex> lock(m_lists_mutex);
    const CommandListId id = m_next_command_list++;
    if (m_next_command_list == 0) m_next_command_list = 1;
    auto store = std::make_shared<CommandListStore>(id);
    if (!m_spare_ops.empty()) {
        store->ops = std::move(m_spare_ops.back());
        m_spare_ops.pop_back();
        m_spare_op_capacity -= store->ops.capacity();
    }
    if (access != nullptr) *access = store;
    m_command_lists.emplace(id, std::move(store));
    return id;
}

void MetalSubmitQueue::keep_op_storage(std::vector<Op>& ops) {
    ops.clear();
    const usize capacity = ops.capacity();
    if (capacity == 0) return;
    std::lock_guard<std::mutex> lock(m_lists_mutex);
    if (m_spare_ops.size() >= kMaxSpareLists || m_spare_op_capacity + capacity > kMaxSpareOps) return;
    m_spare_ops.push_back(std::move(ops));
    m_spare_op_capacity += capacity;
}

void MetalSubmitQueue::destroy_command_list(CommandListId id) {
    std::shared_ptr<CommandListStore> owned;
    {
        std::lock_guard<std::mutex> lock(m_lists_mutex);
        const auto found = m_command_lists.find(id);
        if (found == m_command_lists.end()) return;
        if (t_capture == &found->second->ops) {
            // Destroying the list this thread is capturing into would leave the
            // thread appending through a dangling pointer.
            t_capture = nullptr;
            t_capture_id = 0;
            t_capture_relocs = nullptr;
            t_capture_arena = nullptr;
            t_pending_relocs.clear();
        }
        owned = std::move(found->second);
        m_command_lists.erase(found);
    }
    // A frame's list holds thousands of ops, and re-recording it is on the
    // application's render thread: the releases go to a background queue. A
    // short list is not worth a queue hop.
    constexpr usize kInlineReleaseOps = 64;
    const auto release_ops = [](std::vector<Op>& recorded) {
        const BlockRecycler::GiveBatch batch;
        for (Op& op : recorded) release_op(op);
        recorded.clear();
    };
    if (owned->ops.size() < kInlineReleaseOps) {
        release_ops(owned->ops);
        keep_op_storage(owned->ops);
        return;
    }
    static dispatch_queue_t releases = dispatch_queue_create(
        "dev.vitreo.list-release",
        dispatch_queue_attr_make_with_autorelease_frequency(DISPATCH_QUEUE_SERIAL,
                                                            DISPATCH_AUTORELEASE_FREQUENCY_WORK_ITEM));
    dispatch_async(releases, ^{
        release_ops(owned->ops);
        keep_op_storage(owned->ops);
    });
}

bool MetalSubmitQueue::begin_capture(CommandListId id, const CommandListAccess& access) {
    if (t_capture != nullptr) return false;  // nesting is refused
    auto* store = static_cast<CommandListStore*>(access.get());
    if (store == nullptr) {
        std::lock_guard<std::mutex> lock(m_lists_mutex);
        const auto found = m_command_lists.find(id);
        if (found == m_command_lists.end()) return false;
        store = found->second.get();
    }
    if (store->id != id || store->spliced) return false;
    if (!store->arena) store->arena = std::make_shared<CaptureArena>();
    t_capture = &store->ops;
    t_capture_id = id;
    t_capture_arena = store->arena.get();
    return true;
}

std::shared_ptr<MetalDrawResources> MetalSubmitQueue::capture_draw_resources() {
    if (t_capture_arena == nullptr) return {};
    const bool enabled = switches::graphics_metal::metal_capture_resource_reuse.enabled();
    if (!enabled) return {};
    if (!t_capture_arena->resources) {
        t_capture_arena->resources = std::make_shared<MetalDrawResources>();
    }
    return t_capture_arena->resources;
}

bool MetalSubmitQueue::begin_relocated_capture(
    CommandListId id, const CommandListAccess& access) {
    if (t_capture != nullptr) return false;  // nesting is refused
    // A BackendCommandList already owns its recording: it need not enter the
    // process-wide registry twice for every draw. Legacy id-only callers keep
    // the lookup/validation path. No op storage is shared between recorders.
    std::unique_lock<std::mutex> lock(m_lists_mutex, std::defer_lock);
    CommandListStore* owned = static_cast<CommandListStore*>(access.get());
    if (owned == nullptr) {
        lock.lock();
        const auto found = m_command_lists.find(id);
        if (found == m_command_lists.end()) return false;
        owned = found->second.get();
    }
    if (owned->id != id || owned->spliced) return false;
    CommandListStore& store = *owned;
    if (!store.arena) store.arena = std::make_shared<CaptureArena>();
    t_capture = &store.ops;
    t_capture_id = id;
    t_capture_relocs = &store.relocs;
    t_capture_arena = store.arena.get();
    t_pending_relocs.clear();
    t_relocate_failure = nullptr;
    t_relocated_draws = 0;
    return true;
}

void MetalSubmitQueue::reserve_command_list(CommandListId id,
                                            const CommandListAccess& access,
                                            usize operations,
                                            usize relocations) {
    if (t_capture != nullptr) return;  // a capture may be appending
    auto* store = static_cast<CommandListStore*>(access.get());
    if (store == nullptr || store->id != id || store->spliced) return;
    // Bounded: a hint is never worth more than a list this size.
    constexpr usize kMaxOps = usize{1} << 17;
    operations = std::min(operations, kMaxOps);
    relocations = std::min(relocations, kMaxOps * 8);
    if (store->ops.capacity() < operations) store->ops.reserve(operations);
    if (store->relocs.capacity() < relocations) store->relocs.reserve(relocations);
}

bool MetalSubmitQueue::repeat_relocated_draw(
    CommandListId id, const CommandListAccess& access, usize begin, usize end,
    u32 indirect_stride) {
    if (t_capture != nullptr || !access) return false;
    auto& store = *static_cast<CommandListStore*>(access.get());
    if (store.id != id || store.spliced || begin > end ||
        end > store.ops.size() || end - begin != 3) return false;
    const Op& first = store.ops[begin];
    const Op& draw = store.ops[begin + 1];
    const Op& last = store.ops[begin + 2];
    if (first.kind != OpKind::BeginPass || !first.begin ||
        draw.kind != OpKind::Draw || !draw.draw ||
        last.kind != OpKind::EndPass || first.pass_id != draw.pass_id ||
        first.pass_id != last.pass_id || !first.begin->preserve ||
        first.begin->clear_color || first.begin->color_clear_mask != 0 ||
        first.begin->clear_depth || first.begin->clear_stencil) return false;
    // Only the tail can grow: folding across another captured command would
    // change order or cross a frontend replay/upload boundary.
    if (end != store.ops.size() || first.begin->resolve != nullptr ||
        first.begin->visibility_buffer != nullptr ||
        draw.draw->repetitions == std::numeric_limits<u32>::max()) return false;
    CsDraw& run = *store.ops[begin + 1].draw;
    // One run steps its arguments one way: identical draws (stride 0) and a
    // stepped run do not mix, and a stepped run keeps its stride.
    if (run.repetitions > 1 && run.indirect_stride != indirect_stride) {
        return false;
    }
    if (indirect_stride != 0) {
        // Only a plain GPU-sourced draw: its arguments are the one
        // relocation the repetitions step through.
        if (run.tess_factors != nullptr || run.mesh_indirect != nullptr ||
            run.mesh_object_groups != 0 || run.mesh_grid[0] != 0) {
            return false;
        }
        bool indirect = false;
        for (auto it = store.relocs.rbegin();
             it != store.relocs.rend() && it->op >= begin + 1; ++it) {
            if (it->op == begin + 1 && it->field == RelocField::Indirect) {
                indirect = true;
                break;
            }
        }
        if (!indirect) return false;
        // The last repetition's offset must stay addressable.
        if (static_cast<u64>(run.repetitions) * indirect_stride >
            std::numeric_limits<u32>::max()) {
            return false;
        }
        run.indirect_stride = indirect_stride;
    }
    ++run.repetitions;
    return true;
}

bool MetalSubmitQueue::end_capture(CommandListId id) {
    if (t_capture == nullptr || t_capture_id != id) return false;
    t_capture = nullptr;
    t_capture_id = 0;
    t_capture_relocs = nullptr;
    t_capture_arena = nullptr;
    t_pending_relocs.clear();
    return true;
}

void MetalSubmitQueue::note_capture_reloc(RelocField field, u8 slot,
                                          const MetalBackendBuffer* buffer,
                                          u64 bind_offset) {
    CaptureReloc reloc{};
    reloc.field = field;
    reloc.slot = slot;
    reloc.buffer = buffer;
    reloc.bind_offset = bind_offset;
    t_pending_relocs.push_back(reloc);
}

void MetalSubmitQueue::note_capture_typed(RelocField field, u8 slot,
                                          MetalBackendTextureBuffer* typed) {
    CaptureReloc reloc{};
    reloc.field = field;
    reloc.slot = slot;
    reloc.typed = typed;
    t_pending_relocs.push_back(std::move(reloc));
}

void MetalSubmitQueue::note_capture_table(
    RelocField field, u8 set, bool written,
    std::shared_ptr<const MetalRelocatedTable> table) {
    CaptureReloc reloc{};
    reloc.field = field;
    reloc.slot = set;
    reloc.written = written;
    reloc.table = std::move(table);
    t_pending_relocs.push_back(std::move(reloc));
}

void MetalSubmitQueue::fail_relocated_capture(const char* why) noexcept {
    if (t_relocate_failure == nullptr) t_relocate_failure = why;
}

bool MetalSubmitQueue::move_command_list_tail(CommandListId id, const CommandListAccess& access, usize tail,
                                              usize before) {
    auto* store = static_cast<CommandListStore*>(access.get());
    // Relocations name operations by index.
    if (store == nullptr || store->id != id || store->spliced || !store->relocs.empty() || before > tail ||
        tail > store->ops.size()) return false;
    const auto at = [&](usize op) { return store->ops.begin() + static_cast<std::ptrdiff_t>(op); };
    std::rotate(at(before), at(tail), store->ops.end());
    return true;
}

bool MetalSubmitQueue::rollback_command_list(CommandListId id, usize ops) {
    std::vector<Op> discarded;
    {
        std::lock_guard<std::mutex> lock(m_lists_mutex);
        const auto found = m_command_lists.find(id);
        if (found == m_command_lists.end()) return false;
        CommandListStore& store = *found->second;
        if (store.spliced || ops > store.ops.size()) return false;
        for (usize i = ops; i < store.ops.size(); ++i) {
            discarded.push_back(std::move(store.ops[i]));
        }
        // Moved-from ops still name their handles: drop them, unreleased
        // (the moved copies above own those references now).
        while (store.ops.size() > ops) {
            store.ops.back() = Op{};
            store.ops.pop_back();
        }
        // Relocations are appended in op order.
        while (!store.relocs.empty() && store.relocs.back().op >= ops) {
            store.relocs.pop_back();
        }
    }
    for (Op& op : discarded) release_op(op);
    return true;
}

usize MetalSubmitQueue::command_list_relocations(CommandListId id) {
    std::lock_guard<std::mutex> lock(m_lists_mutex);
    const auto found = m_command_lists.find(id);
    return found == m_command_lists.end() ? 0u : found->second->relocs.size();
}

bool MetalSubmitQueue::submit_command_list(CommandListId id, bool once) {
    const BlockRecycler::GiveBatch batch;
    std::vector<Op> copies;
    // The operations read their push blocks from it until they are encoded.
    std::shared_ptr<CaptureArena> arena;
    std::shared_ptr<const JoinedPasses> joined;
    {
        std::lock_guard<std::mutex> lock(m_lists_mutex);
        const auto found = m_command_lists.find(id);
        if (found == m_command_lists.end()) return false;
        // A list cannot be recorded into itself.
        if (t_capture == &found->second->ops) return false;
        // Relocated draws bind nothing until a splice resolves them, and a
        // splice has moved ops out of the list.
        if (!found->second->relocs.empty() || found->second->spliced) {
            return false;
        }
        if (once) {
            // Its references go with the operations, and so does what holds
            // them: a list that is never recorded again keeps nothing alive.
            copies.swap(found->second->ops);
            arena = std::move(found->second->arena);
            joined = std::move(found->second->joined);
        } else {
            copies = found->second->ops;
            arena = found->second->arena;
            joined = found->second->joined;
        }
    }
    // The list stays replayable, so every handle the copies reference gains a
    // reference of its own. D3D11 permits executing one command list repeatedly.
    if (!once) {
        for (Op& op : copies) {
            retain_op(op);
        }
    }
    // Executed while this thread captures into another list (a Vulkan
    // secondary command buffer run by vkCmdExecuteCommands, a D3D11 command
    // list executed on a deferred context): the operations join that list,
    // in order, and take effect when it is submitted.
    if (t_capture != nullptr) {
        if (arena && t_capture_arena != nullptr) t_capture_arena->executed.push_back(arena);
        t_capture->insert(t_capture->end(), std::make_move_iterator(copies.begin()),
                          std::make_move_iterator(copies.end()));
        keep_op_storage(copies);
        return true;
    }
    // The list's writes happen now, at execution, not when it was recorded.
    for (const Op& op : copies) {
        note_shared_access(op);
    }
    if (immediate_on_this_thread()) {
        for (Op& op : copies) encode_immediate(std::move(op));
        return true;
    }
    {
        std::unique_lock<std::mutex> lock(m_mu);
        join_work_locked(lock);
        if (arena) m_recording_arena.keep.push_back(arena);
        if (appends_in_place()) {
            // The list joins the stream as its passes would have been
            // recorded here (pass-fold, pass-continue, trailing clears): each
            // captured draw began a pass of its own. A replayable list's
            // copies are its own payloads with their own references.
            if (!copies.empty()) note_recorded_locked();
            if (joined) append_joined_locked(copies, *joined);
            else append_folded_locked(copies);
        } else {
            fold_settle_locked();
            break_delta_chain_locked();
            m_recording.insert(m_recording.end(),
                               std::make_move_iterator(copies.begin()),
                               std::make_move_iterator(copies.end()));
            if (!copies.empty()) note_recorded_locked();
        }
    }
    // Outside m_mu: what is left of the operations is destroyed here.
    keep_op_storage(copies);
    return true;
}

/// A splice's relocations and the storage its sources published at the
/// splice. A relocated range contains only passes and draws: uploads and
/// other resource mutations are replayed between ranges, so each source is
/// resolved once per splice, in stream order, on the thread executing the
/// list (MetalBuffer::handle documents that renaming is excluded while a
/// frontend binds that buffer; the first resolution also pins any
/// discard-pool slice for the generation). The native handles are retained
/// here: applying the relocations may run on an encode lane after the
/// frontend released the list and the buffers it named, so nothing after
/// the snapshot touches a frontend object.
struct MetalSubmitQueue::SpliceWork {
    struct Source {
        /// Buffer: the MTLBuffer (retained) and the storage's offset in it.
        /// Typed view: the alias texture (retained) and its storage
        /// (retained, may be null). Null handle: no storage now.
        void* handle{nullptr};
        void* storage{nullptr};
        usize offset{0};
        bool typed{false};
    };
    SpliceWork() = default;
    SpliceWork(const SpliceWork&) = delete;
    SpliceWork& operator=(const SpliceWork&) = delete;
    ~SpliceWork() {
        for (const Source& source : sources) {
            if (source.handle != nullptr) CFRelease(source.handle);
            if (source.storage != nullptr) CFRelease(source.storage);
        }
    }
    std::vector<CaptureReloc> relocs;
    std::vector<Source> sources;
    std::vector<u32> table_sources;
    /// The range's first op in its list (relocs name list indices).
    usize begin{0};
    /// MetalRelocatedTable references the list and this range hold; one
    /// more means other draws share the snapshot (worth a local cache).
    usize owned_snapshot_refs{1};
};

namespace {

/// Pointer -> index for one splice: open addressing, reused per thread and
/// reset by a stamp instead of a clear. Keys are distinct live objects
/// (buffers, typed views and table snapshots never share an address).
class SpliceIntern {
public:
    /// Empty, with room for about @p expected keys.
    void begin_splice(usize expected) {
        m_count = 0;
        usize want = 64;
        while (want < expected * 2) want <<= 1;
        if (m_slots.size() < want) {
            m_slots.assign(want, Slot{});
            m_stamp = 0;
        }
        if (++m_stamp == 0) {  // stamps wrapped: really clear once
            std::fill(m_slots.begin(), m_slots.end(), Slot{});
            m_stamp = 1;
        }
        m_mask = m_slots.size() - 1;
    }
    /// The index stored for @p key; or stores @p fresh, sets @p inserted
    /// and returns it.
    [[nodiscard]] u32 find_or_insert(const void* key, u32 fresh, bool& inserted) {
        usize at = (reinterpret_cast<uintptr_t>(key) >> 4) * 0x9E3779B97F4A7C15ull;
        at = (at >> 20) & m_mask;
        for (;;) {
            Slot& slot = m_slots[at];
            if (slot.stamp != m_stamp) {
                slot = Slot{key, fresh, m_stamp};
                inserted = true;
                if (++m_count * 2 > m_slots.size()) grow();
                return fresh;
            }
            if (slot.key == key) {
                inserted = false;
                return slot.value;
            }
            at = (at + 1) & m_mask;
        }
    }
private:
    struct Slot {
        const void* key{nullptr};
        u32 value{0};
        u32 stamp{0};
    };
    void grow() {
        std::vector<Slot> old;
        old.swap(m_slots);
        const u32 stamp = m_stamp;
        m_slots.assign(old.size() * 2, Slot{});
        m_mask = m_slots.size() - 1;
        m_count = 0;
        for (const Slot& slot : old) {
            if (slot.stamp != stamp) continue;
            usize at = (reinterpret_cast<uintptr_t>(slot.key) >> 4) * 0x9E3779B97F4A7C15ull;
            at = (at >> 20) & m_mask;
            while (m_slots[at].stamp == stamp) at = (at + 1) & m_mask;
            m_slots[at] = slot;
            ++m_count;
        }
    }
    std::vector<Slot> m_slots;
    usize m_mask{0};
    usize m_count{0};
    u32 m_stamp{0};
};

/// One relocated table of a draw being spliced, published: the argument
/// buffer (retained for the draw) and what it reaches, retained, appended
/// to @p resident. False: a buffer or view it names has no storage now --
/// the table could not have been published, and the draw is dropped, as an
/// immediate draw whose table fails to publish is. @p addresses caches each
/// source buffer's GPU address (0: not read yet).
[[nodiscard]] bool resolve_table(const MetalRelocatedTable& table,
                                 const u32* source_index, u64 tag,
                                 u64 completed, void*& out, usize& out_offset,
                                 std::vector<void*>& resident,
                                 const std::shared_ptr<MetalDrawResources>& resources,
                                 const std::vector<MetalSubmitQueue::SpliceWork::Source>& sources,
                                 std::vector<u64>& addresses,
                                 std::vector<u64>& words) {
    const auto keep = [&](void* handle) {
        if (resources) resources->retain(handle);
        else retain_cs_handle(handle);
    };
    // The words of the relocated slots, and what they reach, now (the
    // flat path's set_buffer / set_texture_buffer, at splice).
    words.clear();
    const usize first_reached = resident.size();
    // Nothing is retained until every source resolved: a failure takes
    // back only what it appended.
    const auto fail = [&] {
        resident.resize(first_reached);
        return false;
    };
    for (usize i = 0; i < table.sources.size(); ++i) {
        const MetalRelocatedTable::Source& source = table.sources[i];
        const u32 index = source_index[i];
        const auto& resolved = sources[index];
        if (resolved.handle == nullptr) return fail();
        if (!resolved.typed) {
            u64& base = addresses[index];
            if (base == 0) {
                @autoreleasepool {
                    base = [(__bridge id<MTLBuffer>)resolved.handle gpuAddress];
                }
            }
            const u64 slice = static_cast<u64>(resolved.offset);
            if (slice > ~u64{0} - base ||
                source.offset > ~u64{0} - (base + slice)) {
                return fail();
            }
            words.push_back(base + slice + source.offset);
            resident.push_back(resolved.handle);
            continue;
        }
        @autoreleasepool {
            words.push_back(
                [(__bridge id<MTLTexture>)resolved.handle gpuResourceID]._impl);
        }
        resident.push_back(resolved.handle);
        if (resolved.storage != nullptr) resident.push_back(resolved.storage);
    }
    // The slice needs no pin: only draws of this splice bind it, and its
    // slab carries their generation (@p tag). Draws sharing the table reuse
    // it through splice_apply's per-splice cache.
    const usize bytes = table.words().size() * sizeof(u64);
    const MetalArgumentSlice slice = MetalArgumentSlabPool::instance().acquire(
        table.device, bytes, tag, completed);
    if (!slice) return fail();
    void* const buffer = slice.buffer();
    const usize offset = slice.offset;
    auto* dst = reinterpret_cast<u64*>(slice.data());
    std::memcpy(dst, table.words().data(), bytes);
    for (usize i = 0; i < table.sources.size(); ++i) {
        dst[table.sources[i].slot] = words[i];
    }
    for (usize i = first_reached; i < resident.size(); ++i) {
        keep(resident[i]);
    }
    for (void* handle : table.resident()) {
        keep(handle);
        resident.push_back(handle);
    }
    keep(buffer);
    out = buffer;
    out_offset = offset;
    return true;
}

}  // namespace

bool MetalSubmitQueue::splice_captured(CommandListId id, usize begin,
                                       usize end) {
    // A splice resolves storage for the stream being built; captured into
    // another list it would freeze that storage again.
    if (t_capture != nullptr) return false;
    // Encode lanes: the list becomes a generation of its own. What the
    // stream recorded before it is submitted first, so the relocations
    // below stamp the generation the block will have, and nothing it reads
    // is reclaimed before it has run.
    const bool lanes = encode_lanes_enabled() && appends_in_place() && t_work != Work::Independent;
    u64 lane_base = 0;
    if (lanes) {
        lane_base = submit();
    }
    std::vector<Op> ops;
    std::vector<CaptureReloc> relocs;
    usize owned_snapshot_refs = 1;
    // The draws' push blocks live in the list's capture arena: whatever the
    // ops go into holds it until they are encoded.
    std::shared_ptr<void> keep;
    {
        std::lock_guard<std::mutex> lock(m_lists_mutex);
        const auto found = m_command_lists.find(id);
        if (found == m_command_lists.end()) return false;
        CommandListStore& store = *found->second;
        if (begin > end || end > store.ops.size() || store.joined) return false;
        store.spliced = true;
        keep = store.arena;
        const bool whole = begin == 0 && end == store.ops.size();
        if (whole) {
            // The whole list (a fully translated list splices as one range):
            // take the vector itself instead of moving and clearing every op. No later range can name these ops; a list is spliced
            // once, and the store left empty releases nothing.
            ops = std::move(store.ops);
            store.ops.clear();
        } else {
            ops.reserve(end - begin);
        }
        for (usize i = whole ? end : begin; i < end; ++i) {
            // Moved out: the range's ops and their references are the
            // stream's now. The husk left behind names the same handles, so
            // it is cleared, not released.
            Op& source = store.ops[i];
            ops.push_back(std::move(source));
            // Owned payloads and C++ members have moved. Only these four raw
            // retained handles need clearing; resetting the whole op paid for
            // every scalar/array member again for every transferred draw.
            source.fence_event = nullptr;
            source.blit_src = nullptr;
            source.blit_dst = nullptr;
            source.present_src = nullptr;
        }
        if (whole) {
            relocs = std::move(store.relocs);
            store.relocs.clear();
        } else {
            // Capture appends relocations in op order (rollback only removes
            // a suffix). Uploads split a list into many translated ranges:
            // scanning the entire relocation array for every range made
            // splice work grow with ranges * total relocations.
            const auto first = std::lower_bound(
                store.relocs.begin(), store.relocs.end(), begin,
                [](const CaptureReloc& reloc, usize op) { return reloc.op < op; });
            const auto last = std::lower_bound(
                first, store.relocs.end(), end,
                [](const CaptureReloc& reloc, usize op) { return reloc.op < op; });
            relocs.assign(first, last);
            owned_snapshot_refs = 2;  // source recording and this range copy
        }
    }
    // Snapshot, in stream order, the storage each distinct source publishes
    // now (an upload replayed just before this range renamed it), with the
    // generation stamp a draw recorded now takes (fill_backend_draw: handle,
    // offset, then the bind). Only this is serial: applying the relocations
    // to the draws (splice_apply) runs on the encode lane that encodes the
    // block, in parallel with the stream and with other lists.
    auto work = std::make_shared<SpliceWork>();
    work->relocs = std::move(relocs);
    work->begin = begin;
    work->owned_snapshot_refs = owned_snapshot_refs;
    {
        static thread_local SpliceIntern intern;
        intern.begin_splice(work->relocs.size());
        const u64 generation = recording_generation();
        auto& sources = work->sources;
        const auto source_of = [&](const void* key, const MetalBackendBuffer* buffer,
                                   MetalBackendTextureBuffer* typed) -> u32 {
            bool inserted = false;
            const u32 index = intern.find_or_insert(
                key, static_cast<u32>(sources.size()), inserted);
            if (!inserted) return index;
            SpliceWork::Source resolved{};
            if (buffer != nullptr) {
                resolved.handle = buffer->native_handle();
                if (resolved.handle != nullptr) {
                    resolved.offset = buffer->native_offset();
                    buffer->note_gpu_bind_once(generation);
                    CFRetain(resolved.handle);
                }
            } else if (typed != nullptr) {
                resolved.typed = true;
                resolved.handle = typed->native_shader_handle();
                if (resolved.handle != nullptr) {
                    resolved.storage = typed->storage_handle();
                    typed->note_gpu_bind_once(generation);
                    CFRetain(resolved.handle);
                    if (resolved.storage != nullptr) CFRetain(resolved.storage);
                }
            }
            sources.push_back(resolved);
            return index;
        };
        // A table's entry in the same map holds its first index into
        // table_sources, offset past every source index (bit 31).
        constexpr u32 kTableBit = 1u << 31;
        for (CaptureReloc& reloc : work->relocs) {
            if (reloc.table) {
                bool inserted = false;
                const u32 first = static_cast<u32>(work->table_sources.size());
                const u32 found = intern.find_or_insert(reloc.table.get(),
                                                        first | kTableBit, inserted);
                reloc.table_first = found & ~kTableBit;
                reloc.table_count = static_cast<u32>(reloc.table->sources.size());
                if (inserted) {
                    for (const MetalRelocatedTable::Source& source :
                         reloc.table->sources) {
                        const u32 index = source.buffer != nullptr
                            ? source_of(source.buffer, source.buffer, nullptr)
                            : source_of(source.typed, nullptr, source.typed);
                        work->table_sources.push_back(index);
                    }
                }
                continue;
            }
            if (reloc.typed != nullptr) {
                reloc.source = source_of(reloc.typed, nullptr, reloc.typed);
            } else if (reloc.buffer != nullptr) {
                reloc.source = source_of(reloc.buffer, reloc.buffer, nullptr);
            } else {
                reloc.source = ~u32{0};  // names nothing (splice_apply skips it)
            }
            // The frontend objects are not touched again.
            reloc.buffer = nullptr;
            reloc.typed = nullptr;
        }
    }
    // A shared-resource registry reads the draws' resolved handles at
    // splice (note_shared_access), so they are resolved here then.
    const bool defer = lanes && !ops.empty() && !immediate_on_this_thread() &&
                       MetalSharedRegistry::instance().empty();
    if (!defer) {
        // A spliced table's argument buffer is tagged one generation past
        // the one recording now: a submit between this tag and the append
        // below can only move the ops one generation on.
        splice_apply(ops, *work, recording_generation() + 1);
        work.reset();
    }
    std::vector<Op>& spliced = ops;
    // The list's writes happen now, at execution, not when it was recorded.
    for (const Op& op : spliced) {
        note_shared_access(op);
    }
    if (immediate_on_this_thread()) {
        for (Op& op : spliced) encode_immediate(std::move(op));
        return true;
    }
    if (lanes && !spliced.empty()) {
        std::unique_lock<std::mutex> lock(m_mu);
        // Bounded like submit(): a full pending queue waits for the encode
        // thread, which only reserves a command buffer for a block.
        const bool splice_blocked =
            m_running.load(std::memory_order_acquire) &&
            m_submit_gen == lane_base && m_recording.empty() &&
            submit_blocked_locked(false);
        const unsigned splice_reason =
            m_pending.size() >= kMaxPendingLists ? 0u : 1u;
        const auto splice_t0 = std::chrono::steady_clock::now();
        while (m_running.load(std::memory_order_acquire) &&
               m_submit_gen == lane_base && m_recording.empty() &&
               submit_blocked_locked(false)) {
            m_cv.wait_for(lock, std::chrono::milliseconds(1));
        }
        if (splice_blocked &&
            switches::graphics_metal::metal_submit_profile.enabled()) {
            // Which bound held ExecuteCommandList back: the encode thread's
            // backlog (pending) or GPU-incomplete lists (in flight).
            struct Stats {
                std::chrono::steady_clock::time_point since{};
                u64 count[2]{};
                double ms[2]{};
            };
            static Stats stats;  // under m_mu
            const auto now = std::chrono::steady_clock::now();
            if (stats.since == std::chrono::steady_clock::time_point{}) stats.since = splice_t0;
            ++stats.count[splice_reason];
            stats.ms[splice_reason] +=
                std::chrono::duration<double, std::milli>(now - splice_t0).count();
            const double interval =
                std::chrono::duration<double>(now - stats.since).count();
            if (interval >= 1.0) {
                std::fprintf(stderr,
                             "[metal-submit-profile] splice interval=%.3fs pending=%llu/%.1fms "
                             "gpu-lists=%llu/%.1fms (pending now %zu, in flight %llu)\n",
                             interval, static_cast<unsigned long long>(stats.count[0]),
                             stats.ms[0], static_cast<unsigned long long>(stats.count[1]),
                             stats.ms[1], m_pending.size(),
                             static_cast<unsigned long long>(m_submit_gen - m_gpu_gen));
                stats = {};
                stats.since = now;
            }
        }
        join_work_locked(lock);
        // A block's list holds the block alone, so it cannot carry the
        // independent stream's order (order_recording_locked).
        const bool ordered = m_independent != nullptr &&
                             (m_recording_unordered || order_pending(m_independent_order));
        // Only when nothing was recorded or submitted since: then the block
        // is the generation its relocations stamped. Otherwise it joins the
        // stream below, as without lanes.
        if (!ordered && m_running.load(std::memory_order_acquire) &&
            m_submit_gen == lane_base && m_recording.empty() &&
            m_prologue.empty()) {
            ++m_submit_gen;
            m_submit_gen_published.store(m_submit_gen,
                                         std::memory_order_release);
            t_recorded_generation = m_submit_gen;
            PendingList list;
            list.gen = m_submit_gen;
            list.is_block = true;
            list.block = std::move(spliced);
            list.keep = std::move(keep);
            list.work = std::move(work);
            if (diagnostics::wait_trace::on()) [[unlikely]] diagnostics::wait_trace::signalled(&m_pending);
            m_pending.push_back(std::move(list));
            m_cv.notify_all();
            return true;
        }
        if (work) {
            // Something joined the stream meanwhile: the block goes into
            // it, resolved here as without lanes.
            lock.unlock();
            splice_apply(spliced, *work, recording_generation() + 1);
            work.reset();
        }
    }
    {
        std::unique_lock<std::mutex> lock(m_mu);
        join_work_locked(lock);
        if (!spliced.empty()) note_recorded_locked();
        if (keep) m_recording_arena.keep.push_back(keep);
        if (!appends_in_place()) {
            fold_settle_locked();
            break_delta_chain_locked();
            m_recording.insert(m_recording.end(),
                               std::make_move_iterator(spliced.begin()),
                               std::make_move_iterator(spliced.end()));
            return true;
        }
        append_folded_locked(spliced);
    }
    return true;
}

void MetalSubmitQueue::append_folded_locked(std::vector<Op>& ops) {
    // The captured passes join the stream under the rules a pass, draw
    // and EndPass recorded here now follow (pass-fold, pass-continue,
    // trailing clears): each captured draw began a pass of its own, and
    // appended as they are, every one became an encoder that loads and
    // stores its attachments.
    PassIds ids;
    for (Op& op : ops) join_op_locked(op, ids);
}

void MetalSubmitQueue::join_op_locked(Op& op, PassIds& ids) {
    // A pass keeps the captured id until the stream gives it one; its draws
    // and EndPass follow it.
    const auto stream_id = [&](u64 captured) {
        for (auto it = ids.rbegin(); it != ids.rend(); ++it) {
            if (it->first == captured) return it->second;
        }
        return captured;
    };
    switch (op.kind) {
    case OpKind::BeginPass:
        if (op.begin) {
            const u64 captured = op.pass_id;
            const u64 id = begin_pass_locked(std::move(*op.begin),
                                             /*retained=*/true);
            ids.emplace_back(captured, id);
            break;
        }
        [[fallthrough]];
    default:
        fold_settle_locked();
        if (op.pass_id != 0) op.pass_id = stream_id(op.pass_id);
        m_recording.push_back(std::move(op));
        break;
    case OpKind::Draw:
        if (op.draw) {
            materialize_end_locked();
            break_delta_chain_locked();
            const u64 id = stream_id(op.pass_id);
            if (op.resumed) resume_pass_locked(id);
            draw_locked(std::move(op.draw), id);
            break;
        }
        fold_settle_locked();
        m_recording.push_back(std::move(op));
        break;
    case OpKind::EndPass:
        (void)end_pass_locked(stream_id(op.pass_id));
        break;
    }
}

void MetalSubmitQueue::splice_apply(std::vector<Op>& ops, SpliceWork& work,
                                    u64 table_tag) {
    const u64 completed = instance().completed_generation();
    const usize begin = work.begin;
    const auto& sources = work.sources;
    std::vector<u64> addresses(sources.size(), 0);
    std::vector<u64> words;
    struct ResolvedTable {
        void* published{nullptr};
        usize offset{0};
        std::vector<void*> resident;
        std::shared_ptr<MetalDrawResources> resources;
    };
    std::unordered_map<const MetalRelocatedTable*, ResolvedTable> tables;
    std::vector<bool> dropped(ops.size(), false);
    // What the draw being resolved makes resident, read and written
    // (fill_backend_draw's two halves), added when its relocations end.
    std::vector<void*> reads;
    std::vector<void*> writes;
    const bool share_residency = switches::graphics_metal::metal_splice_shared_residency.enabled();
    std::vector<void*> resolved_resident;
    std::shared_ptr<const std::vector<void*>> previous_resident;
    u32 previous_read_count = 0;
    // The list's resources token takes this splice's references: two
    // ranges of one list may be applied on two lanes at once.
    MetalDrawResources* locked = nullptr;
    std::unique_lock<std::mutex> resources_lock;
    const auto hold = [&](const std::shared_ptr<MetalDrawResources>& resources) {
        if (resources.get() == locked) return;
        if (resources_lock.owns_lock()) resources_lock.unlock();
        locked = resources.get();
        if (locked != nullptr) {
            resources_lock = std::unique_lock<std::mutex>(locked->mutex());
        }
    };
    const auto settle_residency = [&](usize at) {
        if (reads.empty() && writes.empty()) return;
        Op& op = ops[at];
        if (op.kind == OpKind::Draw && op.draw && !dropped[at]) {
            CsDraw& draw = *op.draw;
            const usize read_count =
                std::min<usize>(draw.resident_read_count, draw.resident.size());
            if (share_residency && draw.resources) {
                // Residency does not change for most consecutive draws. Keep
                // the scratch arrays' capacity and publish one immutable array
                // per change instead of allocating/copying it into every draw.
                resolved_resident.clear();
                resolved_resident.insert(resolved_resident.end(), draw.resident.begin(),
                                         draw.resident.begin() + read_count);
                resolved_resident.insert(resolved_resident.end(), reads.begin(), reads.end());
                const u32 read_n = static_cast<u32>(resolved_resident.size());
                resolved_resident.insert(resolved_resident.end(), draw.resident.begin() + read_count,
                                         draw.resident.end());
                resolved_resident.insert(resolved_resident.end(), writes.begin(), writes.end());
                if (!previous_resident || previous_read_count != read_n ||
                    *previous_resident != resolved_resident) {
                    previous_resident = std::make_shared<const std::vector<void*>>(resolved_resident);
                    previous_read_count = read_n;
                }
                draw.shared_resident = previous_resident;
                draw.resident_read_count = read_n;
                draw.resident.clear();
                reads.clear();
                writes.clear();
                return;
            }
            if (draw.resident.empty()) {
                // The common table-only draw: transfer its resolved residency
                // instead of allocating and copying the same array again.
                draw.resident_read_count = static_cast<u32>(reads.size());
                reads.insert(reads.end(), writes.begin(), writes.end());
                draw.resident = std::move(reads);
                reads.clear();
                writes.clear();
                return;
            }
            std::vector<void*> resident;
            resident.reserve(draw.resident.size() + reads.size() +
                             writes.size());
            resident.insert(resident.end(), draw.resident.begin(),
                            draw.resident.begin() + read_count);
            resident.insert(resident.end(), reads.begin(), reads.end());
            resident.insert(resident.end(), draw.resident.begin() + read_count,
                            draw.resident.end());
            resident.insert(resident.end(), writes.begin(), writes.end());
            draw.resident_read_count =
                static_cast<u32>(read_count + reads.size());
            draw.resident = std::move(resident);
        } else {
            // A dropped draw: the references taken for it go back.
            if (!op.draw || !op.draw->resources) {
                for (void* handle : reads) release_draw_handle(handle);
                for (void* handle : writes) release_draw_handle(handle);
            }
        }
        reads.clear();
        writes.clear();
    };
    usize current = ops.size();
    for (const CaptureReloc& reloc : work.relocs) {
        const usize at = reloc.op - begin;
        if (at != current) {
            if (current < ops.size()) settle_residency(current);
            current = at;
        }
        Op& op = ops[at];
        if (op.kind != OpKind::Draw || !op.draw || dropped[at]) continue;
        CsDraw& draw = *op.draw;
        hold(draw.resources);
        const auto keep_handle = [&](void* handle) {
            if (draw.resources) draw.resources->retain(handle);
            else retain_cs_handle(handle);
        };
        if (reloc.field == RelocField::VertexTable ||
            reloc.field == RelocField::FragmentTable) {
            void* published = nullptr;
            usize published_offset = 0;
            auto& resident = reloc.written ? writes : reads;
            // A snapshot used once needs no allocating local cache entry.
            // use_count is only a hint: races may change cache efficiency,
            // never resolution, ownership or the resulting descriptor words.
            const bool cache_table = draw.resources && reloc.table &&
                static_cast<usize>(reloc.table.use_count()) > work.owned_snapshot_refs;
            const auto cached = cache_table ? tables.find(reloc.table.get()) : tables.end();
            if (cache_table && cached != tables.end() &&
                cached->second.resources == draw.resources) {
                published = cached->second.published;
                published_offset = cached->second.offset;
                resident.insert(resident.end(), cached->second.resident.begin(),
                                cached->second.resident.end());
            } else {
                const usize first = resident.size();
                if (!reloc.table ||
                    !resolve_table(*reloc.table,
                                   work.table_sources.data() + reloc.table_first,
                                   table_tag, completed, published, published_offset,
                                   resident, draw.resources, sources, addresses,
                                   words)) {
                    dropped[at] = true;
                    continue;
                }
                if (cache_table) {
                    ResolvedTable resolved{};
                    resolved.published = published;
                    resolved.offset = published_offset;
                    resolved.resources = draw.resources;
                    resolved.resident.assign(
                        resident.begin() + static_cast<std::ptrdiff_t>(first),
                        resident.end());
                    tables.insert_or_assign(reloc.table.get(), std::move(resolved));
                }
            }
            auto& sets = reloc.field == RelocField::VertexTable
                             ? draw.vs_descriptor_tables
                             : draw.ps_descriptor_tables;
            sets[reloc.slot] = published;
            auto& offsets = reloc.field == RelocField::VertexTable
                                ? draw.vs_descriptor_offsets : draw.ps_descriptor_offsets;
            offsets[reloc.slot] = published_offset;
            continue;
        }
        if (reloc.field == RelocField::FragmentTyped ||
            reloc.field == RelocField::VertexTyped ||
            reloc.field == RelocField::FragmentUavTyped) {
            // fill_backend_draw's typed-buffer binding: the alias over the
            // storage of now, and that storage resident with it. An alias
            // that cannot be built leaves the register empty, as there.
            if (reloc.source >= sources.size()) continue;
            const auto& resolved = sources[reloc.source];
            void* const alias = resolved.handle;
            if (alias == nullptr || !resolved.typed) continue;
            keep_handle(alias);
            const bool uav = reloc.field == RelocField::FragmentUavTyped;
            if (uav) {
                draw.textures[BACKEND_UAV_TEXTURE_BASE + reloc.slot] = alias;
            } else if (reloc.field == RelocField::FragmentTyped) {
                draw.textures[reloc.slot] = alias;
            } else {
                draw.vertex_textures[reloc.slot] = alias;
            }
            if (void* storage = resolved.storage) {
                keep_handle(storage);
                (uav ? writes : reads).push_back(storage);
            }
            continue;
        }
        // A buffer relocation with no buffer names nothing (as before).
        if (reloc.source >= sources.size() || sources[reloc.source].typed) continue;
        const auto& resolved = sources[reloc.source];
        void* const handle = resolved.handle;
        usize offset = 0;
        const bool placed =
            handle != nullptr &&
            metal_buffer_offset(reloc.bind_offset, resolved.offset, offset);
        if (placed) {
            keep_handle(handle);
        }
        switch (reloc.field) {
        case RelocField::Vertex:
            if (placed) {
                draw.vertex_buffers[reloc.slot] = handle;
                draw.vertex_offsets[reloc.slot] = offset;
            }
            break;
        case RelocField::Index:
            if (placed) {
                draw.index_buffer = handle;
                draw.index_offset = offset;
            } else {
                dropped[at] = true;
            }
            break;
        case RelocField::Indirect:
            if (placed) {
                draw.indirect_args = handle;
                draw.indirect_offset = offset;
            } else {
                dropped[at] = true;
            }
            break;
        case RelocField::VertexConstant:
            if (placed) {
                draw.vs_cbuffer[reloc.slot] = handle;
                draw.vs_cbuffer_off[reloc.slot] = offset;
            }
            break;
        case RelocField::FragmentConstant:
            if (placed) {
                draw.ps_cbuffer[reloc.slot] = handle;
                draw.ps_cbuffer_off[reloc.slot] = offset;
            }
            break;
        case RelocField::FragmentUav:
            // A UAV buffer without storage is left unbound, as
            // fill_backend_draw leaves it.
            if (placed) {
                draw.ps_uav_buffer[reloc.slot] = handle;
                draw.ps_uav_buffer_off[reloc.slot] = offset;
            }
            break;
        case RelocField::FragmentUavCounter:
            if (placed) {
                draw.ps_uav_counter[reloc.slot] = handle;
                draw.ps_uav_counter_off[reloc.slot] = offset;
            }
            break;
        case RelocField::FragmentTyped:
        case RelocField::VertexTyped:
        case RelocField::FragmentUavTyped:
        case RelocField::VertexTable:
        case RelocField::FragmentTable:
            break;  // resolved above
        }
    }
    if (current < ops.size()) settle_residency(current);
    if (resources_lock.owns_lock()) resources_lock.unlock();
    // Dropped draws are released and skipped in place: moving the survivors
    // into another vector would move every surviving op again.
    bool any_dropped = false;
    for (usize i = 0; i < ops.size(); ++i) {
        if (dropped[i]) {
            // fill_backend_draw rejects a draw whose index or argument buffer
            // has no storage, or whose table cannot be published; its pass
            // still begins and ends.
            release_op(ops[i]);
            any_dropped = true;
        }
    }
    if (any_dropped) {
        // Rare: compact by moving only what follows the first drop.
        usize out = 0;
        for (usize i = 0; i < ops.size(); ++i) {
            if (dropped[i]) continue;
            if (out != i) ops[out] = std::move(ops[i]);
            ++out;
        }
        ops.erase(ops.begin() + static_cast<std::ptrdiff_t>(out), ops.end());
    }
}

usize MetalSubmitQueue::command_list_size(
    CommandListId id, const CommandListAccess& access) {
    if (access) {
        const auto* store = static_cast<const CommandListStore*>(access.get());
        return store->id == id ? store->ops.size() : 0u;
    }
    // The capturing thread owns its list's ops vector (append needs no lock),
    // so it reads the size without waiting behind a splice holding m_lists_mutex.
    if (t_capture != nullptr && t_capture_id == id) return t_capture->size();
    std::lock_guard<std::mutex> lock(m_lists_mutex);
    const auto found = m_command_lists.find(id);
    return found == m_command_lists.end() ? 0u : found->second->ops.size();
}

void MetalSubmitQueue::reset_command_list(CommandListId id) {
    std::vector<Op> discarded;
    {
        std::lock_guard<std::mutex> lock(m_lists_mutex);
        const auto found = m_command_lists.find(id);
        if (found == m_command_lists.end()) return;
        discarded = std::move(found->second->ops);
        found->second->ops.clear();
        found->second->relocs.clear();
        found->second->spliced = false;
        // Spliced ops still being encoded hold their own reference.
        found->second->arena.reset();
        found->second->joined.reset();
    }
    for (Op& op : discarded) {
        release_op(op);
    }
}

} // namespace vitreo::graphics
