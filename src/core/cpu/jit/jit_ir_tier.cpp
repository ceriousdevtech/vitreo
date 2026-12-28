// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file jit_ir_tier.cpp
/// @brief IR tier-up: tier-0 entry counters, the process-wide hot identity
///        set and the tier-1 recompile they request
///        (jit_compiler_cold_residency.hpp).

#include "jit_compiler.hpp"
#include "jit_emit_internal.hpp"
#include "jit_helpers.hpp"
#include "jit_tier_queue.hpp"
#include "stencils.hpp"
#include "jit_compile_internal.hpp"
#include "core/cpu/jit/core_jit_switches.hpp"

#include <vitreo/hash.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <chrono>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <sys/mman.h>

namespace vitreo::cpu::jit {

using namespace jit_detail;

namespace {

std::atomic<int> g_threshold_override{-1};

bool tier_threshold_overridden() noexcept {
    static const bool env_set = [] {
        const char* s = switches::core_jit::jit_ir_tier_threshold.c_str();
        return s != nullptr && *s != '\0';
    }();
    return env_set || g_threshold_override.load(std::memory_order_relaxed) >= 0;
}

bool final_transfer(const BasicBlock& block) noexcept {
    return block.short_dynamic_transfer && !tier_threshold_overridden();
}

u32 env_threshold() noexcept {
    static const u32 value = [] {
        const char* s = switches::core_jit::jit_ir_tier_threshold.c_str();
        if (s == nullptr || *s == '\0') return JitCompiler::kDefaultIrTierThreshold;
        char* end = nullptr;
        const unsigned long v = std::strtoul(s, &end, 0);
        if (end == s || *end != '\0') {
            std::fprintf(stderr,
                         "[vitreo] VITREO_JIT_IR_TIER_THRESHOLD=\"%s\" is not a "
                         "number; using %u\n",
                         s, JitCompiler::kDefaultIrTierThreshold);
            return JitCompiler::kDefaultIrTierThreshold;
        }
        return v > JitCompiler::kMaxIrTierThreshold
                   ? JitCompiler::kMaxIrTierThreshold
                   : static_cast<u32>(v);
    }();
    return value;
}

// ---- Tier slots -------------------------------------------------------------
// One per tier-0 translation, in one lazily committed mapping: the slot's
// metadata, and after all of them one u32 down-counter per slot that the
// site decrements inline (JitContext::tier_counters is its base). A site's
// data word is its slot index: below 2^26, so no branch decoder
// (jit_split_layout) reads it as a branch. Slot 0 is never bound.
struct TierSlot {
    u64 start;      ///< guest block start
    u64 code_hash;  ///< identity the slot was bound under
    u32 cold_run : 31;  ///< the translation's cold-counter run unit, 0 for none
    u32 is_64bit : 1;
    /// Entries by the time the counter requests tier 1: as bound, and those
    /// of each wait for a helper on top.
    u32 threshold;
    u64 reserved;
};
constexpr usize kMaxSlots = usize{1} << 21;
constexpr usize kSlotBytes = kMaxSlots * sizeof(TierSlot);
constexpr usize kRegionBytes = kSlotBytes + kMaxSlots * sizeof(u32);
// A site reaches its counter with ADD #hi, LSL #12 and a scaled LDR/STR #lo.
static_assert((kMaxSlots - 1) * sizeof(u32) >> 12 <= 4095,
              "ADD (immediate, LSL #12) cannot reach every counter");
// Bit 31 clear: not yet requested. A queued or parked counter asks again after
// this many more entries, never "never": sites count with a plain load and
// store, so a thread between the two undoes whatever the service of another
// thread's request wrote. Parked for 2^31 entries, the hottest loops of a game
// whose twelve threads share them stayed at tier 0 for good.
constexpr u32 kCounterQueued = 1023;     ///< the request is in a ring
constexpr u32 kCounterParked = 0xFFFF;   ///< a declined identity
constexpr u32 kTierRetryEntries = JitCompiler::kTierRetryEntries;
static_assert(kTierRetryEntries >= 1 && kTierRetryEntries <= 0x10000,
              "the tail re-arms with one MOVZ");

std::mutex g_slot_mu;  ///< creates the region; the rest is atomic
std::atomic<TierSlot*> g_slots{nullptr};
std::atomic<u32*> g_counters{nullptr};
bool g_slots_failed{false};
std::atomic<usize> g_slots_used{1};
std::atomic<usize> g_slot_limit{kMaxSlots};
std::atomic<bool> g_exhaustion_logged{false};

TierSlot* slot_region() {
    if (TierSlot* const s = g_slots.load(std::memory_order_acquire)) return s;
    std::lock_guard<std::mutex> lock(g_slot_mu);
    if (g_slots.load(std::memory_order_relaxed) == nullptr && !g_slots_failed) {
        void* p = ::mmap(nullptr, kRegionBytes, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANON, -1, 0);
        if (p == MAP_FAILED) {
            g_slots_failed = true;
            std::fprintf(stderr,
                         "[vitreo] JIT IR tier: counter region mmap failed; "
                         "blocks stay at tier 0 (stencils, no counter)\n");
            return nullptr;
        }
        g_counters.store(reinterpret_cast<u32*>(static_cast<u8*>(p) + kSlotBytes),
                         std::memory_order_release);
        g_slots.store(static_cast<TierSlot*>(p), std::memory_order_release);
    }
    return g_slots.load(std::memory_order_relaxed);
}

bool slots_available() {
    return slot_region() != nullptr &&
           g_slots_used.load(std::memory_order_relaxed) <
               g_slot_limit.load(std::memory_order_relaxed);
}

u32 alloc_slot(GuestAddr start, u64 code_hash, bool is_64bit, u32 cold_run,
               u32 threshold) {
    TierSlot* const slots = g_slots.load(std::memory_order_acquire);
    if (slots == nullptr) return 0;
    const usize limit = g_slot_limit.load(std::memory_order_relaxed);
    usize at = g_slots_used.load(std::memory_order_relaxed);
    do {
        if (at >= limit) {
            if (!g_exhaustion_logged.exchange(true, std::memory_order_relaxed)) {
                std::fprintf(stderr,
                             "[vitreo] JIT IR tier: %zu counter slots exhausted; "
                             "later blocks stay at tier 0 (stencils, no counter)\n",
                             limit);
            }
            return 0;
        }
    } while (!g_slots_used.compare_exchange_weak(at, at + 1, std::memory_order_relaxed));
    // Nothing refers to the slot before the site that names it is published.
    TierSlot& s = slots[at];
    s.start = start;
    s.code_hash = code_hash;
    s.cold_run = cold_run & 0x7FFFFFFFu;
    s.is_64bit = is_64bit;
    s.threshold = threshold < 2 ? 2 : threshold;
    // The threshold-th decrement takes the counter to -1, which requests.
    __atomic_store_n(&g_counters.load(std::memory_order_relaxed)[at],
                     s.threshold - 1, __ATOMIC_RELAXED);
    return static_cast<u32>(at);
}

/// Entries counted against a bound slot; the site's plain read-modify-write
/// may lose a concurrent decrement, so this is approximate under threads.
u32 slot_entries(usize index) noexcept {
    const u32* counters = g_counters.load(std::memory_order_acquire);
    const TierSlot* const slots = g_slots.load(std::memory_order_acquire);
    if (counters == nullptr || slots == nullptr) return 0;
    const auto left =
        static_cast<i32>(__atomic_load_n(&counters[index], __ATOMIC_RELAXED));
    // Above its initial value only once parked or re-armed, both of which
    // happen only after the threshold was reached.
    const u32 threshold = slots[index].threshold;
    if (i64{left} > i64{threshold} - 1) return threshold;
    const i64 entries = i64{threshold} - 1 - left;
    return entries <= 0 ? 0u
                        : static_cast<u32>(std::min<i64>(entries, 0xFFFFFFFFll));
}

/// A ring entry is a bound site's data word; slot 0 is the unbound form.
const TierSlot* slot_from_request(u64 index) noexcept {
    const TierSlot* const slots = g_slots.load(std::memory_order_acquire);
    if (slots == nullptr || index == 0 || index >= kMaxSlots) return nullptr;
    return slots + index;
}

// ---- Hot identities ---------------------------------------------------------
struct Identity {
    GuestAddr start;
    u64 code_hash;
    bool operator==(const Identity&) const = default;
};
struct IdentityHash {
    usize operator()(const Identity& id) const noexcept {
        return static_cast<usize>(id.start ^ (id.code_hash * 0x9E3779B97F4A7C15ull));
    }
};
constexpr usize kHotShards = 16;
struct HotShard {
    JitLeafLock mu;
    std::unordered_set<Identity, IdentityHash> set;
};
/// One process-wide identity set: hot (tier 1 requested) or IR-declined.
struct IdentitySet {
    std::array<HotShard, kHotShards> shards;
    std::atomic<usize> count{0};

