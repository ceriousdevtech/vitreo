#import <Metal/Metal.h>

#include "graphics/metal/graphics_metal_switches.hpp"
#include "graphics/metal/metal_gpu_profile.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace vitreo::graphics::gpu_profile {

namespace {

using Clock = std::chrono::steady_clock;

enum class Kind : u8 { Render, Compute, Blit };
enum class Sampling : u8 { Stage = 1, Draw = 2, Dispatch = 4 };

constexpr u8 sampling_bit(Sampling sampling) noexcept {
    return static_cast<u8>(sampling);
}

/// The aggregate profiler bounds pipeline tags unless collecting a census.
constexpr usize kMaxPipelinesPerPass = 32;
constexpr usize kNoPipeline = ~usize{0};
constexpr usize kNoPass = ~usize{0};

struct PipelineUse {
    std::string label;
    u64 work{0};
    u64 input_elements{0};
    u64 draws_without_element_count{0};
};

struct Pass {
    Kind kind{Kind::Render};
    Sampling sampling{Sampling::Stage};
    ComputeDispatch dispatch{ComputeDispatch::Ordered};
    /// Stage-sampled render passes use 4 (vertex and fragment start/end).
    /// Every other span uses 2.
    u32 first_sample{0};
    std::string attachments;  // render: size, formats, load/store actions
    u64 work{0};
    std::vector<PipelineUse> pipelines;
    usize current{kNoPipeline};
    usize first_drawn{kNoPipeline};
    u64 trace_id{0};
    u64 per_corner{0};
    u64 cull_vertices{0};
    u64 unattributed{0};
    bool per_corner_bound{false};
};

}  // namespace

struct Recording {
    void* samples{nullptr};  // id<MTLCounterSampleBuffer>, held by the pool
    u32 first{0};            // this recording's part of it starts here
    u8 sampling_points{0};
    bool draw_open{false};
    bool render_open{false};
    usize stage_work_pass{kNoPass};  // sampled open compute or blit encoder
    u32 capacity{0};
    u32 used{0};
    u32 unsampled{0};
    std::vector<Pass> passes;
    ~Recording();
};

namespace {

struct Agg {
    Kind kind{Kind::Render};
    u64 count{0};
    u64 invalid{0};
    u64 work{0};
    u64 ticks{0};
    u64 vertex_ticks{0};
    u64 fragment_ticks{0};
    std::unordered_map<std::string, u64> pipeline_work;
};

/// Time no sampled encoder of a command buffer ran before the next one began.
struct GapAgg {
    u64 count{0};
    u64 ticks{0};
};

/// One sampled stage: a render pass's vertex or fragment stage, or a whole
/// compute or blit encoder.
struct StageSpan {
    u64 start;
    u64 end;
    const std::string* pass;  // a key of State::table
    const char* stage;
};

/// Most stages one report looks at; a longer window counts its first ones.
constexpr usize kMaxStageSpans = usize{1} << 18;

struct State {
    std::mutex mutex;
    bool initialized{false};
    bool usable{false};
    u8 sampling_points{0};
    void* device{nullptr};       // id<MTLDevice>, retained
    void* counter_set{nullptr};  // id<MTLCounterSet>, retained
    u32 samples_per_buffer{0};   // of one command buffer: a part of a sample buffer
    /// Free parts: a retained id<MTLCounterSampleBuffer> (never released) and
    /// the part's first sample. A device gives a process a few dozen sample
    /// buffers, fewer than the command buffers a busy GPU has waiting.
    std::vector<std::pair<void*, u32>> pool;
    bool refused{false};

