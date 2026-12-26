// SPDX-License-Identifier: LGPL-2.1-only
/// @file d3d11_indirect_check.cpp
/// @brief DIAGNOSTIC: validate one frame's GPU-written indirect draw arguments.
///
/// A GPU-driven renderer issues DrawIndexedInstancedIndirect /
/// DrawInstancedIndirect whose counts, start index, base vertex and start
/// instance a compute pass wrote. Nothing on the host sees them, so a wrong
/// value (a miscompiled culling shader) shows only as geometry drawn from the
/// wrong range. Touching /tmp/vitreo-indirect-check (or
/// /tmp/vitreo-indirect-check.<pid>) arms one capture: from the next Present
/// every guest indirect draw records its argument buffer and offset and the
/// IA state it was issued with, and every dispatch records which compute
/// shader it bound each UAV buffer to. At the Present after that the GPU is
/// drained, the argument and index buffers are read back, and each draw is
/// checked against D3D11.3's input-assembler rules: the index range inside
/// the bound index buffer, base vertex + every fetched index inside each
/// per-vertex buffer, the instance range inside each per-instance buffer.
/// The report (summary, every failing draw with the compute shaders that
/// wrote its argument buffer) goes to $HOME/.vitreo/indirect-check/<pid>/,
/// with the DXBC of those compute shaders and of the failing draws' vertex
/// shaders. App-agnostic: it reads resources, it never interprets them.

#include "winapi/graphics/d3d11/d3d11.hpp"
#include "winapi/graphics/d3d11/d3d11_internal.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace vitreo::winapi::inline d3d11 {

namespace {

struct IndirectRecord {
    GuestAddr context{0};
    GuestAddr args{0};
    u32 offset{0};
    bool indexed{false};
    GuestAddr index_buffer{0};
    u32 index_format{0};
    u32 index_offset{0};
    GuestAddr input_layout{0};
    GuestAddr vertex_shader{0};
    std::array<GuestAddr, d3d11::VERTEX_BUFFER_SLOTS> vertex_buffers{};
    std::array<u32, d3d11::VERTEX_BUFFER_SLOTS> strides{};
    std::array<u32, d3d11::VERTEX_BUFFER_SLOTS> offsets{};
};

/// 0 idle, 1 collecting until the next Present.
std::atomic<int> g_phase{0};
std::mutex g_mutex;
std::vector<IndirectRecord> g_records;
std::map<GuestAddr, std::set<GuestAddr>> g_uav_writers;
u64 g_dispatches = 0;

constexpr usize kMaxReadback = usize{1} << 30;  // per buffer
constexpr u32 kMaxIndicesScanned = 4u << 20;     // per draw

[[nodiscard]] bool marker_present() {
    struct stat st {};
    const std::string own =
        "/tmp/vitreo-indirect-check." + std::to_string(::getpid());
    if (::stat(own.c_str(), &st) == 0) {
        ::unlink(own.c_str());
        return true;
    }
    if (::stat("/tmp/vitreo-indirect-check", &st) == 0) {
        ::unlink("/tmp/vitreo-indirect-check");
        return true;
    }
    return false;
}

}  // namespace

bool indirect_check_collecting() noexcept {
    return g_phase.load(std::memory_order_relaxed) == 1;
}

void D3D11Manager::indirect_check_note_draw(GuestAddr context,
                                            const ContextState& state,
                                            bool indexed, GuestAddr args,
                                            u32 offset) {
    IndirectRecord r;
    r.context = context;
    r.args = args;
    r.offset = offset;
    r.indexed = indexed;
    r.index_buffer = state.index_buffer;
    r.index_format = state.index_buffer_format;
    r.index_offset = state.index_buffer_offset;
    r.input_layout = state.input_layout;
    r.vertex_shader = state.vertex_shader;
    for (usize i = 0; i < r.vertex_buffers.size(); ++i) {
        r.vertex_buffers[i] = state.vertex_buffers[i];
    }
    r.strides = state.vertex_buffer_strides;
    r.offsets = state.vertex_buffer_offsets;
    const std::lock_guard<std::mutex> lock(g_mutex);
    if (g_records.size() < (1u << 20)) g_records.push_back(r);
}