    HotShard& shard(GuestAddr start) noexcept {
        return shards[(start >> 4) & (kHotShards - 1)];
    }
    bool insert(GuestAddr start, u64 code_hash) {
        HotShard& s = shard(start);
        std::lock_guard<JitLeafLock> lock(s.mu);
        if (!s.set.insert(Identity{start, code_hash}).second) return false;
        count.fetch_add(1, std::memory_order_release);
        return true;
    }
    bool contains(GuestAddr start, u64 code_hash) {
        if (count.load(std::memory_order_acquire) == 0) return false;
        HotShard& s = shard(start);
        std::lock_guard<JitLeafLock> lock(s.mu);
        return s.set.count(Identity{start, code_hash}) != 0;
    }
    void clear() {
        for (HotShard& s : shards) {
            std::lock_guard<JitLeafLock> lock(s.mu);
            s.set.clear();
        }
        count.store(0, std::memory_order_release);
    }
};
IdentitySet g_hot;
IdentitySet g_declined;

struct Stats {
    std::atomic<u64> tier0_compiles{0};
    std::atomic<u64> uncounted{0};
    std::atomic<u64> tier1_compiles{0};
    std::atomic<u64> requests{0};
    std::atomic<u64> promotions{0};
    std::atomic<u64> withdrawals{0};
    std::atomic<u64> store_tier1{0};
    std::atomic<u64> declines{0};
    std::atomic<u64> parked{0};
};
Stats g_stats;

void bump(std::atomic<u64>& a) noexcept { a.fetch_add(1, std::memory_order_relaxed); }

constexpr u32 kBlrX30 = 0xD63F03C0u;  // BLR X30

void print_ir_tier_stats() {
    const JitCompiler::IrTierStats s = JitCompiler::ir_tier_stats();
    std::fprintf(stderr,
                 "[jit] ir-tier threshold=%u tier0=%llu uncounted=%llu tier1=%llu "
                 "requests=%llu promotions=%llu withdrawals=%llu store-tier1=%llu "
                 "declines=%llu parked=%llu\n",
                 JitCompiler::ir_tier_threshold(),
                 static_cast<unsigned long long>(s.tier0_compiles),
                 static_cast<unsigned long long>(s.uncounted),
                 static_cast<unsigned long long>(s.tier1_compiles),
                 static_cast<unsigned long long>(s.requests),
                 static_cast<unsigned long long>(s.promotions),
                 static_cast<unsigned long long>(s.withdrawals),
                 static_cast<unsigned long long>(s.store_tier1),
                 static_cast<unsigned long long>(s.declines),
                 static_cast<unsigned long long>(s.parked));
    const Tier1Queue::Stats q = Tier1Queue::stats();
    std::fprintf(stderr,
                 "[jit] ir-tier helpers: queued=%llu ready=%llu retried=%llu "
                 "taken-back=%llu raised=%llu refused=%llu\n",
                 static_cast<unsigned long long>(q.queued),
                 static_cast<unsigned long long>(q.ready),
                 static_cast<unsigned long long>(q.retried),
                 static_cast<unsigned long long>(q.taken_back),
                 static_cast<unsigned long long>(q.raised),
                 static_cast<unsigned long long>(q.refused));
}

bool tier_entry_scratch_enabled() noexcept {
    static const bool enabled =
        switches::core_jit::jit_tier_entry_scratch.enabled();
    return enabled;
}

bool scratch_tier_site(const u32* w) noexcept {
    return w[0] == arm64::ldr_x_uoff(16, REG_JIT_CTX, JIT_CTX_OFF_TIER_COUNTERS >> 3) &&
           w[5] == arm64::tbz(30, 31, 6 * sizeof(u32)) &&
           w[6] == arm64::nop() && w[7] == arm64::nop();
}

/// Flag-neutral; X30 is scratch. Only the ordinary body-head variant may
/// also clobber X16. Keep the tail/data positions for stored translations.
void write_tier_site(u32* w, u32 slot, u32 tail_word, bool scratch_x16) noexcept {
    using namespace arm64;
    constexpr u32 save = JIT_CTX_OFF_COLD_COUNTER_SAVE >> 3;
    const u64 off = u64{slot} * sizeof(u32);
    if (scratch_x16) {
        w[0] = ldr_x_uoff(16, REG_JIT_CTX, JIT_CTX_OFF_TIER_COUNTERS >> 3);
        w[1] = add_x_imm_lsl12(16, 16, off >> 12);
        w[2] = ldr_w_uoff(30, 16, (off & 0xFFF) >> 2);
        w[3] = sub_w_imm(30, 30, 1);
        w[4] = str_w_uoff(30, 16, (off & 0xFFF) >> 2);
        w[5] = tbz(30, 31, 6 * sizeof(u32));
        w[6] = nop();
        w[7] = nop();
    } else {
        w[0] = str_x_uoff(16, REG_JIT_CTX, save);
        w[1] = ldr_x_uoff(16, REG_JIT_CTX, JIT_CTX_OFF_TIER_COUNTERS >> 3);
        w[2] = add_x_imm_lsl12(16, 16, off >> 12);
        w[3] = ldr_w_uoff(30, 16, (off & 0xFFF) >> 2);
        w[4] = sub_w_imm(30, 30, 1);
        w[5] = str_w_uoff(30, 16, (off & 0xFFF) >> 2);
        w[6] = ldr_x_uoff(16, REG_JIT_CTX, save);
        w[7] = tbz(30, 31, 4 * sizeof(u32));
    }
    w[8] = tail_word;
    w[9] = kBlrX30;
    w[10] = slot;
}

bool is_tier_site(const u32* w, u32 tail_word) noexcept {
    return ((w[0] == arm64::str_x_uoff(16, REG_JIT_CTX, JIT_CTX_OFF_COLD_COUNTER_SAVE >> 3) &&
             w[1] == arm64::ldr_x_uoff(16, REG_JIT_CTX, JIT_CTX_OFF_TIER_COUNTERS >> 3)) ||
            scratch_tier_site(w)) &&
           w[8] == tail_word && w[9] == kBlrX30;
}

[[maybe_unused]] const bool g_stats_at_exit = [] {
    if (switches::core_jit::jit_ir_tier_stats.enabled()) {
        std::atexit(print_ir_tier_stats);
    }
    return true;
}();

// ---- VITREO_JIT_TIER_DIAG ---------------------------------------------------
// Plain u64 words: the tails bump them with a non-atomic LDR/ADD/STR (a
// diagnostic may lose a concurrent bump), C++ with relaxed atomics.
u64 g_tier_diag[JitCompiler::kDiagCount]{};
static_assert(sizeof(TierSlot) == 32, "the diag tail indexes slots with LSL #5");

u64 counter_ticks() noexcept { return __builtin_arm_rsr64("cntvct_el0"); }
u64 counter_hz() noexcept {
    const u64 hz = __builtin_arm_rsr64("cntfrq_el0");
    return hz != 0 ? hz : 24000000;
}

/// Per-second deltas of the diag words and the tier stats, until exit.
void tier_diag_reporter() {
    u64 last[JitCompiler::kDiagCount]{};
    JitCompiler::IrTierStats lt{};
    const auto t0 = std::chrono::steady_clock::now();
    const double us_per_tick = 1e6 / static_cast<double>(counter_hz());
    for (;;) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        u64 now[JitCompiler::kDiagCount];
        for (u32 i = 0; i < JitCompiler::kDiagCount; ++i) {
            now[i] = __atomic_load_n(&g_tier_diag[i], __ATOMIC_RELAXED);
        }
        const JitCompiler::IrTierStats st = JitCompiler::ir_tier_stats();
        const auto d = [&](u32 i) { return static_cast<unsigned long long>(now[i] - last[i]); };
        const u64 age_n = now[JitCompiler::kDiagAgeN] - last[JitCompiler::kDiagAgeN];
        const double age_avg =
            age_n ? static_cast<double>(now[JitCompiler::kDiagAgeSum] -
                                        last[JitCompiler::kDiagAgeSum]) * us_per_tick /
                        static_cast<double>(age_n)
                  : 0.0;
        const double t = std::chrono::duration<double>(
                             std::chrono::steady_clock::now() - t0).count();
        std::fprintf(stderr,
                     "[jit] tier-diag t=%.0f tier_calls=%llu full=%llu cold_calls=%llu "
                     "services=%llu drains=%llu drained=%llu drains_full=%llu "
                     "wd_dup=%llu wd_missing=%llu cold_req=%llu age_avg_us=%.1f "
                     "age_max_us=%.1f tier0=%llu tier1=%llu promotions=%llu "
                     "withdrawals=%llu img_t0_uncounted=%llu img_other=%llu "
                     "img_bypass_count_first=%llu img_bypass_tierup=%llu\n",
                     t, d(JitCompiler::kDiagTierCalls), d(JitCompiler::kDiagTierFull),
                     d(JitCompiler::kDiagColdCalls), d(JitCompiler::kDiagServices),
                     d(JitCompiler::kDiagDrains), d(JitCompiler::kDiagDrained),
                     d(JitCompiler::kDiagDrainsFull), d(JitCompiler::kDiagWithdrawDup),
                     d(JitCompiler::kDiagWithdrawMissing),
                     d(JitCompiler::kDiagColdRequests), age_avg,
                     static_cast<double>(now[JitCompiler::kDiagAgeMax]) * us_per_tick,
                     static_cast<unsigned long long>(st.tier0_compiles - lt.tier0_compiles),
                     static_cast<unsigned long long>(st.tier1_compiles - lt.tier1_compiles),
                     static_cast<unsigned long long>(st.promotions - lt.promotions),
                     static_cast<unsigned long long>(st.withdrawals - lt.withdrawals),
                     d(JitCompiler::kDiagImgAdoptUncounted), d(JitCompiler::kDiagImgAdoptOther),
                     d(JitCompiler::kDiagImgBypassCountFirst),
                     d(JitCompiler::kDiagImgBypassTierup));
        __atomic_store_n(&g_tier_diag[JitCompiler::kDiagAgeMax], 0, __ATOMIC_RELAXED);
        for (u32 i = 0; i < JitCompiler::kDiagCount; ++i) last[i] = now[i];
        last[JitCompiler::kDiagAgeMax] = 0;
        lt = st;
    }
}

[[maybe_unused]] const bool g_diag_reporter = [] {
    if (switches::core_jit::jit_tier_diag.enabled()) {
        std::thread(tier_diag_reporter).detach();
    }
    return true;
}();

bool env_tierup_drain() noexcept {
    static const bool on = switches::core_jit::jit_tierup_drain.enabled();
    return on;
}

}  // namespace