    std::unordered_map<std::string, Agg> table;
    /// By the pass that ended the gap, and by the kinds on its two sides.
    std::unordered_map<std::string, GapAgg> gaps;
    std::unordered_map<std::string, GapAgg> gap_kinds;
    u64 span_ticks{0};  // first encoder start to last encoder end, summed
    std::vector<StageSpan> stages;
    double cb_gpu_seconds{0.0};
    u64 cb_count{0};
    u64 unsampled{0};
    Clock::time_point window_start{};
    u64 window_gpu_ts{0};
};

State& state() {
    static State* s = new State();
    return *s;
}

/// Command buffers that share one sample buffer.
constexpr u32 kPartsPerSampleBuffer = 4;

void add_parts(State& s, id<MTLCounterSampleBuffer> buffer) {
    void* held = (__bridge_retained void*)buffer;
    for (u32 i = kPartsPerSampleBuffer; i-- > 0;) {
        s.pool.emplace_back(held, i * s.samples_per_buffer);
    }
}

double report_seconds() {
    static const double seconds = [] {
        const char* text = switches::graphics_metal::gpu_profile_seconds.c_str();
        const double v = text != nullptr ? std::atof(text) : 5.0;
        return v >= 0.5 ? v : 5.0;
    }();
    return seconds;
}

u64 gpu_timestamp(id<MTLDevice> device) {
    MTLTimestamp cpu = 0;
    MTLTimestamp gpu = 0;
    [device sampleTimestamps:&cpu gpuTimestamp:&gpu];
    return gpu;
}

/// One-time setup under the state mutex: the timestamp counter set and a
/// sample-buffer size the device accepts. Leaves `usable` false (and says
/// why, once) when no supported sampling point is available.
void initialize_locked(State& s, id<MTLDevice> device) {
    if (s.initialized) return;
    s.initialized = true;
    if ([device supportsCounterSampling:MTLCounterSamplingPointAtStageBoundary]) {
        s.sampling_points = sampling_bit(Sampling::Stage);
    } else {
        if ([device supportsCounterSampling:MTLCounterSamplingPointAtDrawBoundary])
            s.sampling_points |= sampling_bit(Sampling::Draw);
        if ([device supportsCounterSampling:MTLCounterSamplingPointAtDispatchBoundary])
            s.sampling_points |= sampling_bit(Sampling::Dispatch);
    }
    if (!s.sampling_points) {
        std::fprintf(stderr, "[gpu-profile] %s cannot sample counters at stage, "
                             "draw or dispatch boundaries; profiling is off\n",
                     device.name.UTF8String);
        return;
    }
    id<MTLCounterSet> timestamps = nil;
    for (id<MTLCounterSet> set in device.counterSets) {
        if ([set.name isEqualToString:MTLCommonCounterSetTimestamp]) {
            timestamps = set;
            break;
        }
    }
    if (timestamps == nil) {
        std::fprintf(stderr, "[gpu-profile] %s has no timestamp counter set; "
                             "profiling is off\n",
                     device.name.UTF8String);
        return;
    }
    for (u32 count : {4096u, 1024u, 256u}) {
        MTLCounterSampleBufferDescriptor* desc =
            [[MTLCounterSampleBufferDescriptor alloc] init];
        desc.counterSet = timestamps;
        desc.storageMode = MTLStorageModeShared;
        desc.sampleCount = count;
        NSError* error = nil;
        id<MTLCounterSampleBuffer> probe =
            [device newCounterSampleBufferWithDescriptor:desc error:&error];
        if (probe != nil) {
            s.samples_per_buffer = count / kPartsPerSampleBuffer;
            add_parts(s, probe);
            break;
        }
        std::fprintf(stderr, "[gpu-profile] %u-sample buffer refused: %s\n",
                     count,
                     error != nil ? error.localizedDescription.UTF8String : "?");
    }
    if (s.samples_per_buffer == 0) return;
    s.device = (__bridge_retained void*)device;
    s.counter_set = (__bridge_retained void*)timestamps;
    s.window_start = Clock::now();
    s.window_gpu_ts = gpu_timestamp(device);
    s.usable = true;
    const bool draw = (s.sampling_points & sampling_bit(Sampling::Draw)) != 0;
    const bool dispatch =
        (s.sampling_points & sampling_bit(Sampling::Dispatch)) != 0;
    const char* sampling = draw && dispatch ? "draw/dispatch-boundary (render and ordered compute)"
        : draw ? "draw-boundary (render only)"
        : dispatch ? "dispatch-boundary (ordered compute only)" : "stage-boundary";
    std::fprintf(stderr,
                 "[gpu-profile] on: %s, %s timestamps, %u samples "
                 "per command buffer, report every %.1f s\n",
                 device.name.UTF8String, sampling,
                 s.samples_per_buffer,
                 report_seconds());
    if (dispatch && switches::graphics_metal::gpu_profile_dispatch.enabled()) {
        std::fprintf(stderr, "[gpu-profile] regular direct and indirect dispatch samples enabled\n");
    }
}

/// Room for @p samples more samples in @p recording, allocating it (and its
/// sample buffer) on first use. Returns the first index, or -1.
long reserve(RecordingPtr& recording, void* queue, u32 samples,
             Sampling sampling = Sampling::Stage) {
    State& s = state();
    if (!recording) {
        id<MTLDevice> device = ((__bridge id<MTLCommandQueue>)queue).device;
        std::pair<void*, u32> part{nullptr, 0};
        u32 capacity = 0;
        {
            std::lock_guard<std::mutex> lock(s.mutex);
            initialize_locked(s, device);
            if (!s.usable || !(s.sampling_points & sampling_bit(sampling))) return -1;
            capacity = s.samples_per_buffer;
            if (s.pool.empty()) {
                MTLCounterSampleBufferDescriptor* desc =
                    [[MTLCounterSampleBufferDescriptor alloc] init];
                desc.counterSet = (__bridge id<MTLCounterSet>)s.counter_set;
                desc.storageMode = MTLStorageModeShared;
                desc.sampleCount = capacity * kPartsPerSampleBuffer;
                NSError* error = nil;
                id<MTLCounterSampleBuffer> made =
                    [device newCounterSampleBufferWithDescriptor:desc error:&error];
                if (made == nil) {
                    ++s.unsampled;
                    if (!s.refused) {
                        s.refused = true;
                        std::fprintf(stderr, "[gpu-profile] no more sample buffers (%s): "
                                             "some passes are not measured\n",
                                     error != nil ? error.localizedDescription.UTF8String : "?");
                    }
                    return -1;
                }
                add_parts(s, made);
            }
            part = s.pool.back();
            s.pool.pop_back();
        }
        recording.reset(new Recording());
        recording->samples = part.first;
        recording->first = part.second;
        recording->sampling_points = s.sampling_points;
        recording->capacity = capacity;
    }
    if (!(recording->sampling_points & sampling_bit(sampling))) return -1;
    if (recording->used + samples > recording->capacity) {
        ++recording->unsampled;
        return -1;
    }
    const u32 first = recording->first + recording->used;
    recording->used += samples;
    return static_cast<long>(first);
}

char load_char(MTLLoadAction action) {
    switch (action) {
    case MTLLoadActionDontCare: return 'D';
    case MTLLoadActionLoad: return 'L';
    case MTLLoadActionClear: return 'C';
    }
    return '?';
}

char store_char(MTLStoreAction action) {
    switch (action) {
    case MTLStoreActionDontCare: return 'D';
    case MTLStoreActionStore: return 'S';
    case MTLStoreActionMultisampleResolve: return 'R';
    case MTLStoreActionStoreAndMultisampleResolve: return 'B';
    case MTLStoreActionUnknown: return 'U';
    case MTLStoreActionCustomSampleDepthStore: return 'X';
    }
    return '?';
}

/// "1920x1080 c0:115/LS c1:25/CS d:252/CD": size, then each attachment's
/// MTLPixelFormat value and load/store action letters (Load Clear DontCare;
/// Store DontCare Resolve, B = store and resolve). Formats stay numeric: the
/// enum in MTLPixelFormat.h is the table to read them against.
std::string describe_attachments(MTLRenderPassDescriptor* desc) {
    std::string out;
    char part[64];
    id<MTLTexture> sized = nil;
    for (NSUInteger i = 0; i < 8 && sized == nil; ++i) {
        sized = desc.colorAttachments[i].texture;
    }
    if (sized == nil) sized = desc.depthAttachment.texture;
    if (sized == nil) sized = desc.stencilAttachment.texture;
    if (sized != nil) {
        std::snprintf(part, sizeof(part), "%lux%lu",
                      static_cast<unsigned long>(sized.width),
                      static_cast<unsigned long>(sized.height));
        out += part;
        if (sized.sampleCount > 1) {
            std::snprintf(part, sizeof(part), " msaa%lu",
                          static_cast<unsigned long>(sized.sampleCount));
            out += part;
        }
    } else {
        std::snprintf(part, sizeof(part), "%lux%lu no-attachment",
                      static_cast<unsigned long>(desc.renderTargetWidth),
                      static_cast<unsigned long>(desc.renderTargetHeight));
        out += part;
    }
    for (NSUInteger i = 0; i < 8; ++i) {
        MTLRenderPassColorAttachmentDescriptor* a = desc.colorAttachments[i];
        if (a.texture == nil) continue;
        std::snprintf(part, sizeof(part), " c%lu:%lu/%c%c",
                      static_cast<unsigned long>(i),
                      static_cast<unsigned long>(a.texture.pixelFormat),
                      load_char(a.loadAction), store_char(a.storeAction));
        out += part;
    }
    if (desc.depthAttachment.texture != nil) {
        std::snprintf(part, sizeof(part), " d:%lu/%c%c",
                      static_cast<unsigned long>(
                          desc.depthAttachment.texture.pixelFormat),
                      load_char(desc.depthAttachment.loadAction),
                      store_char(desc.depthAttachment.storeAction));
        out += part;
    }
    if (desc.stencilAttachment.texture != nil) {
        std::snprintf(part, sizeof(part), " s:%c%c",
                      load_char(desc.stencilAttachment.loadAction),
                      store_char(desc.stencilAttachment.storeAction));
        out += part;
    }
    return out;
}

bool valid(u64 t) { return t != MTLCounterErrorValue && t != 0; }

const char* kind_name(Kind kind) {
    switch (kind) {
    case Kind::Render: return "render";
    case Kind::Compute: return "compute";
    case Kind::Blit: return "blit";
    }
    return "?";
}

/// Aggregation key: what the pass is, not when it ran.
std::string key_for(const Pass& pass) {
    const char* first =
        pass.pipelines.empty() ? "(none)" : pass.pipelines.front().label.c_str();
    if (pass.sampling == Sampling::Draw) {
        first = pass.first_drawn < pass.pipelines.size()
            ? pass.pipelines[pass.first_drawn].label.c_str() : "(none)";
        return "RP draws " + pass.attachments + " | " + first;
    }
    switch (pass.kind) {
    case Kind::Render: return "RP " + pass.attachments + " | " + first;
    case Kind::Compute:
        if (pass.sampling == Sampling::Stage) {
            return std::string(pass.pipelines.size() > 1 ? "CS batch | first " : "CS ") + first;
        }
        switch (pass.dispatch) {
        case ComputeDispatch::Ordered: return std::string("CS ordered ") + first;
        case ComputeDispatch::Direct: return std::string("CS direct ") + first;
        case ComputeDispatch::Indirect: return std::string("CS indirect ") + first;
        }
        break;
    case Kind::Blit:
        return std::string(pass.pipelines.size() > 1 ? "BLIT mixed | first " : "BLIT ") + first;
    }
    return "?";
}

/// How long at least one stage of any command buffer ran, and which stages
/// ended a time in which none did. A pass's own time spans the wait between
/// its vertex and its fragment stage, so it cannot tell whether other work
/// filled that wait.
template <typename Ms>
void report_stages(State& s, double window, const Ms& ms) {
    if (s.stages.empty()) return;
    std::sort(s.stages.begin(), s.stages.end(),
              [](const StageSpan& a, const StageSpan& b) { return a.start < b.start; });
    std::unordered_map<std::string, GapAgg> before;
    u64 end = s.stages.front().start;
    u64 none = 0;
    u64 sum = 0;
    for (const StageSpan& span : s.stages) {
        if (span.start > end) {
            GapAgg& gap = before[std::string(span.stage) + " " + *span.pass];
            ++gap.count;
            gap.ticks += span.start - end;
            none += span.start - end;
        }
        end = std::max(end, span.end);
        sum += span.end - span.start;
    }
    const u64 whole = end - s.stages.front().start;
    std::fprintf(stderr,
                 "[gpu-profile] stages: at least one runs %.0f ms/s, none %.0f ms/s; "
                 "their times add up to %.0f ms/s%s\n",
                 ms(whole - none) / window, ms(none) / window, ms(sum) / window,
                 s.stages.size() >= kMaxStageSpans ? " (window cut short)" : "");
    std::vector<std::pair<const std::string*, const GapAgg*>> rows;
    for (const auto& [key, gap] : before) rows.emplace_back(&key, &gap);
    std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
        return a.second->ticks > b.second->ticks;
    });
    for (usize i = 0; i < rows.size() && i < 16; ++i) {
        const GapAgg& gap = *rows[i].second;
        std::fprintf(stderr, "[gpu-profile] no stage %6.1f ms/s %6.1f n/s %7.3f avg_ms  before %s\n",
                     ms(gap.ticks) / window, static_cast<double>(gap.count) / window,
                     ms(gap.ticks) / static_cast<double>(gap.count), rows[i].first->c_str());
    }
}

