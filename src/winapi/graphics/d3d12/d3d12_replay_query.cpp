// SPDX-License-Identifier: LGPL-2.1-only
/// @file d3d12_replay_query.cpp
/// @brief GPU-ordered readback, queries and predication.
///        Split out of d3d12_replay.cpp as verbatim code motion.

#include "winapi/graphics/d3d12/d3d12_replay_internal.hpp"
#include "winapi/graphics/common/gpu_event_signaler.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <thread>
#include <utility>

namespace vitreo::winapi::inline d3d12 {

bool Replayer::gpu_read(Resource& r, u64 offset, void* out, usize bytes) {
    ::vitreo::graphics::BackendBuffer* source = r.buffer();
    if (source == nullptr || bytes == 0) return false;
    // A GPU copy into CPU-visible memory, in order after everything
    // recorded so far (a resolve's GPU wait and copy included), then the
    // wait for it: the bytes as the GPU leaves them, from any heap type.
    ::vitreo::graphics::BackendBuffer* staging = nullptr;
    u64 staging_offset = 0;
    u8* host = nullptr;
    std::unique_ptr<::vitreo::graphics::BackendHeap> large;
    if (bytes <= CONSTANT_CHUNK_BYTES / 4) {
        if (!reserve(bytes, staging, staging_offset, host)) return false;
    } else {
        ::vitreo::graphics::BackendHeapDesc desc{};
        desc.size = (bytes + 0xFFFFu) & ~u64{0xFFFFu};
        desc.cpu_visible = true;
        desc.buffers_only = true;
        large = f.m_backend.create_heap(desc);
        if (!large || large->buffer() == nullptr ||
            large->host_pointer() == nullptr) {
            return false;
        }
        staging = large->buffer();
        host = static_cast<u8*>(large->host_pointer());
    }
    if (!f.m_backend.copy_buffer_region(staging, staging_offset, source,
                                        r.offset + offset, bytes)) {
        return false;
    }
    g_replay_cpu_waits.fetch_add(1, std::memory_order_relaxed);
    ::vitreo::graphics::frame_profile::WaitScope profile_wait("replay:query-read");
    if (auto completion = replay_flush_completion(f.m_backend)) {
        if (!completion->wait()) return false;
    } else if (!replay_wait_idle(f.m_backend)) {
        return false;
    }
    std::memcpy(out, host, bytes);
    return true;
}

void Replayer::query(ReplayState& st, const cmd::Query& c) {
    QueryHeap* heap = f.find_serial<QueryHeap>(c.heap, c.serial, Kind::QueryHeap);
    if (heap == nullptr || c.index >= heap->slots.size()) return;
    auto& slot = heap->slots[c.index];
    if (c.type == D3D12_QUERY_TYPE_TIMESTAMP) {
        // The time the GPU finished everything recorded before it (D3D12
        // "Timing": the End of a TIMESTAMP query), in GetTimestampFrequency
        // ticks -- the backend's host-clock nanoseconds.
        auto timestamp = f.m_backend.record_timestamp();
        if (!timestamp) {
            unimplemented("ExecuteCommandLists", "timestamps on this backend");
        }
        if (translation_ != nullptr) {
            // The slot is this list's once it executes, not at Close.
            if (timestamp) {
                translation_->query_ops.push_back({.heap = c.heap,
                                                   .serial = c.serial,
                                                   .index = c.index,
                                                   .timestamp = std::move(timestamp)});
            }
            return;
        }
        slot.timestamp = std::move(timestamp);
        return;
    }
    if (c.type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS ||
        c.type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS1 ||
        (c.type >= D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0 &&
         c.type <= D3D12_QUERY_TYPE_SO_STATISTICS_STREAM3)) {
        // Begin opens the query and End closes it; either starts a new
        // interval, so every GPU record belongs to exactly the queries open
        // over all of it.
        st.statistics_interval.reset();
        st.so_interval.reset();
        auto& open = st.statistics;
        const auto it = std::find_if(open.begin(), open.end(), [&](const auto& o) {
            return o.heap == c.heap && o.index == c.index;
        });
        if (c.begin) {
            if (it != open.end()) open.erase(it);
            auto result = std::make_shared<StatisticsResult>();
            result->type = c.type;
            open.push_back({c.heap, c.index, std::move(result)});
            return;
        }
        if (it == open.end()) return;
        slot.statistics = std::move(it->result);
        slot.occlusion.reset();
        slot.timestamp.reset();
        open.erase(it);
        return;
    }
    // OCCLUSION / BINARY_OCCLUSION: the samples that pass the depth and
    // stencil tests in the draws between Begin and End.
    if (c.begin) {
        st.occlusion = f.m_backend.create_occlusion_counter();
        if (!st.occlusion) {
            unimplemented("ExecuteCommandLists",
                          "occlusion queries on this backend");
        } else if (translation_ != nullptr) {
            // One run's samples: a list that runs again is replayed.
            translation_->occlusion_counters.push_back(st.occlusion);
            translation_->once = true;
        }
        return;
    }
    if (translation_ != nullptr) {
        translation_->query_ops.push_back({.heap = c.heap,
                                           .serial = c.serial,
                                           .index = c.index,
                                           .occlusion = std::move(st.occlusion)});
        st.occlusion.reset();
        return;
    }
    slot.occlusion = std::move(st.occlusion);
    slot.timestamp.reset();
    st.occlusion.reset();
}

namespace {

/// d3d12.h: UINT64s per query of @p type. One per occlusion / timestamp
/// query; D3D12_QUERY_DATA_PIPELINE_STATISTICS 11, ..._STATISTICS1 14,
/// D3D12_QUERY_DATA_SO_STATISTICS 2.
[[nodiscard]] u32 query_words(u32 type) {
    if (type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS) return 11u;
    if (type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS1) return 14u;
    return type >= D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0 &&
                   type <= D3D12_QUERY_TYPE_SO_STATISTICS_STREAM3
               ? 2u
               : 1u;
}

/// The values of @p sources, whose GPU work has completed, to @p host.
void write_query_values(const std::vector<QueryHeap::Slot>& sources, u32 words, bool binary,
                        u8* host) {
    for (usize index = 0; index < sources.size(); ++index) {
        if (words != 1u) {
            // A statistics query never ended reads zeros (the
            // runtime's debug layer reports it; nothing was counted).
            std::array<u64, 14> values{};
            if (sources[index].statistics) {
                statistics_values(*sources[index].statistics, values);
            }
            std::memcpy(host + index * words * 8u, values.data(), words * 8u);
            continue;
        }
        u64 result = 0;
        if (sources[index].occlusion) {
            result = sources[index].occlusion->samples();
            if (binary) result = result != 0 ? 1u : 0u;
        } else if (const auto& t = sources[index].timestamp) {
            // Ready once the submission holding it has completed;
            // its completion handler may trail the generation's.
            for (int spin = 0; spin < 200000 && !t->ready(); ++spin) {
                std::this_thread::yield();
            }
            result = t->ready() ? t->gpu_time_ns() : 0u;
        }
        std::memcpy(host + index * 8u, &result, 8u);
    }
}

}  // namespace

u8* Frontend::readback_host(const Resource& r) {
    if (r.heap_properties.type != D3D12_HEAP_TYPE_READBACK || !r.is_buffer() || r.tiled_buffer ||
        !r.memory || !r.memory->backend) {
        return nullptr;
    }
    auto* const base = static_cast<u8*>(r.memory->backend->host_pointer());
    return base != nullptr ? base + r.offset : nullptr;
}

void Frontend::defer_resolve(const cmd::ResolveQuery& c) {
    QueryHeap* heap = find_serial<QueryHeap>(c.heap, c.heap_serial, Kind::QueryHeap);
    Resource* dst = find_serial<Resource>(c.dst, c.dst_serial, Kind::Resource);
    if (heap == nullptr || dst == nullptr) return;
    u8* const host = readback_host(*dst);
    if (host == nullptr) return;
    DeferredResolve resolve{};
    const auto first = heap->slots.begin() + c.start;
    resolve.sources.assign(first, first + c.count);
    resolve.words = query_words(c.type);
    resolve.binary = c.type == D3D12_QUERY_TYPE_BINARY_OCCLUSION;
    resolve.host = host + c.offset;
    resolve.memory = dst->memory->backend;
    resolve.buffer = dst->buffer();
    const auto target =
        std::find_if(m_resolve_targets.begin(), m_resolve_targets.end(),
                     [&](const auto& t) { return t.first == resolve.buffer; });
    if (target == m_resolve_targets.end()) {
        m_resolve_targets.emplace_back(resolve.buffer, 0);
    } else {
        target->second = 0;
    }
    m_deferred_resolves.push_back(std::move(resolve));
}

bool Frontend::resolves_unfinished() {
    if (!m_deferred_resolves.empty()) return true;
    if (m_resolves_handed == 0) return false;
    if (m_resolve_fence->completed_value() < m_resolves_handed) return true;
    m_resolves_handed = 0;
    m_independent_resolves_handed = 0;
    m_resolve_targets.clear();
    return false;
}

bool Frontend::signal_follows_resolves() {
    if (!resolves_unfinished()) return false;
    return !m_independent_work || !m_deferred_resolves.empty() ||
           m_resolve_fence->completed_value() < m_independent_resolves_handed;
}

void Frontend::finish_resolves(
    std::shared_ptr<::vitreo::graphics::GpuCompletion> completion,
    std::shared_ptr<::vitreo::graphics::BackendFence> fence, u64 value) {
    (void)resolve_fence();
    const u64 done = ++m_resolve_value;
    m_resolves_handed = m_resolve_fence ? done : 0u;
    if (m_independent_work) m_independent_resolves_handed = m_resolves_handed;
    for (auto& target : m_resolve_targets) {
        if (target.second == 0) target.second = done;
    }
    // One thread runs these in request order (GpuEventSignaler), so a signal
    // handed over later never passes the values of an earlier one.
    GpuEventSignaler::instance().run_after(
        std::move(completion),
        [resolves = std::exchange(m_deferred_resolves, {}), own = m_resolve_fence, done,
         fence = std::move(fence), value] {
            for (const auto& r : resolves) {
                write_query_values(r.sources, r.words, r.binary, r.host);
            }
            if (own) (void)own->signal_cpu(done);
            // Refused when the CPU has raised the fence past it meanwhile.
            if (fence) (void)fence->finish_signal(value);
        });
}

void Frontend::order_after_resolves(const ::vitreo::graphics::BackendBuffer* buffer) {
    const auto target = std::find_if(m_resolve_targets.begin(), m_resolve_targets.end(),
                                     [buffer](const auto& t) { return t.first == buffer; });
    if (target == m_resolve_targets.end() || !resolves_unfinished()) return;
    if (target->second == 0) finish_resolves(m_backend.flush_completion());
    (void)m_resolve_fence->wait_gpu(target->second);
}

namespace {

/// Whether two READBACK buffers share bytes (Learn, CreatePlacedResource:
/// placed resources may overlap).
[[nodiscard]] bool readback_overlap(const Resource& a, const Resource& b) {
    const u8* const first = Frontend::readback_host(a);
    const u8* const second = Frontend::readback_host(b);
    return first == nullptr || second == nullptr ||
           (first < second + b.desc.width && second < first + a.desc.width);
}

}  // namespace

bool Replayer::order_readback_write(const Resource* r, u64 serial) {
    if (r == nullptr || Frontend::readback_host(*r) == nullptr) return true;
    if (translation_ != nullptr) {
        // Values this list resolves are written after all its copies. Where
        // both write the same buffer only the replay orders them.
        for (const auto& op : translation_->query_ops) {
            if (op.kind != CloseTranslation::QueryOp::Kind::Resolve) continue;
            const Resource* const resolved = f.find_serial<Resource>(
                op.resolve.dst, op.resolve.dst_serial, Kind::Resource);
            if (resolved == nullptr || readback_overlap(*resolved, *r)) {
                translation_->refusal = "close-fallback:resolve-overwritten";
                if (t_parallel_replay_abort != nullptr) *t_parallel_replay_abort = true;
                return false;
            }
        }
        const std::pair<GuestAddr, u64> key{r->address, serial};
        auto& writes = translation_->readback_writes;
        if (std::find(writes.begin(), writes.end(), key) == writes.end()) writes.push_back(key);
        return true;
    }
    if (t_parallel_replay_abort != nullptr) {
        if (f.m_resolve_targets.empty()) return true;
        *t_parallel_replay_abort = true;
        return false;
    }
    f.order_after_resolves(r->buffer());
    return true;
}

void Replayer::resolve_query(const cmd::ResolveQuery& c) {
    QueryHeap* heap =
        f.find_serial<QueryHeap>(c.heap, c.heap_serial, Kind::QueryHeap);
    Resource* dst = resource(c.dst, c.dst_serial);
    if (heap == nullptr || dst == nullptr || dst->buffer() == nullptr) return;
    if (Frontend::readback_host(*dst) != nullptr) {
        if (translation_ != nullptr) {
            translation_->query_ops.push_back(
                {.kind = CloseTranslation::QueryOp::Kind::Resolve, .resolve = c});
        } else {
            f.defer_resolve(c);
        }
        return;
    }
    // The results exist only once the GPU has run the queries, so the
    // values are written by the CPU after the work recorded so far
    // completes, into upload space a GPU copy then moves into the
    // destination -- a copy that waits for that write on a private fence,
    // so every later command (a copy to a readback buffer, a predicate)
    // reads the resolved data in order, without the CPU waiting here.
    const auto first = heap->slots.begin() + c.start;
    std::vector<QueryHeap::Slot> sources(first, first + c.count);
    const u32 words = query_words(c.type);
    const usize bytes = static_cast<usize>(c.count) * words * 8u;
    ::vitreo::graphics::BackendBuffer* staging = nullptr;
    u64 staging_offset = 0;
    u8* host = nullptr;
    ::vitreo::graphics::BackendFence* fence = f.resolve_fence();
    // A resolve larger than the upload ring's share gets its own CPU-visible
    // heap, kept alive until the CPU write is done (the GPU copy retains it).
    std::shared_ptr<::vitreo::graphics::BackendHeap> large;
    if (bytes > CONSTANT_CHUNK_BYTES / 4) {
        ::vitreo::graphics::BackendHeapDesc desc{};
        desc.size = (bytes + 0xFFFFu) & ~u64{0xFFFFu};
        desc.cpu_visible = true;
        desc.buffers_only = true;
        large = f.m_backend.create_heap(desc);
        if (large && large->buffer() != nullptr &&
            large->host_pointer() != nullptr) {
            staging = large->buffer();
            host = static_cast<u8*>(large->host_pointer());
        }
    } else {
        (void)reserve(bytes, staging, staging_offset, host);
    }
    if (fence == nullptr || staging == nullptr || host == nullptr) {
        unimplemented("ResolveQueryData",
                      "no upload space or fence for the resolved values");
        return;
    }
    // Its values must not pass deferred ones still to be written.
    if (!f.m_deferred_resolves.empty()) f.finish_resolves(replay_flush_completion(f.m_backend));
    const u64 value = ++f.m_resolve_value;
    const bool binary = c.type == D3D12_QUERY_TYPE_BINARY_OCCLUSION;
    auto completion = replay_flush_completion(f.m_backend);
    std::shared_ptr<::vitreo::graphics::BackendFence> keep = f.m_resolve_fence;
    GpuEventSignaler::instance().run_after(
        std::move(completion),
        [sources = std::move(sources), host, binary, keep, value, words,
         large]() {
            write_query_values(sources, words, binary, host);
            (void)keep->signal_cpu(value);
        });
    if (!fence->wait_gpu(value) ||
        !f.m_backend.copy_buffer_region(dst->buffer(), dst->offset + c.offset,
                                        staging, staging_offset, bytes)) {
        d3d12_dropped("ResolveQueryData: the backend refused the copy");
    }
    if (large) {
        rr.scratch_heaps.push_back({large, generation()});
    }
}

void Replayer::set_predication(ReplayState& st, const cmd::SetPredication& c) {
    st.predicated_off = false;
    if (c.buffer == 0) return;
    Resource* r = resource(c.buffer, c.serial);
    if (r == nullptr) return;
    // Metal has no predicated rendering: the predicate is read once the GPU
    // has written it (everything recorded so far), and decides for every
    // predicated operation until the next SetPredication (Learn:
    // EQUAL_ZERO skips when the 64-bit value is 0, NOT_EQUAL_ZERO when it
    // is not).
    u64 predicate = 0;
    if (!gpu_read(*r, c.offset, &predicate, sizeof(predicate))) {
        d3d12_dropped("SetPredication: the predicate could not be read");
        return;
    }
    st.predicated_off = c.op == D3D12_PREDICATION_OP_EQUAL_ZERO
                            ? predicate == 0
                            : predicate != 0;
}

}  // namespace vitreo::winapi::d3d12