u32 JitCompiler::ir_tier_threshold() noexcept {
    const int v = g_threshold_override.load(std::memory_order_relaxed);
    return v < 0 ? env_threshold() : static_cast<u32>(v);
}

u32 JitCompiler::ir_tier_threshold_for(const BasicBlock& block) const {
    const u32 global = ir_tier_threshold();
    if (tier_threshold_overridden()) return global;
    if (block.byte_length == 0) return global;
    // Avoid a counter and a second compile for a generated trace that
    // already combined multiple blocks. Use the decoder's decision so
    // explicit trace limits and terminal branches keep their usual tier.
    // Longer straight-line transfers benefit from optimized register
    // allocation. Compile them directly, leaving small ones to stencils.
    if (block.traced_distant_guard ||
        (block.short_dynamic_transfer && block.instruction_count > 8)) return global;
    GuestImageIdentity image{};
    return m_memory.images().lookup_clean(block.start_addr, block.byte_length, image)
               ? global
               : kDynamicCodeIrTierThreshold;
}

const bool JitCompiler::s_tier_diag = switches::core_jit::jit_tier_diag.enabled();

bool JitCompiler::apply_high_pins_switch() noexcept {
    const char* e = switches::core_jit::jit_high_pins.c_str();
    if (e == nullptr || *e == '\0') return false;
    u8 guests[4];
    u32 n = 0;
    const char* p = e;
    while (*p != '\0' && n < 4) {
        char* end = nullptr;
        const long g = std::strtol(p, &end, 10);
        if (end == p || g < 8 || g > 15) return false;
        for (u32 k = 0; k < n; ++k) if (guests[k] == g) return false;
        guests[n++] = static_cast<u8>(g);
        p = (*end == ',') ? end + 1 : end;
        if (*end != ',' && *end != '\0') return false;
    }
    if (n != 4 || *p != '\0') return false;
    static constexpr u8 kHomes[4] = {11, 6, 7, 10};
    HighPinTable t{{0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF}};
    for (u32 k = 0; k < 4; ++k) t.v[guests[k] - 8] = kHomes[k];
    kStdHighPins64 = t;
    return true;
}