void report_locked(State& s) {
    const Clock::time_point now = Clock::now();
    const double window =
        std::chrono::duration<double>(now - s.window_start).count();
    id<MTLDevice> device = (__bridge id<MTLDevice>)s.device;
    const u64 gpu_now = gpu_timestamp(device);
    // Convert GPU ticks with the rate measured over this same window rather
    // than assuming a unit: the counter's tick is not specified.
    const double ns_per_tick =
        gpu_now > s.window_gpu_ts
            ? window * 1e9 / static_cast<double>(gpu_now - s.window_gpu_ts)
            : 1.0;
    auto ms = [&](u64 ticks) {
        return static_cast<double>(ticks) * ns_per_tick / 1e6;
    };

    std::vector<std::pair<const std::string*, const Agg*>> rows;
    rows.reserve(s.table.size());
    u64 by_kind[3] = {0, 0, 0};
    u64 total = 0;
    for (const auto& [key, agg] : s.table) {
        rows.emplace_back(&key, &agg);
        by_kind[static_cast<int>(agg.kind)] += agg.ticks;
        total += agg.ticks;
    }
    std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
        return a.second->ticks > b.second->ticks;
    });

    const bool stage = (s.sampling_points & sampling_bit(Sampling::Stage)) != 0;
    std::fprintf(stderr,
                 "[gpu-profile] ===== %.2f s: %s %llu, GPU busy "
                 "%.0f ms/s; measured passes %.0f ms/s (render %.0f, compute "
                 "%.0f, blit %.0f); %llu %s unmeasured; tick %.3f ns\n",
                 window, stage ? "command buffers" : "sampled command buffers",
                 static_cast<unsigned long long>(s.cb_count),
                 s.cb_gpu_seconds * 1000.0 / window, ms(total) / window,
                 ms(by_kind[0]) / window, ms(by_kind[1]) / window,
                 ms(by_kind[2]) / window,
                 static_cast<unsigned long long>(s.unsampled),
                 stage ? "encoders" : "command spans", ns_per_tick);
    std::fprintf(stderr,
                 "[gpu-profile]   ms/s  share   n/s  avg_ms  vtx_ms  frag_ms  "
                 "work/n  pass\n");
    static const usize limit = [] {
        const char* text = switches::graphics_metal::gpu_profile_top.c_str();
        const long v = text != nullptr ? std::atol(text) : 40;
        return static_cast<usize>(v > 0 ? v : 40);
    }();
    for (usize i = 0; i < rows.size() && i < limit; ++i) {
        const Agg& agg = *rows[i].second;
        const double n = static_cast<double>(agg.count);
        std::fprintf(stderr,
                     "[gpu-profile] %6.1f %5.1f%% %5.1f %7.3f %7.3f %8.3f "
                     "%7.1f  %s%s\n",
                     ms(agg.ticks) / window,
                     total > 0 ? 100.0 * static_cast<double>(agg.ticks) /
                                     static_cast<double>(total)
                               : 0.0,
                     n / window, ms(agg.ticks) / n,
                     ms(agg.vertex_ticks) / n, ms(agg.fragment_ticks) / n,
                     static_cast<double>(agg.work) / n, rows[i].first->c_str(),
                     agg.invalid > 0 ? "  [some samples invalid]" : "");
        if (agg.pipeline_work.size() > 1) {
            std::vector<std::pair<std::string, u64>> pipes(
                agg.pipeline_work.begin(), agg.pipeline_work.end());
            std::sort(pipes.begin(), pipes.end(),
                      [](const auto& a, const auto& b) {
                          return a.second > b.second;
                      });
            std::string line;
            char part[160];
            for (usize p = 0; p < pipes.size() && p < 4; ++p) {
                std::snprintf(part, sizeof(part), "%s%s x%.1f",
                              p == 0 ? "" : ", ", pipes[p].first.c_str(),
                              static_cast<double>(pipes[p].second) / n);
                line += part;
            }
            std::fprintf(stderr, "[gpu-profile]          %zu pipelines: %s\n",
                         pipes.size(), line.c_str());
        }
    }
    if (stage && !s.gaps.empty()) {
        u64 idle = 0;
        std::vector<std::pair<const std::string*, const GapAgg*>> by_pass, by_kinds;
        for (const auto& [key, gap] : s.gaps) {
            by_pass.emplace_back(&key, &gap);
            idle += gap.ticks;
        }
        for (const auto& [key, gap] : s.gap_kinds) by_kinds.emplace_back(&key, &gap);
        const auto longer = [](const auto& a, const auto& b) {
            return a.second->ticks > b.second->ticks;
        };
        std::sort(by_pass.begin(), by_pass.end(), longer);
        std::sort(by_kinds.begin(), by_kinds.end(), longer);
        std::fprintf(stderr,
                     "[gpu-profile] idle between encoders %.0f ms/s of a %.0f ms/s span "
                     "(outside every span %.0f ms/s)\n",
                     ms(idle) / window, ms(s.span_ticks) / window,
                     s.cb_gpu_seconds * 1000.0 / window - ms(s.span_ticks) / window);
        const auto print = [&](const auto& list, usize most) {
            for (usize i = 0; i < list.size() && i < most; ++i) {
                const GapAgg& gap = *list[i].second;
                std::fprintf(stderr, "[gpu-profile] idle %6.1f ms/s %6.1f n/s %7.3f avg_ms  %s\n",
                             ms(gap.ticks) / window, static_cast<double>(gap.count) / window,
                             ms(gap.ticks) / static_cast<double>(gap.count),
                             list[i].first->c_str());
            }
        };
        print(by_kinds, 9);
        print(by_pass, 20);
    }
    if (stage) report_stages(s, window, ms);
    std::fflush(stderr);
    s.stages.clear();  // its names are keys of the table
    s.table.clear();
    s.gaps.clear();
    s.gap_kinds.clear();
    s.span_ticks = 0;
    s.cb_gpu_seconds = 0.0;
    s.cb_count = 0;
    s.unsampled = 0;
    s.window_start = now;
    s.window_gpu_ts = gpu_now;
}