void D3D11Manager::indirect_check_note_dispatch(const ContextState& state) {
    const std::lock_guard<std::mutex> lock(g_mutex);
    ++g_dispatches;
    for (const GuestAddr view_address : state.compute_unordered_access_views) {
        if (view_address == 0) continue;
        const auto view = m_unordered_access_views.find_live(view_address);
        if (view == nullptr || view->buffer == 0) continue;
        g_uav_writers[view->buffer].insert(state.compute_shader);
    }
}

void D3D11Manager::indirect_check_on_present() {
    const int phase = g_phase.load(std::memory_order_relaxed);
    if (phase == 0) {
        static unsigned presents = 0;
        if (++presents % 10 != 0) return;
        if (!marker_present()) return;
        const std::lock_guard<std::mutex> lock(g_mutex);
        g_records.clear();
        g_uav_writers.clear();
        g_dispatches = 0;
        g_phase.store(1, std::memory_order_relaxed);
        std::fprintf(stderr, "[indirect-check] armed: collecting one frame\n");
        return;
    }
    g_phase.store(0, std::memory_order_relaxed);
    std::vector<IndirectRecord> records;
    std::map<GuestAddr, std::set<GuestAddr>> writers;
    u64 dispatches = 0;
    {
        const std::lock_guard<std::mutex> lock(g_mutex);
        records.swap(g_records);
        writers.swap(g_uav_writers);
        dispatches = g_dispatches;
    }

    const char* home = std::getenv("HOME");
    const std::string root = std::string(home ? home : "/tmp") + "/.vitreo";
    ::mkdir(root.c_str(), 0755);
    ::mkdir((root + "/indirect-check").c_str(), 0755);
    const std::string dir =
        root + "/indirect-check/" + std::to_string(::getpid());
    ::mkdir(dir.c_str(), 0755);
    std::FILE* out = std::fopen((dir + "/report.txt").c_str(), "w");
    if (out == nullptr) return;

    // Drain the GPU: the frame's culling and draws have run, so the argument
    // buffers hold what the recorded draws consumed.
    (void)m_backend.wait_idle();
    std::map<GuestAddr, std::vector<u8>> contents;
    const auto read_buffer = [&](GuestAddr address) -> const std::vector<u8>* {
        if (address == 0) return nullptr;
        const auto found = contents.find(address);
        if (found != contents.end()) return &found->second;
        auto& bytes = contents[address];
        const auto buffer = m_buffers.find_live(address);
        if (buffer == nullptr || !buffer->backend) return nullptr;
        const usize width = buffer->desc.byte_width;
        if (width == 0 || width > kMaxReadback) return nullptr;
        ::vitreo::graphics::BackendBufferDesc desc{};
        desc.byte_width = width;
        auto temp = m_backend.create_buffer(desc, nullptr);
        if (!temp || !temp->valid() ||
            !m_backend.copy_buffer_region(temp.get(), 0, buffer->backend.get(),
                                          0, width) ||
            !m_backend.wait_idle()) {
            return nullptr;
        }
        bytes.resize(width);
        if (!temp->read(0, bytes.data(), width)) {
            bytes.clear();
            return nullptr;
        }
        return &bytes;
    };
    const auto width_of = [&](GuestAddr address) -> u64 {
        const auto buffer = m_buffers.find_live(address);
        return buffer != nullptr ? buffer->desc.byte_width : 0u;
    };

    std::map<std::string, u64> reasons;
    std::map<GuestAddr, u64> per_args;
    u64 bad = 0, zero = 0, unreadable = 0;
    std::set<GuestAddr> bad_vs, bad_args;
    std::string detail;
    for (const IndirectRecord& r : records) {
        ++per_args[r.args];
        const std::vector<u8>* args = read_buffer(r.args);
        const u32 words = r.indexed ? 5u : 4u;
        if (args == nullptr ||
            static_cast<u64>(r.offset) + words * 4u > args->size()) {
            ++unreadable;
            continue;
        }
        u32 a[5]{};
        std::memcpy(a, args->data() + r.offset, words * 4u);
        const u32 count = a[0];
        const u32 instances = a[1];
        const u32 start = a[2];
        const i32 base_vertex = r.indexed ? static_cast<i32>(a[3]) : 0;
        const u32 start_instance = r.indexed ? a[4] : a[3];
        if (count == 0 || instances == 0) {
            ++zero;
            continue;
        }
        std::vector<std::string> why;
        i64 min_vertex = 0, max_vertex = -1;
        if (r.indexed) {
            const u32 isz = r.index_format == 42u ? 4u : 2u;  // R32_UINT : R16_UINT
            const u64 ib_width = width_of(r.index_buffer);
            const u64 avail = ib_width > r.index_offset
                                  ? (ib_width - r.index_offset) / isz
                                  : 0u;
            if (r.index_buffer == 0) why.push_back("no index buffer");
            if (static_cast<u64>(start) + count > avail) {
                why.push_back("index range past index buffer");
            } else if (const auto* ib = read_buffer(r.index_buffer)) {
                const u32 scan = std::min(count, kMaxIndicesScanned);
                const u8* base = ib->data() + r.index_offset +
                                 static_cast<u64>(start) * isz;
                u32 lo = ~0u, hi = 0;
                for (u32 i = 0; i < scan; ++i) {
                    u32 v = 0;
                    std::memcpy(&v, base + static_cast<u64>(i) * isz, isz);
                    if ((isz == 2 && v == 0xFFFFu) || v == 0xFFFFFFFFu) continue;
                    lo = std::min(lo, v);
                    hi = std::max(hi, v);
                }
                if (lo <= hi) {
                    min_vertex = static_cast<i64>(lo) + base_vertex;
                    max_vertex = static_cast<i64>(hi) + base_vertex;
                }
                if (min_vertex < 0) why.push_back("base vertex + index < 0");
            }
        } else {
            min_vertex = start;
            max_vertex = static_cast<i64>(start) + count - 1;
        }
        if (const auto layout = m_input_layouts.find_live(r.input_layout)) {
            std::set<u32> checked;
            for (const auto& e : layout->elements) {
                const u32 slot = e.input_slot;
                if (slot >= r.vertex_buffers.size() || !checked.insert(slot).second) {
                    continue;
                }
                const u64 width = width_of(r.vertex_buffers[slot]);
                const u32 stride = r.strides[slot];
                if (r.vertex_buffers[slot] == 0 || stride == 0) continue;
                const u64 elements =
                    width > r.offsets[slot] ? (width - r.offsets[slot]) / stride : 0u;
                char text[160];
                if (e.input_slot_class == 0) {
                    if (max_vertex >= 0 &&
                        static_cast<u64>(max_vertex) >= elements) {
                        std::snprintf(text, sizeof(text),
                                      "vertex %lld past slot %u (%llu elements)",
                                      static_cast<long long>(max_vertex), slot,
                                      static_cast<unsigned long long>(elements));
                        why.push_back(text);
                    }
                } else if (e.instance_data_step_rate != 0) {
                    const u64 need = static_cast<u64>(start_instance) +
                        (instances + e.instance_data_step_rate - 1) /
                            e.instance_data_step_rate;
                    if (need > elements) {
                        std::snprintf(text, sizeof(text),
                                      "instances up to %llu past slot %u (%llu elements)",
                                      static_cast<unsigned long long>(need), slot,
                                      static_cast<unsigned long long>(elements));
                        why.push_back(text);
                    }
                }
            }
        }
        if (why.empty()) continue;
        ++bad;
        bad_vs.insert(r.vertex_shader);
        bad_args.insert(r.args);
        for (const auto& w : why) ++reasons[w.substr(0, w.find_first_of("0123456789"))];
        if (bad <= 300) {
            char line[512];
            std::snprintf(line, sizeof(line),
                          "BAD ctx=0x%llx args=0x%llx+%u %s count=%u inst=%u "
                          "start=%u base=%d sinst=%u ib=0x%llx fmt=%u off=%u "
                          "(%llu B) verts=[%lld,%lld] vs=0x%llx layout=0x%llx:",
                          static_cast<unsigned long long>(r.context),
                          static_cast<unsigned long long>(r.args), r.offset,
                          r.indexed ? "indexed" : "plain", count, instances,
                          start, base_vertex, start_instance,
                          static_cast<unsigned long long>(r.index_buffer),
                          r.index_format, r.index_offset,
                          static_cast<unsigned long long>(width_of(r.index_buffer)),
                          static_cast<long long>(min_vertex),
                          static_cast<long long>(max_vertex),
                          static_cast<unsigned long long>(r.vertex_shader),
                          static_cast<unsigned long long>(r.input_layout));
            detail += line;
            for (const auto& w : why) detail += " [" + w + "]";
            detail += "\n";
        }
    }

    std::fprintf(out,
                 "indirect draws=%zu dispatches=%llu bad=%llu zero-count=%llu "
                 "unreadable=%llu distinct-args-buffers=%zu\n",
                 records.size(), static_cast<unsigned long long>(dispatches),
                 static_cast<unsigned long long>(bad),
                 static_cast<unsigned long long>(zero),
                 static_cast<unsigned long long>(unreadable), per_args.size());
    for (const auto& [reason, n] : reasons) {
        std::fprintf(out, "  reason %-40s %llu\n", reason.c_str(),
                     static_cast<unsigned long long>(n));
    }
    std::fprintf(out, "argument buffers (draws, compute writers):\n");
    for (const auto& [args, n] : per_args) {
        std::fprintf(out, "  0x%llx draws=%llu %s writers:",
                     static_cast<unsigned long long>(args),
                     static_cast<unsigned long long>(n),
                     bad_args.count(args) ? "HAS-BAD" : "ok");
        const auto w = writers.find(args);
        if (w != writers.end()) {
            for (const GuestAddr cs : w->second) {
                std::fprintf(out, " cs=0x%llx", static_cast<unsigned long long>(cs));
                if (bad_args.count(args)) {
                    if (const auto shader = m_compute_shaders.find_live(cs)) {
                        char name[96];
                        std::snprintf(name, sizeof(name), "/cs_%llx.dxbc",
                                      static_cast<unsigned long long>(cs));
                        if (std::FILE* f = std::fopen((dir + name).c_str(), "wb")) {
                            std::fwrite(shader->bytecode.data(), 1,
                                        shader->bytecode.size(), f);
                            std::fclose(f);
                        }
                    }
                }
            }
        }
        std::fprintf(out, "\n");
    }
    for (const GuestAddr vs : bad_vs) {
        if (const auto shader = m_vertex_shaders.find_live(vs)) {
            char name[96];
            std::snprintf(name, sizeof(name), "/vs_%llx.dxbc",
                          static_cast<unsigned long long>(vs));
            if (std::FILE* f = std::fopen((dir + name).c_str(), "wb")) {
                std::fwrite(shader->bytecode.data(), 1, shader->bytecode.size(), f);
                std::fclose(f);
            }
        }
    }
    std::fputs(detail.c_str(), out);
    std::fclose(out);
    std::fprintf(stderr,
                 "[indirect-check] %zu indirect draws, %llu bad, report %s/report.txt\n",
                 records.size(), static_cast<unsigned long long>(bad), dir.c_str());
}

}  // namespace vitreo::winapi::d3d11