namespace {
[[maybe_unused]] const bool g_high_pins_applied = JitCompiler::apply_high_pins_switch();
}  // namespace

void JitCompiler::tier_diag_add(u32 idx, u64 n) noexcept {
    if (idx < kDiagCount) __atomic_fetch_add(&g_tier_diag[idx], n, __ATOMIC_RELAXED);
}

u64 JitCompiler::tier_diag_value(u32 idx) noexcept {
    return idx < kDiagCount ? __atomic_load_n(&g_tier_diag[idx], __ATOMIC_RELAXED) : 0;
}

bool JitCompiler::tierup_drain_enabled() noexcept { return env_tierup_drain(); }

u64* JitCompiler::tier_diag_word(u32 idx) noexcept {
    return &g_tier_diag[idx < kDiagCount ? idx : 0];
}

void JitCompiler::set_ir_tier_threshold_for_test(int threshold) noexcept {
    g_threshold_override.store(
        threshold < 0 ? -1
                      : static_cast<int>(std::min<u32>(static_cast<u32>(threshold),
                                                       kMaxIrTierThreshold)),
        std::memory_order_relaxed);
}

void JitCompiler::reset_ir_tier_for_test() {
    g_hot.clear();
    g_declined.clear();
}

void JitCompiler::set_tier_slot_limit_for_test(usize limit) noexcept {
    g_slot_limit.store(limit == 0 ? kMaxSlots : std::min(limit, kMaxSlots));
    g_exhaustion_logged.store(false);
}