void fold(State& s, const Recording& recording,
          const MTLCounterResultTimestamp* ts, double cb_seconds) {
    std::lock_guard<std::mutex> lock(s.mutex);
    s.cb_gpu_seconds += cb_seconds > 0 ? cb_seconds : 0.0;
    ++s.cb_count;
    s.unsampled += recording.unsampled;
    struct Interval {
        u64 start;
        u64 end;
        const Pass* pass;
    };
    std::vector<Interval> intervals;
    intervals.reserve(recording.passes.size());
    for (const Pass& pass : recording.passes) {
        const auto row = s.table.try_emplace(key_for(pass)).first;
        Agg& agg = row->second;
        const auto note_stage = [&](u64 start, u64 end, const char* stage) {
            if (s.stages.size() < kMaxStageSpans) {
                s.stages.push_back(StageSpan{start, end, &row->first, stage});
            }
        };
        agg.kind = pass.kind;
        ++agg.count;
        agg.work += pass.work;
        for (const PipelineUse& use : pass.pipelines) {
            if (pass.sampling == Sampling::Draw && use.work == 0) continue;
            agg.pipeline_work[use.label] += use.work;
        }
        if (ts == nullptr) {
            ++agg.invalid;
            continue;
        }
        const u64* t = &ts[pass.first_sample].timestamp;
        if (pass.kind == Kind::Render && pass.sampling == Sampling::Stage) {
            // Footprint: earliest stage start to latest stage end.
            u64 start = ~u64{0};
            u64 end = 0;
            for (int i : {0, 2}) {
                if (valid(t[i])) start = std::min(start, t[i]);
            }
            for (int i : {1, 3}) {
                if (valid(t[i])) end = std::max(end, t[i]);
            }
            if (start == ~u64{0} || end <= start) {
                ++agg.invalid;
                continue;
            }
            agg.ticks += end - start;
            intervals.push_back({start, end, &pass});
            if (valid(t[0]) && valid(t[1]) && t[1] > t[0]) {
                agg.vertex_ticks += t[1] - t[0];
                note_stage(t[0], t[1], "vertex");
            }
            if (valid(t[2]) && valid(t[3]) && t[3] > t[2]) {
                agg.fragment_ticks += t[3] - t[2];
                note_stage(t[2], t[3], "fragment");
            }
        } else {
            if (!valid(t[0]) || !valid(t[1]) || t[1] <= t[0]) {
                ++agg.invalid;
                continue;
            }
            agg.ticks += t[1] - t[0];
            if (pass.sampling == Sampling::Stage) {
                intervals.push_back({t[0], t[1], &pass});
                note_stage(t[0], t[1], kind_name(pass.kind));
            }
        }
    }
    std::sort(intervals.begin(), intervals.end(),
              [](const Interval& a, const Interval& b) { return a.start < b.start; });
    const Interval* last = nullptr;  // the latest end so far
    for (const Interval& next : intervals) {
        if (last != nullptr && next.start > last->end) {
            const u64 idle = next.start - last->end;
            const auto add = [&](std::unordered_map<std::string, GapAgg>& map, std::string key) {
                GapAgg& gap = map[std::move(key)];
                ++gap.count;
                gap.ticks += idle;
            };
            add(s.gaps, "before " + key_for(*next.pass));
            add(s.gap_kinds, std::string(kind_name(last->pass->kind)) + " -> " +
                                 kind_name(next.pass->kind));
        }
        if (last == nullptr || next.end > last->end) last = &next;
    }
    if (last != nullptr) s.span_ticks += last->end - intervals.front().start;
    const double window =
        std::chrono::duration<double>(Clock::now() - s.window_start).count();
    if (window >= report_seconds()) report_locked(s);
}

