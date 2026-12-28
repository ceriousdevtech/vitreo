// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file tier1_helpers.cpp
/// @brief The host threads that compile tier 1 for guest threads.

#include "tier1_helpers.hpp"

#include "block_decoder.hpp"
#include "core/cpu/jit/jit_compiler.hpp"
#include "core/cpu/jit/jit_tier_queue.hpp"
#include "core/memory/guest_memory.hpp"
#include "core/memory/mem_watch.hpp"
#include "winapi/core/thunk_registry.hpp"

#include <pthread.h>
#include <pthread/qos.h>

#include <array>
#include <cstdio>
#include <cstring>
#include <optional>

namespace vitreo::cli {

namespace {

using cpu::jit::JitCompiler;
using cpu::jit::QueuedTier1;
using cpu::jit::Tier1Queue;

constexpr usize kHelpers = 2;
static_assert(kHelpers <= Tier1Queue::kMaxHelpers);
/// As every guest thread that compiles.
constexpr usize kStackSize = 512 * 1024;

/// Marks the lines of a block as code, so that a store to them is reported.
class HeldLines {
public:
    explicit HeldLines(GuestMemory& memory) : m_memory(memory) {}
    ~HeldLines() { release(); }
    HeldLines(const HeldLines&) = delete;
    HeldLines& operator=(const HeldLines&) = delete;

    void hold(GuestAddr lo, GuestAddr hi) {
        m_memory.retain_jit_code_range(lo, hi);
        release();
        m_lo = lo;
        m_hi = hi;
    }

private:
    void release() {
        if (m_lo != m_hi) m_memory.release_jit_code_range(m_lo, m_hi);
        m_lo = m_hi = 0;
    }
    GuestMemory& m_memory;
    GuestAddr m_lo{0};
    GuestAddr m_hi{0};
};

/// Decode what the guest thread decoded and compile it. As in the dispatcher
/// (prepare_dispatch_block), a decode counts when no store came near before
/// its lines were held; the compile then checks the bytes against the request.
bool compile_one(GuestMemory& memory, JitCompiler& compiler, const QueuedTier1& job) {
    if (mem_watch_force_interpreter().load(std::memory_order_relaxed)) return false;
    HeldLines held(memory);
    for (int attempt = 0; attempt < 2; ++attempt) {
        const u64 writes = memory.code_write_sequence(job.start);
        const cpu::jit::BasicBlock block = decode_basic_block(memory, job.start, job.is_64bit);
        if (block.instruction_count == 0 || block.byte_length == 0) return false;
        held.hold(job.start, job.start + block.byte_length);
        if (memory.code_write_sequence(job.start) != writes) continue;
        return compiler.compile_queued_tier1(block, job);
    }
    return false;
}

}  // namespace

struct Tier1Helpers::Threads {
    GuestMemory& memory;
    winapi::ThunkRegistry& thunks;
    std::array<pthread_t, kHelpers> threads{};
    usize started{0};

    void serve() {
        (void)pthread_setname_np("vitreo tier-1");
        // Made for the first request: most programs run nothing but the code
        // of their images, which never asks.
        std::optional<JitCompiler> own;
        QueuedTier1 job;
        while (Tier1Queue::take(job)) {
            JitCompiler& compiler = own ? *own : own.emplace(memory);
            // What prepare_dispatch_block does before a guest thread compiles.
            compiler.set_thunk_region(thunks.thunk_base(), thunks.thunk_region_end());
            compiler.set_inchain_slot_map(thunks.in_chain_slot_map());
            (void)compiler.synchronize_arena_generation();
            (void)compiler.synchronize_executable_writes();
            Tier1Queue::finished(job, compile_one(memory, compiler, job));
        }
    }
};

Tier1Helpers::Tier1Helpers(GuestMemory& memory, winapi::ThunkRegistry& thunks)
    : m_threads(new Threads{memory, thunks}) {
    pthread_attr_t attributes;
    if (pthread_attr_init(&attributes) != 0) return;
    (void)pthread_attr_setstacksize(&attributes, kStackSize);
    (void)pthread_attr_set_qos_class_np(&attributes, QOS_CLASS_UTILITY, 0);
    Tier1Queue::open(memory);
    for (pthread_t& thread : m_threads->threads) {
        const int error = pthread_create(&thread, &attributes, [](void* self) -> void* {
            static_cast<Threads*>(self)->serve();
            return nullptr;
        }, m_threads.get());
        if (error != 0) {
            std::fprintf(stderr, "[jit] tier-1 helper not started: %s\n", std::strerror(error));
            break;
        }
        Tier1Queue::enlist(thread);
        ++m_threads->started;
    }
    (void)pthread_attr_destroy(&attributes);
    // Without helpers the guest threads compile for themselves.
    if (m_threads->started == 0) Tier1Queue::close();
}

Tier1Helpers::~Tier1Helpers() {
    Tier1Queue::close();
    for (usize i = 0; i < m_threads->started; ++i) (void)pthread_join(m_threads->threads[i], nullptr);
}

}  // namespace vitreo::cli