usize JitCompiler::tier_slots_used_for_test() noexcept {
    return g_slots_used.load(std::memory_order_relaxed);
}

JitCompiler::IrTierStats JitCompiler::ir_tier_stats() noexcept {
    const auto ld = [](const std::atomic<u64>& a) {
        return a.load(std::memory_order_relaxed);
    };
    IrTierStats out;
    out.tier0_compiles = ld(g_stats.tier0_compiles);
    out.uncounted = ld(g_stats.uncounted);
    out.tier1_compiles = ld(g_stats.tier1_compiles);
    out.requests = ld(g_stats.requests);
    out.promotions = ld(g_stats.promotions);
    out.withdrawals = ld(g_stats.withdrawals);
    out.store_tier1 = ld(g_stats.store_tier1);
    out.declines = ld(g_stats.declines);
    out.parked = ld(g_stats.parked);
    return out;
}

u32 JitCompiler::tier_counter_site_word() noexcept {
    return arm64::ldr_x_uoff(30, REG_JIT_CTX,
                             (JIT_CTX_OFF_DISPATCH_TAIL >> 3) + kTierCounter);
}

u32* JitCompiler::tier_counter_base() noexcept {
    return g_counters.load(std::memory_order_acquire);
}

u32 JitCompiler::tier_counter_value_for_test(u32 data_word) noexcept {
    if (data_word == 0 || data_word >= g_slots_used.load(std::memory_order_relaxed)) return 0;
    return slot_entries(data_word);
}

void JitCompiler::mark_tier_hot(GuestAddr start, u64 code_hash) {
    if (g_hot.insert(start, code_hash)) bump(g_stats.promotions);
}

bool JitCompiler::tier_hot(GuestAddr start, u64 code_hash) {
    return g_hot.contains(start, code_hash);
}

void JitCompiler::mark_tier_declined(GuestAddr start, u64 code_hash) {
    if (g_declined.insert(start, code_hash)) bump(g_stats.declines);
}

bool JitCompiler::tier_declined(GuestAddr start, u64 code_hash) {
    return g_declined.contains(start, code_hash);
}

void JitCompiler::select_ir_tier(const BasicBlock& block, u64 code_hash,
                                 bool have_hash) {
    m_tier_active = false;
    m_tier_stencil = false;
    m_tier_counted = false;
    m_tier_final = false;
    m_tier_threshold = ir_tier_threshold_for(block);
    if (!have_hash || m_tier_threshold <= 1 || !ir_gate_open(block)) return;
    // Short generated call/return blocks are final stencil translations.
    // No counter slot, withdrawal, or second emission. Keep ordinary link
    // guards, code identity checks, fault handling and residency profiling.
    if (final_transfer(block)) {
        m_tier_stencil = true;
        return;
    }
    m_tier_active = true;
    // The IR declined this identity at its tier-up: tier 0 is final.
    if (tier_declined(block.start_addr, code_hash)) {
        m_tier_stencil = true;
        m_tier_final = true;
        return;
    }
    // An image holds final code and counts nothing: tier 1 for a block this
    // process already found hot (a decline retries as the uncounted tier 0
    // above), the uncounted tier 0 for the rest -- the IR costs ~100x a
    // stencil compile, and an image of a browser DLL holds ~500k blocks.
    if (image_emit_thread()) {
        if (!tier_hot(block.start_addr, code_hash)) m_tier_stencil = true;
        return;
    }
    if (m_queued_tier1 != nullptr || tier_hot(block.start_addr, code_hash)) return;
    m_tier_stencil = true;
    // Past the slot cap a block stays at tier 0 without a counter: paying
    // the IR on every first compile is the startup cost tiering removes.
    m_tier_counted = slots_available();
}

bool JitCompiler::tier_decision_pending(const BasicBlock& block) {
    if (block.byte_length == 0 || final_transfer(block) ||
        ir_tier_threshold_for(block) <= 1 ||
        !ir_gate_open(block)) {
        return false;
    }
    // The identity hash compile() keys tiering on, for contiguous bytes.
    const Byte* mapped = m_memory.host_ptr(block.start_addr, block.byte_length);
    if (mapped == nullptr) return false;
    const u64 hash = fnv1a64_bytes(mapped, block.byte_length);
    return !tier_hot(block.start_addr, hash) &&
           !tier_declined(block.start_addr, hash) && slots_available();
}

u32 JitCompiler::ir_key_policy() const noexcept {
    u32 policy = ir_policy();
    if (m_tier_active) policy |= kIrKeyTiered;
    if (m_tier_stencil) policy |= kIrKeyTier0;
    if (m_tier_stencil && !m_tier_counted) policy |= kIrKeyUncounted;
    return policy;
}

void JitCompiler::promote_compile_to_tier1(GuestAddr start, u64 code_hash) {
    m_tier_stencil = false;
    m_tier_counted = false;
    m_residency_counters = false;
    mark_tier_hot(start, code_hash);
    bump(g_stats.store_tier1);
}

bool JitCompiler::decline_tier1_compile(GuestAddr start, u64 code_hash,
                                        bool retry_possible) {
    if (!m_tier_active || m_tier_stencil || m_ir_emit_active ||
        m_residency_variant) {
        return false;
    }
    mark_tier_declined(start, code_hash);
    // The retry is tier 0 again; with the memo on it adopts the tier-0
    // translation this identity already has instead of emitting the same
    // stencils a second time.
    return retry_possible;
}