Pass& open_pass(Recording& recording, Kind kind, u32 first,
                Sampling sampling = Sampling::Stage) {
    recording.passes.emplace_back();
    Pass& pass = recording.passes.back();
    pass.kind = kind;
    pass.sampling = sampling;
    pass.first_sample = first;
    return pass;
}

void describe_render(Pass& pass, MTLRenderPassDescriptor* desc,
                     id<MTLRenderCommandEncoder> encoder) {
    pass.attachments = describe_attachments(desc);
    if (!switches::graphics_metal::gpu_profile_render_ids.enabled()) return;
    static std::atomic<u64> next_id{1};
    pass.trace_id = next_id.fetch_add(1, std::memory_order_relaxed);
    encoder.label = [NSString stringWithFormat:@"vitreo-rp-%llu",
        static_cast<unsigned long long>(pass.trace_id)];
}

void count_work(Pass& pass, u32 count, u64 input_elements = 0) {
    pass.work += count;
    if (pass.current < pass.pipelines.size()) {
        PipelineUse& use = pass.pipelines[pass.current];
        use.work += count;
        if (pass.trace_id != 0) {
            use.input_elements += input_elements;
            if (input_elements == 0) use.draws_without_element_count += count;
        }
    } else {
        pass.unattributed += count;
    }
}

void report_render(const Pass& pass) {
    if (pass.trace_id == 0) return;
    std::string pipelines;
    for (const auto& use : pass.pipelines) {
        if (use.work == 0) continue;
        pipelines += " " + use.label + "=" + std::to_string(use.work) + ":" +
                     std::to_string(use.input_elements) + ":" +
                     std::to_string(use.draws_without_element_count);
    }
    std::fprintf(stderr, "[gpu-profile] vitreo-rp-%llu draws=%llu cull-corner=%llu "
                 "cull-vertices=%llu unattributed=%llu attachments=\"%s\"%s\n",
                 static_cast<unsigned long long>(pass.trace_id),
                 static_cast<unsigned long long>(pass.work),
                 static_cast<unsigned long long>(pass.per_corner),
                 static_cast<unsigned long long>(pass.cull_vertices),
                 static_cast<unsigned long long>(pass.unattributed),
                 pass.attachments.c_str(), pipelines.c_str());
}

}  // namespace

Recording::~Recording() {
    if (samples == nullptr) return;
    State& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    s.pool.emplace_back(samples, first);
}

void RecordingDeleter::operator()(Recording* recording) const noexcept {
    delete recording;
}

bool enabled() noexcept {
    const bool on = switches::graphics_metal::gpu_profile.enabled();
    return on;
}