void JitCompiler::emit_tier_entry_counter(bool scratch_x16) {
    if (!m_tier_stencil || !m_tier_active) return;
    // An uncounted tier 0 is final code: its site would only be branched over
    // (a taken B and 11 dead words at the head of every entry). A clean
    // image's code keeps it, because a stored record always carries one.
    if (!m_tier_counted) {
        GuestImageIdentity image{};
        if (!m_memory.images().lookup_clean(m_block_start_addr, 1, image)) return;
    }
    // Unconditionally: materialize_dispatch_tail also notes the tail in the
    // translation-store record, which a restoring process publishes.
    if (materialize_dispatch_tail(kTierCounter) == nullptr) {
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true)) {
            std::fprintf(stderr,
                         "[vitreo] JIT IR tier: counter tail unavailable; "
                         "tier-0 blocks will not tier up\n");
        }
        return;
    }
    // Emitted even for an uncounted compile (bind_tier_counter branches over
    // it), so a stored record always carries the site.
    const usize at = m_code_buf.size();
    m_code_buf.resize(at + kTierSiteWords);
    write_tier_site(&m_code_buf[at], 0, tier_counter_site_word(),
                    scratch_x16 && tier_entry_scratch_enabled());
}

void JitCompiler::emit_tier_counter_tail_body() {
    using namespace arm64;
    constexpr u32 save = JIT_CTX_OFF_COLD_COUNTER_SAVE >> 3;
    TierSlot* const base = slot_region();
    if (base == nullptr) {
        emit(add_x_imm(30, 30, 4));
        emit(ret());
        return;
    }
    constexpr u32 count = JIT_CTX_OFF_TIER_REQUEST_COUNT >> 2;
    constexpr u32 full_bit = std::countr_zero(JIT_CTX_TIER_REQUEST_RING);
    const bool drain = tierup_drain_enabled();
    const bool diag = s_tier_diag;
    // X17 = addr, then X14 = [X17] + 1 stored back. Diagnostic only.
    const auto emit_addr = [&](u8 reg, u64 a) {
        emit(movz_x(reg, a & 0xFFFF, 0));
        emit(movk_x(reg, (a >> 16) & 0xFFFF, 16));
        emit(movk_x(reg, (a >> 32) & 0xFFFF, 32));
        emit(movk_x(reg, (a >> 48) & 0xFFFF, 48));
    };
    const auto emit_diag_bump = [&](u32 idx) {
        emit_addr(17, reinterpret_cast<u64>(&g_tier_diag[idx]));
        emit(ldr_x_uoff(14, 17, 0));
        emit(add_x_imm(14, 14, 1));
        emit(str_x_uoff(14, 17, 0));
    };
    // Reached when a site's counter goes negative: the threshold-th entry, or
    // the end of a full-ring retry window. The slot index joins this thread's
    // request ring, so one dispatcher entry services every block that crossed
    // in the same chain, and the counter waits kCounterQueued entries for that
    // service to decide (a queued block must not call here on every entry).
    // With the ring full the counter re-arms for tier_retry_entries()
    // instead. With VITREO_JIT_TIERUP_DRAIN, W22 is left one below the hop
    // budget so the next counted hop returns to the dispatcher and the ring
    // drains then, not up to kMaxLinkedHops hops later.
    // Flag-neutral throughout: a site sits where the predecessor's NZCV may
    // still be live.
    emit(str_x_uoff(16, REG_JIT_CTX, save));
    emit(str_x_uoff(17, REG_JIT_CTX, save + 1));
    emit(str_x_uoff(14, REG_JIT_CTX, save + 2));
    emit(ldr_w_uoff(16, 30, 0));  // the site's data word: the slot index
    emit(add_x_imm(30, 30, 4));
    if (diag) {
        emit_diag_bump(kDiagTierCalls);
        // First crossing of this slot since its last service: stamp it.
        emit_addr(17, reinterpret_cast<u64>(&base[0].reserved));
        emit(add_x_lsl(17, 17, 16, 5));
        emit(ldr_x_uoff(14, 17, 0));
        emit(cbnz_x(14, 3 * sizeof(u32)));
        emit(0xD53BE040u | 14u);  // MRS X14, CNTVCT_EL0
        emit(str_x_uoff(14, 17, 0));
    }
    if (drain) emit_force_hop_exit();
    emit(ldr_w_uoff(14, REG_JIT_CTX, count));
    const usize full_pos = m_code_buf.size();
    emit(0);  // TBNZ W14, #full_bit, .full
    emit(add_x_lsl(17, REG_JIT_CTX, 14, 3));
    emit(str_x_uoff(16, 17, JIT_CTX_OFF_TIER_REQUESTS >> 3));
    emit(add_w_imm(14, 14, 1));
    emit(str_w_uoff(14, REG_JIT_CTX, count));
    static_assert(kCounterQueued <= 0xFFFF);
    emit(movz_w(14, kCounterQueued));
    const usize over_pos = m_code_buf.size();
    emit(0);  // B .store
    const usize full = m_code_buf.size();
    if (diag) emit_diag_bump(kDiagTierFull);
    emit(movz_w(14, tier_retry_entries() - 1));
    const usize store = m_code_buf.size();
    m_code_buf[full_pos] = tbnz(14, full_bit, static_cast<i64>(full - full_pos) * 4);
    m_code_buf[over_pos] = b_imm(static_cast<i64>(store - over_pos) * 4);
    emit(ldr_x_uoff(17, REG_JIT_CTX, JIT_CTX_OFF_TIER_COUNTERS >> 3));
    emit(add_x_lsl(17, 17, 16, 2));
    emit(str_w_uoff(14, 17, 0));
    emit(ldr_x_uoff(14, REG_JIT_CTX, save + 2));
    emit(ldr_x_uoff(17, REG_JIT_CTX, save + 1));
    emit(ldr_x_uoff(16, REG_JIT_CTX, save));
    emit(ret());
}