void* begin_render(RecordingPtr& recording, void* queue, void* command_buffer,
                   void* render_pass_descriptor) {
    MTLRenderPassDescriptor* desc =
        (__bridge MTLRenderPassDescriptor*)render_pass_descriptor;
    const long first = reserve(recording, queue, 4);
    if (first < 0) {
        const long draw_first = reserve(recording, queue, 2, Sampling::Draw);
        if (draw_first < 0) return nullptr;
        id<MTLRenderCommandEncoder> encoder =
            [(__bridge id<MTLCommandBuffer>)command_buffer
                renderCommandEncoderWithDescriptor:desc];
        if (encoder == nil) {
            recording->used -= 2;
            return nullptr;
        }
        Pass& pass = open_pass(*recording, Kind::Render,
                               static_cast<u32>(draw_first), Sampling::Draw);
        describe_render(pass, desc, encoder);
        recording->draw_open = true;
        recording->render_open = true;
        return (__bridge_retained void*)encoder;
    }
    MTLRenderPassSampleBufferAttachmentDescriptor* attach =
        desc.sampleBufferAttachments[0];
    attach.sampleBuffer = (__bridge id<MTLCounterSampleBuffer>)recording->samples;
    attach.startOfVertexSampleIndex = static_cast<NSUInteger>(first);
    attach.endOfVertexSampleIndex = static_cast<NSUInteger>(first + 1);
    attach.startOfFragmentSampleIndex = static_cast<NSUInteger>(first + 2);
    attach.endOfFragmentSampleIndex = static_cast<NSUInteger>(first + 3);
    id<MTLRenderCommandEncoder> enc =
        [(__bridge id<MTLCommandBuffer>)command_buffer
            renderCommandEncoderWithDescriptor:desc];
    // The descriptor may be the caller's and reused; leave it as it came.
    attach.sampleBuffer = nil;
    attach.startOfVertexSampleIndex = MTLCounterDontSample;
    attach.endOfVertexSampleIndex = MTLCounterDontSample;
    attach.startOfFragmentSampleIndex = MTLCounterDontSample;
    attach.endOfFragmentSampleIndex = MTLCounterDontSample;
    if (enc == nil) {
        recording->used -= 4;
        return nullptr;
    }
    Pass& pass = open_pass(*recording, Kind::Render, static_cast<u32>(first));
    describe_render(pass, desc, enc);
    recording->render_open = true;
    return (__bridge_retained void*)enc;
}

void end_render(Recording* recording, void* encoder) {
    if (recording == nullptr || !recording->render_open) return;
    recording->render_open = false;
    const Pass& pass = recording->passes.back();
    report_render(pass);
    if (!recording->draw_open) return;
    recording->draw_open = false;
    if (pass.work == 0) {
        recording->passes.pop_back();
        recording->used -= 2;
        return;
    }
    [(__bridge id<MTLRenderCommandEncoder>)encoder
        sampleCountersInBuffer:(__bridge id<MTLCounterSampleBuffer>)recording->samples
                 atSampleIndex:static_cast<NSUInteger>(pass.first_sample + 1)
                   withBarrier:YES];
}

void* begin_compute(RecordingPtr& recording, void* queue,
                    void* command_buffer, bool concurrent) {
    end_stage_work(recording.get());
    const long first = reserve(recording, queue, 2);
    if (first < 0) return nullptr;
    MTLComputePassDescriptor* desc =
        [MTLComputePassDescriptor computePassDescriptor];
    desc.dispatchType = concurrent ? MTLDispatchTypeConcurrent : MTLDispatchTypeSerial;
    MTLComputePassSampleBufferAttachmentDescriptor* attach =
        desc.sampleBufferAttachments[0];
    attach.sampleBuffer = (__bridge id<MTLCounterSampleBuffer>)recording->samples;
    attach.startOfEncoderSampleIndex = static_cast<NSUInteger>(first);
    attach.endOfEncoderSampleIndex = static_cast<NSUInteger>(first + 1);
    id<MTLComputeCommandEncoder> enc =
        [(__bridge id<MTLCommandBuffer>)command_buffer
            computeCommandEncoderWithDescriptor:desc];
    if (enc == nil) {
        recording->used -= 2;
        return nullptr;
    }
    open_pass(*recording, Kind::Compute, static_cast<u32>(first));
    recording->stage_work_pass = recording->passes.size() - 1;
    return (__bridge_retained void*)enc;
}

void* begin_blit(RecordingPtr& recording, void* queue, void* command_buffer) {
    end_stage_work(recording.get());
    const long first = reserve(recording, queue, 2);
    if (first < 0) return nullptr;
    MTLBlitPassDescriptor* desc = [MTLBlitPassDescriptor blitPassDescriptor];
    MTLBlitPassSampleBufferAttachmentDescriptor* attach =
        desc.sampleBufferAttachments[0];
    attach.sampleBuffer = (__bridge id<MTLCounterSampleBuffer>)recording->samples;
    attach.startOfEncoderSampleIndex = static_cast<NSUInteger>(first);
    attach.endOfEncoderSampleIndex = static_cast<NSUInteger>(first + 1);
    id<MTLBlitCommandEncoder> enc =
        [(__bridge id<MTLCommandBuffer>)command_buffer
            blitCommandEncoderWithDescriptor:desc];
    if (enc == nil) {
        recording->used -= 2;
        return nullptr;
    }
    open_pass(*recording, Kind::Blit, static_cast<u32>(first));
    recording->stage_work_pass = recording->passes.size() - 1;
    return (__bridge_retained void*)enc;
}