void JitCompiler::emit_force_hop_exit() {
    // W22 low 12 bits set and bit 12 clear: the next counted hop's ADD sets
    // bit 12 (kHopCapTestWord) and that hop returns to the dispatcher. With
    // bit 12 set already, after 4096 iterations of an in-block loop, it does so
    // as it is. The count never goes down: a loop that comes here every
    // thousand iterations still has to use up its budget (bit 16), which is
    // what lets another thread suspend this one.
    //
    // A loop in its first iteration stays in it: the value it was entered with
    // moves along (JitContext::loop_entry_hops). Clobbers X14.
    constexpr u32 entry = JIT_CTX_OFF_LOOP_ENTRY_HOPS >> 2;
    emit(arm64::ldr_w_uoff(14, REG_JIT_CTX, entry));
    emit(arm64::sub_w(14, 14, REG_LOOP_CTR));
    emit(arm64::tbnz(REG_LOOP_CTR, 12, 8));
    emit(0x32000000u | (arm64::logical_imm("orr_w_imm", 0xFFFu, 32) << 10) |
         (u32{REG_LOOP_CTR} << 5) | REG_LOOP_CTR);  // ORR W22, W22, #0xFFF
    emit(arm64::cbnz_w(14, 8));
    emit(arm64::str_w_uoff(REG_LOOP_CTR, REG_JIT_CTX, entry));
}

bool JitCompiler::has_unbound_tier_site(const u32* w, usize n) noexcept {
    // bind_tier_counter's slot-0 form: B over the site, the tail word NOPed,
    // the BLR and the zero data word kept.
    if (w == nullptr || n < kTierSiteWords) return false;
    const u32 over = arm64::b_imm(kTierSiteWords * sizeof(u32));
    for (usize i = 0; i + kTierSiteWords <= n; ++i) {
        if (w[i] == over && w[i + 8] == arm64::nop() && w[i + 9] == kBlrX30 &&
            w[i + 10] == 0) {
            return true;
        }
    }
    return false;
}

void JitCompiler::bind_tier_counter(GuestAddr start, bool is_64bit) {
    const usize total = m_code_buf.size();
    if (total < kTierSiteWords) return;
    const u32 tail_word = tier_counter_site_word();
    bool any = false;
    for (usize i = 0; i + kTierSiteWords <= total; ++i) {
        if (is_tier_site(&m_code_buf[i], tail_word)) {
            any = true;
            break;
        }
    }
    if (!any) {
        if (m_tier_stencil && m_tier_active && !m_tier_counted) bump(g_stats.uncounted);
        return;
    }
    // A restored or shared emission may carry sites this compile must not
    // count, and an uncounted tier-0 compile has no slot: branch over them.
    u32 slot = 0;
    if (m_tier_stencil && m_tier_counted &&
        (m_jit_ctx.dispatch_tail[kTierCounter] != nullptr ||
         materialize_dispatch_tail(kTierCounter) != nullptr)) {
        slot = alloc_slot(start, m_emit_code_hash, is_64bit, m_bound_cold_run,
                          m_tier_threshold);
    }
    if (slot != 0 && m_jit_ctx.tier_counters == nullptr) {
        m_jit_ctx.tier_counters = tier_counter_base();
    }
    for (usize i = 0; i + kTierSiteWords <= total; ++i) {
        u32* w = &m_code_buf[i];
        if (!is_tier_site(w, tail_word)) continue;
        if (slot != 0) {
            write_tier_site(w, slot, tail_word,
                            scratch_tier_site(w) && tier_entry_scratch_enabled());
        } else {
            w[0] = arm64::b_imm(kTierSiteWords * sizeof(u32));
            w[8] = arm64::nop();
        }
        i += kTierSiteWords - 1;
    }
    if (slot != 0) {
        bump(g_stats.tier0_compiles);
    } else if (m_tier_stencil) {
        bump(g_stats.uncounted);
    }
}

bool JitCompiler::service_tier_request(u64 request) {
    const TierSlot* s = slot_from_request(request);
    if (s == nullptr) return false;
    bump(g_stats.requests);
    if (s_tier_diag) {
        auto* stamp = const_cast<u64*>(&s->reserved);
        const u64 at = __atomic_exchange_n(stamp, u64{0}, __ATOMIC_RELAXED);
        if (at != 0) {
            const u64 age = counter_ticks() - at;
            tier_diag_add(kDiagAgeN);
            tier_diag_add(kDiagAgeSum, age);
            u64 max = tier_diag_value(kDiagAgeMax);
            while (age > max && !__atomic_compare_exchange_n(
                       &g_tier_diag[kDiagAgeMax], &max, age, true,
                       __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            }
        }
    }
    if (s->start == 0) return true;
    const GuestAddr start = s->start;
    const u64 code_hash = s->code_hash;
    u32* const counter = &g_counters.load(std::memory_order_relaxed)[request];
    if (tier_declined(start, code_hash)) {
        // Its tier-1 compile found the IR declines, so tier 0 is final -- but
        // not this tier-0 translation, whose every entry still loads and
        // stores the slot's counter. Parking it left that read-modify-write
        // on every entry forever, and the slot is shared by every thread
        // running the block: four threads decoding with the same hot loop
        // spent ~3x the CPU of one (an LZMA range decoder, tools/stress). A
        // declined identity compiles to an uncounted tier 0 (kIrKeyUncounted),
        // so withdraw this thread's counted translation and leave the counter
        // at zero, which makes every other thread still running it ask on its
        // next entry and swap too. A translation this thread could not
        // withdraw is parked as before. The withdrawal is once per thread
        // like a tier-up's, but counted apart from it: the same thread
        // usually withdrew this identity once already, to tier it up.
        constexpr u64 kDeclineSwap = 0xD1EC11AE5A7E0001ull;
        const bool withdrew = withdraw_block(start, code_hash ^ kDeclineSwap);
        if (withdrew) bump(g_stats.withdrawals);
        __atomic_store_n(counter, withdrew ? 0u : kCounterParked,
                         __ATOMIC_RELAXED);
        if (!withdrew) bump(g_stats.parked);
        return true;
    }
    // The same hot ratio the residency request uses (1/8 of the block's
    // entries), so the one tier-1 compile is also the residency variant.
    const u64 hot = cold_residency_enabled() && s->cold_run != 0
        ? cold_run_hot_mask(s->cold_run, s->threshold) : 0;
    if (!tier_hot(start, code_hash)) {
        // Written before the question: the helper's zero must come last.
        __atomic_store_n(counter, Tier1Queue::kWaitEntries, __ATOMIC_RELAXED);
        const QueuedTier1 job{start, code_hash, hot, s->is_64bit != 0};
        if (Tier1Queue::ask(m_memory, job, static_cast<u32>(request)) ==
            Tier1Queue::Answer::Wait) {
            // This thread goes on with the tier-0 code. Should it ask again,
            // the pieces' counts are of that many more entries: measured
            // against the first ones alone, any piece would seem hot.
            (void)__atomic_fetch_add(const_cast<u32*>(&s->threshold),
                                     Tier1Queue::kWaitEntries, __ATOMIC_RELAXED);
            return true;
        }
        if (hot != 0) note_residency_profile(start, code_hash, hot);
        mark_tier_hot(start, code_hash);
    }
    // Withdrawal is per thread: the counter goes to zero, and another thread
    // still running this translation asks on its next entry. A thread that
    // has moved on and got here through a link another thread made points its
    // own links at its current translation, and leaves the others some
    // entries' time to ask.
    const bool withdrew = withdraw_counted_tier0(start, code_hash, static_cast<u32>(request));
    if (withdrew) bump(g_stats.withdrawals);
    __atomic_store_n(counter, withdrew ? 0u : s->threshold - 1, __ATOMIC_RELAXED);
    if (withdrew) note_promotion_for_relayout();
    return true;
}

bool JitCompiler::compile_queued_tier1(const BasicBlock& block, const QueuedTier1& job) {
    const u64 generation = m_memory.executable_generation();
    m_queued_tier1 = &job;
    CompiledBlock* const compiled = compile(block, job.code_hash);
    m_queued_tier1 = nullptr;
    if (compiled != nullptr) {
        // The parts a trace took from other blocks are filed by now. A writer
        // without a JIT leaves the unlinking to the threads that hear of the
        // write, and all of them may have done it before that: do it for them.
        // A guest thread's next synchronize_executable_writes does the same.
        for (const auto& event : m_memory.collect_executable_writes_after(generation)) {
            if (event.writer_purged) continue;
            if (event.addr == 0 && event.size == 0) {
                (void)reset_links_for_lost_writes(event.unpurged_generation);
            } else {
                unlink_direct_links_overlapping(event.addr, event.size, /*writer=*/false);
            }
        }
        // The memo has the code and its links. Nothing dispatches from here.
        m_direct_links.erase(block.start_addr);
        BasicBlock unused = block;
        publish_adopted_block(unused, *compiled);
    } else if (m_compile_deferred || m_compile_source_changed) {
        return false;
    }
    // Also when there is no code: the thread that asked then finds out for
    // itself, as it does without a helper. The profile comes first, so that a
    // compile that finds the identity hot has the key of this one.
    if (job.hot_mask != 0) note_residency_profile(job.start, job.code_hash, job.hot_mask);
    mark_tier_hot(job.start, job.code_hash);
    return true;
}

std::atomic<u32> JitCompiler::s_relayout_epoch{0};

namespace {
u32 env_relayout() noexcept {
    static const u32 n = [] {
        const char* e = switches::core_jit::jit_tier_relayout.c_str();
        if (e == nullptr || *e == '\0') return 0u;
        const long v = std::strtol(e, nullptr, 10);
        return v > 0 && v < (1L << 24) ? static_cast<u32>(v) : 0u;
    }();
    return n;
}
struct RelayoutCollect {
    std::vector<GuestAddr> addrs;
};
void relayout_collect(u64 guest_addr, u64, u32, u32, void* ctx) {
    static_cast<RelayoutCollect*>(ctx)->addrs.push_back(guest_addr);
}
}  // namespace

void JitCompiler::note_promotion_for_relayout() {
    const u32 n = env_relayout();
    if (n == 0 || m_relayout_done >= 4) return;
    if (m_relayout_next == 0) m_relayout_next = n;
    if (++m_relayout_promos < m_relayout_next) return;
    m_relayout_next = m_relayout_next * 2;
    ++m_relayout_done;
    m_relayout_pending = true;
}

void JitCompiler::tier_relayout() {
    m_relayout_pending = false;
    if (m_block_cache == nullptr) return;
    RelayoutCollect c;
    m_block_cache->for_each_compiled(&relayout_collect, &c);
    s_relayout_epoch.fetch_add(1, std::memory_order_relaxed);
    u64 withdrawn = 0;
    for (GuestAddr a : c.addrs) {
        BasicBlock* b = m_block_cache->lookup(a);
        if (b == nullptr || b->compiled_code == nullptr || b->byte_length == 0) continue;
        const Byte* mapped = m_memory.host_ptr(b->start_addr, b->byte_length);
        if (mapped == nullptr) continue;
        const u64 hash = fnv1a64_bytes(mapped, b->byte_length);
        if (!tier_hot(b->start_addr, hash) && !tier_declined(b->start_addr, hash)) continue;
        if (withdraw_block_now(b->start_addr)) ++withdrawn;
    }
    if (s_tier_diag || switches::core_jit::jit_ir_tier_stats.enabled()) {
        std::fprintf(stderr, "[jit] tier-relayout #%u epoch=%u blocks=%zu withdrawn=%llu promos=%u\n",
                     m_relayout_done, relayout_epoch(), c.addrs.size(),
                     static_cast<unsigned long long>(withdrawn), m_relayout_promos);
    }
}

void JitCompiler::note_tier1_compile() noexcept {
    if (m_tier_active && !m_tier_stencil) bump(g_stats.tier1_compiles);
}

}  // namespace vitreo::cpu::jit