void end_stage_work(Recording* recording) noexcept {
    if (recording) recording->stage_work_pass = kNoPass;
}

long begin_dispatch(RecordingPtr& recording, void* queue, void* encoder,
                    const char* label, ComputeDispatch kind, u64 work) {
    if (encoder == nullptr || work == 0) return -1;
    const long first = reserve(recording, queue, 2, Sampling::Dispatch);
    if (first < 0) return -1;
    [(__bridge id<MTLComputeCommandEncoder>)encoder
        sampleCountersInBuffer:(__bridge id<MTLCounterSampleBuffer>)recording->samples
                 atSampleIndex:static_cast<NSUInteger>(first)
                   withBarrier:YES];
    Pass& pass = open_pass(*recording, Kind::Compute, static_cast<u32>(first),
                           Sampling::Dispatch);
    pass.dispatch = kind;
    pass.work = work;
    pass.pipelines.push_back(PipelineUse{label && *label ? label : "(unlabelled)", 0});
    return first;
}

void end_dispatch(Recording* recording, void* encoder, long first) {
    if (first < 0) return;
    [(__bridge id<MTLComputeCommandEncoder>)encoder
        sampleCountersInBuffer:(__bridge id<MTLCounterSampleBuffer>)recording->samples
                 atSampleIndex:static_cast<NSUInteger>(first + 1)
                   withBarrier:YES];
}

void note_pipeline(Recording* recording, const char* label, bool render) {
    if (recording == nullptr ||
        (render ? !recording->render_open : recording->stage_work_pass == kNoPass)) return;
    Pass& pass = render ? recording->passes.back() : recording->passes[recording->stage_work_pass];
    const char* name = label != nullptr && label[0] != '\0' ? label : "(unlabelled)";
    if (pass.trace_id != 0) {
        pass.per_corner_bound = std::string_view(name).ends_with(kPerCornerCullSuffix);
    }
    for (usize i = 0; i < pass.pipelines.size(); ++i) {
        if (pass.pipelines[i].label == name) {
            pass.current = i;
            return;
        }
    }
    if (pass.trace_id == 0 && pass.pipelines.size() >= kMaxPipelinesPerPass) {
        pass.current = kNoPipeline;
        return;
    }
    pass.pipelines.push_back(PipelineUse{name, 0});
    pass.current = pass.pipelines.size() - 1;
}

void note_work(Recording* recording) noexcept {
    if (recording == nullptr || recording->stage_work_pass == kNoPass) return;
    count_work(recording->passes[recording->stage_work_pass], 1);
}

void note_draw(Recording* recording, void* encoder, u32 count, u64 input_elements) {
    if (!recording->render_open || count == 0) return;
    Pass& pass = recording->passes.back();
    if (pass.per_corner_bound) {
        pass.per_corner += count;
        pass.cull_vertices += input_elements;
    }
    if (recording->draw_open && pass.work == 0) {
        pass.first_drawn = pass.current;
        [(__bridge id<MTLRenderCommandEncoder>)encoder
            sampleCountersInBuffer:(__bridge id<MTLCounterSampleBuffer>)recording->samples
                     atSampleIndex:static_cast<NSUInteger>(pass.first_sample)
                       withBarrier:YES];
    }
    count_work(pass, count, input_elements);
}

void attach(void* command_buffer, RecordingPtr recording) {
    if (!recording || command_buffer == nullptr) return;
    if (!(recording->sampling_points & sampling_bit(Sampling::Stage)) &&
        recording->used == 0 && recording->unsampled == 0) return;
    std::shared_ptr<Recording> shared(recording.release(), RecordingDeleter{});
    [(__bridge id<MTLCommandBuffer>)command_buffer
        addCompletedHandler:^(id<MTLCommandBuffer> done) {
          const double cb_seconds = done.GPUEndTime - done.GPUStartTime;
          NSData* data = nil;
          if (done.status == MTLCommandBufferStatusCompleted &&
              shared->used > 0) {
              data = [(__bridge id<MTLCounterSampleBuffer>)shared->samples
                  resolveCounterRange:NSMakeRange(0, shared->first + shared->used)];
          }
          const auto* ts =
              data != nil && data.length >= (shared->first + shared->used) *
                                                sizeof(MTLCounterResultTimestamp)
                  ? static_cast<const MTLCounterResultTimestamp*>(data.bytes)
                  : nullptr;
          fold(state(), *shared, ts, cb_seconds);
        }];
}

}  // namespace vitreo::graphics::gpu_profile
