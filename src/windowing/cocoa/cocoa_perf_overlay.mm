/// @file cocoa_perf_overlay.mm
/// @brief The performance overlay: the guest's frame rate, GPU and CPU time,
///        memory and the host machine, drawn over a guest window.
///
/// The overlay is a host view stacked above the guest's presentation view in
/// the same window, so a window or screen recording captures it and the
/// guest's frames are not touched. It has three modes: off, a compact bar,
/// and the full HUD (FPS line graph, GPU/CPU/memory rows, host machine).
/// ⌥⌘P steps Off → Compact → Full → Off; View ▸ Performance Overlay picks
/// one. The choice is remembered for later launches in ~/.vitreo/preferences
/// (`perf_overlay=0|compact|full`; the older `1` reads as full).
/// VITREO_PERF_OVERLAY=0|compact|full (or 1, full) overrides it for one
/// launch.
///
/// The API row names the graphics API whose Present the guest called last
/// (graphics::recent_present_api): DirectX 8 to 12, DirectDraw, OpenGL or
/// Vulkan. Sources: frames are graphics::recent_presents (every frame the Metal
/// swapchain presents); GPU time is graphics::recent_gpu_busy, the union of
/// the command buffers' GPUStartTime..GPUEndTime, recorded only while the
/// overlay shows; CPU is getrusage(RUSAGE_SELF) over wall time, as Activity
/// Monitor counts it (100% = one core); memory is the task's phys_footprint,
/// Activity Monitor's "Memory"; GPU memory is MTLDevice.currentAllocatedSize.
/// While frame generation adds pictures, the rate reads "72 → 117": the
/// program's own frames, then all pictures shown (graphics::shown_pictures).
/// Everything else counts the program's frames only.
/// Heat is NSProcessInfo.thermalState: from "hot" on, macOS lowers the clocks
/// of the processor and the GPU, and the same scene runs at fewer frames.
///
/// Built without ARC, as the rest of src/windowing/cocoa.

#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>

#include "windowing/cocoa/cocoa_perf_overlay.h"
#include "windowing/cocoa/user_preferences.hpp"
#include "windowing/windowing_switches.hpp"
#include "graphics/common/gpu_busy.hpp"
#include "graphics/common/present_rate.hpp"
#include "platform/host_hardware.hpp"

#include <mach/mach.h>
#include <sys/resource.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>

namespace {

enum class Mode { off = 0, compact = 1, full = 2 };

constexpr CGFloat kMargin = 10.0;
constexpr unsigned short kKeyCodeP = 35;  // kVK_ANSI_P
constexpr NSTimeInterval kRefreshS = 0.1;
constexpr NSTimeInterval kCpuSampleS = 0.5;

// Full HUD geometry.
constexpr CGFloat kFullWidth = 288.0;
constexpr CGFloat kPad = 12.0;
constexpr CGFloat kGraphHeight = 56.0;
constexpr CGFloat kRowHeight = 18.0;
// The graphs are a time axis: the full HUD shows the last two seconds, the
// compact bar the last one. Each sample sits where that frame was presented.
// The line is FPS, with 0 on the bottom edge and higher rates toward the top.
constexpr float kGraphWindowMs = 2000.0f;
constexpr float kSparkWindowMs = 1000.0f;
constexpr u_int64_t kGraphWindowNs = 2000000000ull;
// Two seconds of frames at 500 FPS; present_rate keeps 1024 presents.
constexpr size_t kMaxIntervals = 1024;

Mode g_mode = Mode::off;
bool g_swallow_key_up = false;
NSTimer* g_timer = nil;

const char* mode_name(Mode mode) {
    switch (mode) {
        case Mode::compact: return "compact";
        case Mode::full: return "full";
        case Mode::off: break;
    }
    return "0";
}

Mode parse_mode(const std::string& text) {
    if (text == "compact") return Mode::compact;
    if (text == "full" || text == "1") return Mode::full;
    return Mode::off;
}

void remember_mode(Mode mode) {
    vitreo::windowing::set_preference("perf_overlay", mode_name(mode));
}

Mode initial_mode() {
    if (const char* env = vitreo::switches::windowing::perf_overlay.read_now(); env != nullptr && *env) {
        return parse_mode(env);
    }
    return parse_mode(vitreo::windowing::preference("perf_overlay"));
}

// --- The numbers ---------------------------------------------------------------

struct Sample {
    vitreo::graphics::RecentPresents frames;
    vitreo::graphics::ShownPictures shown;
    float intervals[kMaxIntervals] = {};
    size_t interval_count = 0;
    const char* api = nullptr;      // the graphics API of the latest frame
    double gpu_ms_per_frame = 0.0;  // 0: no GPU work seen
    double gpu_percent = 0.0;
    double cpu_percent = 0.0;
    unsigned cpu_cores = 0;
    unsigned long long memory_bytes = 0;
    unsigned long long gpu_memory_bytes = 0;
    NSProcessInfoThermalState heat = NSProcessInfoThermalStateNominal;
};

Sample g_sample;

double process_cpu_seconds() {
    struct rusage usage {};
    if (::getrusage(RUSAGE_SELF, &usage) != 0) return 0.0;
    return static_cast<double>(usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) +
           static_cast<double>(usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1e6;
}

unsigned long long process_footprint() {
    task_vm_info_data_t info {};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO,
                  reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS) {
        return 0;
    }
    return info.phys_footprint;
}

void take_sample() {
    using namespace vitreo::graphics;
    Sample& s = g_sample;
    const u_int64_t now_ns = present_clock_ns();
    s.frames = recent_presents(now_ns);
    s.shown = shown_pictures(now_ns);
    s.interval_count = recent_frame_intervals_ms(now_ns, kGraphWindowNs, s.intervals,
                                                 kMaxIntervals);

    s.api = present_api_name(recent_present_api());

    const RecentGpuBusy gpu = recent_gpu_busy(gpu_busy_clock_s());
    s.gpu_percent = gpu.window_ms > 0 ? 100.0 * gpu.busy_ms / gpu.window_ms : 0.0;
    s.gpu_ms_per_frame =
        s.frames.frames > 0 ? gpu.busy_ms / s.frames.frames : gpu.busy_ms;
    s.gpu_memory_bytes = gpu.allocated_bytes;

    // CPU over a longer span than the refresh: a 100 ms window of a game's
    // threads jumps by whole cores between ticks.
    static double last_cpu = -1.0;
    static CFTimeInterval last_wall = 0.0;
    const CFTimeInterval wall = CACurrentMediaTime();
    if (last_cpu < 0.0 || wall - last_wall >= kCpuSampleS) {
        const double cpu = process_cpu_seconds();
        if (last_cpu >= 0.0 && wall > last_wall) {
            s.cpu_percent = 100.0 * (cpu - last_cpu) / (wall - last_wall);
        }
        last_cpu = cpu;
        last_wall = wall;
        s.memory_bytes = process_footprint();
    }
    s.cpu_cores = static_cast<unsigned>([[NSProcessInfo processInfo] activeProcessorCount]);
    s.heat = [[NSProcessInfo processInfo] thermalState];
}

// --- Drawing helpers -------------------------------------------------------------

NSColor* rgba(CGFloat r, CGFloat g, CGFloat b, CGFloat a = 1.0) {
    return [NSColor colorWithSRGBRed:r / 255.0 green:g / 255.0 blue:b / 255.0 alpha:a];
}

NSColor* good_color() { return rgba(52, 211, 120); }
NSColor* fair_color() { return rgba(250, 204, 21); }
NSColor* poor_color() { return rgba(248, 82, 82); }
NSColor* label_color() { return rgba(255, 255, 255, 0.55); }
NSColor* value_color() { return rgba(255, 255, 255, 0.95); }
NSColor* faint_color() { return rgba(255, 255, 255, 0.40); }

NSColor* rate_color(double fps) {
    if (fps >= 55.0) return good_color();
    if (fps >= 30.0) return fair_color();
    return poor_color();
}

NSColor* interval_color(float ms) {
    if (ms <= 18.0f) return good_color();
    if (ms <= 34.0f) return fair_color();
    return poor_color();
}

NSColor* load_color(double percent) {
    if (percent < 70.0) return good_color();
    if (percent < 90.0) return fair_color();
    return poor_color();
}

NSString* heat_name(NSProcessInfoThermalState heat) {
    switch (heat) {
        case NSProcessInfoThermalStateNominal: return @"normal";
        case NSProcessInfoThermalStateFair: return @"warm";
        case NSProcessInfoThermalStateSerious: return @"hot, Mac slows down";
        case NSProcessInfoThermalStateCritical: return @"too hot, Mac slows down";
    }
    return @"--";
}

double heat_percent(NSProcessInfoThermalState heat) {
    return 25.0 + 25.0 * static_cast<double>(std::clamp<NSInteger>(heat, 0, 3));
}

NSFont* mono(CGFloat size, NSFontWeight weight) {
    return [NSFont monospacedDigitSystemFontOfSize:size weight:weight];
}

NSDictionary* text_attrs(NSFont* font, NSColor* color) {
    return @{NSFontAttributeName : font, NSForegroundColorAttributeName : color};
}

NSString* ns(const char* utf8) { return [NSString stringWithUTF8String:utf8]; }

/// Draw @p text with its top-left at @p point; returns its width.
CGFloat draw_text(NSString* text, NSPoint point, NSFont* font, NSColor* color) {
    NSDictionary* attrs = text_attrs(font, color);
    [text drawAtPoint:point withAttributes:attrs];
    return [text sizeWithAttributes:attrs].width;
}

/// Draw @p text with its top-right at @p point.
void draw_text_right(NSString* text, NSPoint point, NSFont* font, NSColor* color) {
    NSDictionary* attrs = text_attrs(font, color);
    const CGFloat width = [text sizeWithAttributes:attrs].width;
    [text drawAtPoint:NSMakePoint(point.x - width, point.y) withAttributes:attrs];
}

CGFloat text_width(NSString* text, NSFont* font) {
    return [text sizeWithAttributes:text_attrs(font, value_color())].width;
}

std::string format_bytes(unsigned long long bytes) {
    char text[32];
    if (bytes >= (1ull << 30)) {
        std::snprintf(text, sizeof text, "%.1f GB", static_cast<double>(bytes) / (1ull << 30));
    } else {
        std::snprintf(text, sizeof text, "%.0f MB", static_cast<double>(bytes) / (1ull << 20));
    }
    return text;
}

/// What follows the rate of the program's own frames while frame generation
/// adds pictures: the rate of all pictures shown.
NSString* shown_rate(const Sample& s) {
    return s.shown.generated == 0 ? @"" : [NSString stringWithFormat:@" \u2192 %u", s.shown.all];
}

/// Y of @p fps in @p rect. The overlay view is flipped, so y grows downward:
/// 0 is the bottom edge and @p scale_fps is the top edge.
CGFloat fps_to_y(NSRect rect, float fps, float scale_fps) {
    const float t = scale_fps > 0.0f ? std::clamp(fps / scale_fps, 0.0f, 1.0f) : 0.0f;
    return NSMaxY(rect) - NSHeight(rect) * static_cast<CGFloat>(t);
}

float interval_fps(float interval_ms) {
    return interval_ms > 0.0f ? 1000.0f / interval_ms : 0.0f;
}

/// Top of the FPS axis. 60 is the default, so a steady 60 sits on the top
/// edge and 30 is the midline. The axis steps by 60 only once the 95th
/// percentile is clearly above the current top.
float fps_plot_scale(const float* intervals, size_t count) {
    float samples[kMaxIntervals];
    size_t n = 0;
    for (size_t i = 0; i < count && n < kMaxIntervals; ++i) {
        const float fps = interval_fps(intervals[i]);
        if (fps <= 0.0f) continue;
        samples[n++] = std::min(fps, 480.0f);
    }
    float need = 0.0f;
    if (n > 0) {
        const size_t k = std::min(n - 1, (n * 95) / 100);
        std::nth_element(samples, samples + k, samples + n);
        need = samples[k];
    }
    float scale = 60.0f;
    while (need > scale * 1.1f && scale < 480.0f) scale += 60.0f;
    return scale;
}

int fps_bucket(float fps) {
    if (fps >= 55.0f) return 2;
    if (fps >= 30.0f) return 1;
    return 0;
}

/// FPS line in @p rect (flipped view). The newest sample is at the right edge;
/// each sample's x is when that frame was presented, across @p window_ms.
/// 0 FPS is the bottom edge and @p scale_fps is the top edge.
void draw_fps_line(NSRect rect, const float* intervals, size_t count, float window_ms,
                   float scale_fps, CGFloat line_width) {
    if (count == 0 || window_ms <= 0.0f || scale_fps <= 0.0f || NSWidth(rect) <= 0.0) return;
    const CGFloat per_ms = NSWidth(rect) / window_ms;

    struct Pt {
        CGFloat x;
        CGFloat y;
        int bucket;
    };
    Pt pts[kMaxIntervals];
    size_t n = 0;
    CGFloat x = NSMaxX(rect);
    for (size_t i = count; i > 0 && x >= NSMinX(rect) && n < kMaxIntervals; --i) {
        const float fps = interval_fps(intervals[i - 1]);
        pts[n++] = {x, fps_to_y(rect, fps, scale_fps), fps_bucket(fps)};
        x -= static_cast<CGFloat>(std::max(intervals[i - 1], 0.0f)) * per_ms;
    }
    if (n == 0) return;
    if (n == 1) {
        pts[n] = pts[0];
        pts[n].x = std::max(NSMinX(rect), pts[0].x - 2.0);
        ++n;
    }

    // pts[0] is the newest sample. Stroke oldest to newest, one path per color,
    // so a drop stays yellow or red only where the rate actually fell.
    size_t i = n - 1;
    while (i > 0) {
        const int bucket = pts[i - 1].bucket;
        NSBezierPath* path = [NSBezierPath bezierPath];
        path.lineWidth = line_width;
        path.lineJoinStyle = NSLineJoinStyleRound;
        path.lineCapStyle = NSLineCapStyleRound;
        [path moveToPoint:NSMakePoint(pts[i].x, pts[i].y)];
        while (i > 0 && pts[i - 1].bucket == bucket) {
            --i;
            [path lineToPoint:NSMakePoint(pts[i].x, pts[i].y)];
        }
        const double swatch = bucket == 2 ? 60.0 : (bucket == 1 ? 30.0 : 0.0);
        [rate_color(swatch) setStroke];
        [path stroke];
    }
}

// --- Host description (fixed for the process) -----------------------------------

NSString* host_line(int which) {
    static NSString* lines[2] = {nil, nil};
    if (lines[0] == nil) {
        const auto& hw = vitreo::platform::host_hardware();
        std::ostringstream first;
        first << (hw.machine.product_name.empty() ? hw.machine.model_identifier
                                                  : hw.machine.product_name);
        first << " · " << hw.cpu.brand;
        std::ostringstream second;
        vitreo::u32 performance = 0;
        vitreo::u32 efficiency = 0;
        for (const auto& cores : hw.cpu.core_classes) {
            (cores.efficiency ? efficiency : performance) += cores.physical_cores;
        }
        const char* separator = "";
        if (performance + efficiency > 0) {
            second << performance << 'P';
            if (efficiency > 0) second << '+' << efficiency << 'E';
            separator = " · ";
        }
        if (hw.gpu.core_count > 0) {
            second << separator << hw.gpu.core_count << "-core GPU";
            separator = " · ";
        }
        if (hw.memory.total_bytes > 0) {
            second << separator << (hw.memory.total_bytes + (1ull << 29)) / (1ull << 30)
                   << " GB";
            separator = " · ";
        }
        const NSOperatingSystemVersion os = [[NSProcessInfo processInfo] operatingSystemVersion];
        second << separator << "macOS " << os.majorVersion << '.' << os.minorVersion;
        if (os.patchVersion != 0) second << '.' << os.patchVersion;
        lines[0] = [[NSString alloc] initWithUTF8String:first.str().c_str()];
        lines[1] = [[NSString alloc] initWithUTF8String:second.str().c_str()];
    }
    return lines[which];
}

}  // namespace

// --- The view -----------------------------------------------------------------

@interface VtrPerfOverlayView : NSView
- (void)refresh;
@end

@implementation VtrPerfOverlayView
- (instancetype)initWithFrame:(NSRect)frame {
    self = [super initWithFrame:frame];
    if (self) {
        self.wantsLayer = YES;
        self.layer.cornerRadius = 10.0;
        self.layer.masksToBounds = YES;
        self.layer.backgroundColor = [rgba(14, 15, 20, 0.80) CGColor];
        self.layer.borderColor = [rgba(255, 255, 255, 0.14) CGColor];
        self.layer.borderWidth = 1.0;
    }
    return self;
}

// Input belongs to the guest beneath: the overlay is never hit.
- (NSView*)hitTest:(NSPoint)point {
    (void)point;
    return nil;
}

- (BOOL)isFlipped { return YES; }

// The window's visibility sync un-hides every content subview it did not
// hide for the guest (cocoa_display.mm); while the overlay is off it stays
// hidden instead of flashing until the next tick.
- (void)setHidden:(BOOL)hidden {
    [super setHidden:hidden || g_mode == Mode::off];
}

- (NSSize)sizeForMode {
    if (g_mode == Mode::compact) return NSMakeSize([self compactWidth], 28.0);
    // header + graph + 6 rows + divider + 2 footer lines
    const CGFloat height = kPad + 30.0 + 6.0 + kGraphHeight + 10.0 + 6 * kRowHeight +
                           9.0 + 2 * 14.0 + kPad - 2.0;
    return NSMakeSize(kFullWidth, height);
}

- (void)refresh {
    const NSSize size = [self sizeForMode];
    NSView* parent = self.superview;
    const CGFloat y = (parent == nil || parent.isFlipped)
                          ? kMargin
                          : NSHeight(parent.bounds) - kMargin - size.height;
    const NSRect frame = NSMakeRect(kMargin, y, size.width, size.height);
    if (!NSEqualRects(frame, self.frame)) self.frame = frame;
    self.needsDisplay = YES;
}

// --- Compact: one row ------------------------------------------------------------

- (NSArray<NSString*>*)compactFields {
    const Sample& s = g_sample;
    char text[64];
    NSMutableArray* fields = [NSMutableArray array];
    if (s.api != nullptr) [fields addObject:ns(s.api)];
    std::snprintf(text, sizeof text, "%.1f ms", s.frames.average_ms);
    [fields addObject:ns(text)];
    if (s.gpu_ms_per_frame > 0.0) {
        std::snprintf(text, sizeof text, "GPU %.1f ms", s.gpu_ms_per_frame);
        [fields addObject:ns(text)];
    }
    std::snprintf(text, sizeof text, "CPU %.0f%%", s.cpu_percent);
    [fields addObject:ns(text)];
    if (s.memory_bytes > 0) [fields addObject:ns(format_bytes(s.memory_bytes).c_str())];
    if (s.heat >= NSProcessInfoThermalStateSerious) [fields addObject:@"Mac hot"];
    return fields;
}

- (NSString*)compactRate {
    if (g_sample.frames.width == 0) return @"--";
    return [NSString stringWithFormat:@"%u%@", g_sample.frames.frames, shown_rate(g_sample)];
}

- (CGFloat)compactWidth {
    NSFont* big = mono(15, NSFontWeightBold);
    NSFont* small = mono(11.5, NSFontWeightMedium);
    CGFloat width = 10.0 + text_width([self compactRate], big) + 4.0 +
                    text_width(@"FPS", mono(10, NSFontWeightSemibold)) + 8.0 + 52.0;
    for (NSString* field in [self compactFields]) {
        width += 15.0 + text_width(field, small);
    }
    return std::ceil(width + 10.0);
}

- (void)drawCompact {
    const Sample& s = g_sample;
    NSFont* big = mono(15, NSFontWeightBold);
    NSFont* unit = mono(10, NSFontWeightSemibold);
    NSFont* small = mono(11.5, NSFontWeightMedium);
    NSColor* color = s.frames.width == 0 ? faint_color() : rate_color(s.frames.frames);
    CGFloat x = 10.0;
    x += draw_text([self compactRate], NSMakePoint(x, 4.5), big, color) + 4.0;
    x += draw_text(@"FPS", NSMakePoint(x, 9.5), unit, label_color()) + 8.0;

    const NSRect spark = NSMakeRect(x, 6.0, 52.0, 16.0);
    [rgba(255, 255, 255, 0.06) setFill];
    NSRectFill(spark);
    const float spark_scale = fps_plot_scale(s.intervals, s.interval_count);
    draw_fps_line(spark, s.intervals, s.interval_count, kSparkWindowMs, spark_scale, 1.25);
    x = NSMaxX(spark);

    for (NSString* field in [self compactFields]) {
        [rgba(255, 255, 255, 0.18) setFill];
        NSRectFill(NSMakeRect(x + 7.0, 8.0, 1.0, 12.0));
        x += 15.0;
        x += draw_text(field, NSMakePoint(x, 7.0), small, value_color());
    }
}

// --- Full HUD ----------------------------------------------------------------------

- (CGFloat)drawRow:(NSString*)label value:(NSString*)value y:(CGFloat)y
           meter:(double)percent {
    NSFont* label_font = [NSFont systemFontOfSize:11.5 weight:NSFontWeightMedium];
    NSFont* value_font = mono(12, NSFontWeightSemibold);
    draw_text(label, NSMakePoint(kPad, y), label_font, label_color());
    const CGFloat value_x = kPad + 62.0;
    const CGFloat width = draw_text(value, NSMakePoint(value_x, y), value_font, value_color());
    if (percent >= 0.0) {
        const CGFloat meter_x = value_x + std::max<CGFloat>(width + 10.0, 118.0);
        const NSRect track = NSMakeRect(meter_x, y + 6.0, kFullWidth - kPad - meter_x, 5.0);
        if (NSWidth(track) > 10.0) {
            NSBezierPath* back = [NSBezierPath bezierPathWithRoundedRect:track
                                                                 xRadius:2.5
                                                                 yRadius:2.5];
            [rgba(255, 255, 255, 0.10) setFill];
            [back fill];
            NSRect fill = track;
            fill.size.width = NSWidth(track) * std::clamp(percent, 0.0, 100.0) / 100.0;
            if (NSWidth(fill) > 0.5) {
                [load_color(percent) setFill];
                [[NSBezierPath bezierPathWithRoundedRect:fill xRadius:2.5 yRadius:2.5] fill];
            }
        }
    }
    return y + kRowHeight;
}

- (void)drawFull {
    const Sample& s = g_sample;
    const bool have_frames = s.frames.width != 0;
    char text[96];
    CGFloat y = kPad - 2.0;

    // Header: the frame rate, then average and worst frame time.
    NSFont* big = mono(28, NSFontWeightBold);
    NSColor* color = have_frames ? rate_color(s.frames.frames) : faint_color();
    NSString* rate = have_frames ? [NSString stringWithFormat:@"%u", s.frames.frames] : @"--";
    CGFloat rate_width = draw_text(rate, NSMakePoint(kPad, y), big, color);
    if (have_frames) {
        rate_width += draw_text(shown_rate(s), NSMakePoint(kPad + rate_width, y + 9.5),
                                mono(16, NSFontWeightSemibold), label_color());
    }
    draw_text(@"FPS", NSMakePoint(kPad + rate_width + 5.0, y + 14.0),
              mono(11, NSFontWeightSemibold), label_color());
    if (have_frames) {
        std::snprintf(text, sizeof text, "%.1f ms", s.frames.average_ms);
        draw_text_right(ns(text), NSMakePoint(kFullWidth - kPad, y + 2.0),
                        mono(13, NSFontWeightSemibold), value_color());
        std::snprintf(text, sizeof text, "worst %.1f ms", s.frames.worst_ms);
        draw_text_right(ns(text), NSMakePoint(kFullWidth - kPad, y + 18.0),
                        mono(10.5, NSFontWeightMedium), interval_color(
                            static_cast<float>(s.frames.worst_ms)));
    } else {
        draw_text_right(@"no frames yet", NSMakePoint(kFullWidth - kPad, y + 10.0),
                        mono(11, NSFontWeightMedium), faint_color());
    }
    y += 30.0 + 6.0;

    // FPS line: the last two seconds. 0 is the bottom; 60 is the default top.
    const NSRect graph = NSMakeRect(kPad, y, kFullWidth - 2 * kPad, kGraphHeight);
    [rgba(255, 255, 255, 0.05) setFill];
    NSBezierPath* graph_path = [NSBezierPath bezierPathWithRoundedRect:graph xRadius:4 yRadius:4];
    [graph_path fill];
    const NSRect plot = NSInsetRect(graph, 2.0, 2.0);
    const float scale_fps = fps_plot_scale(s.intervals, s.interval_count);
    [NSGraphicsContext saveGraphicsState];
    [graph_path addClip];
    for (const float guide : {60.0f, 30.0f}) {
        if (guide > scale_fps) continue;
        const CGFloat gy = fps_to_y(plot, guide, scale_fps);
        // The default top is the 60 edge itself, so it is labeled and not drawn again.
        if (gy > NSMinY(plot) + 0.5) {
            NSBezierPath* line = [NSBezierPath bezierPath];
            const CGFloat dash[] = {3.0, 3.0};
            [line setLineDash:dash count:2 phase:0];
            line.lineWidth = 1.0;
            [line moveToPoint:NSMakePoint(NSMinX(plot), gy)];
            [line lineToPoint:NSMakePoint(NSMaxX(plot), gy)];
            [rgba(255, 255, 255, 0.28) setStroke];
            [line stroke];
        }
        const CGFloat label_y =
            std::clamp(gy - 11.0, NSMinY(graph) + 1.0, NSMaxY(graph) - 11.0);
        draw_text(guide >= 60.0f ? @"60" : @"30",
                  NSMakePoint(NSMaxX(graph) - 18.0, label_y),
                  mono(9, NSFontWeightMedium), faint_color());
    }
    draw_fps_line(plot, s.intervals, s.interval_count, kGraphWindowMs, scale_fps, 1.5);
    [NSGraphicsContext restoreGraphicsState];
    y = NSMaxY(graph) + 10.0;

    // Rows.
    y = [self drawRow:@"API" value:s.api != nullptr ? ns(s.api) : @"--" y:y meter:-1.0];
    if (s.gpu_ms_per_frame > 0.0) {
        std::snprintf(text, sizeof text, "%.1f ms  %.0f%%", s.gpu_ms_per_frame,
                      s.gpu_percent);
        y = [self drawRow:@"GPU" value:ns(text) y:y meter:s.gpu_percent];
    } else {
        y = [self drawRow:@"GPU" value:@"idle" y:y meter:-1.0];
    }
    std::snprintf(text, sizeof text, "%.0f%%  of %u cores", s.cpu_percent, s.cpu_cores);
    y = [self drawRow:@"CPU" value:ns(text) y:y
                meter:s.cpu_cores > 0 ? s.cpu_percent / s.cpu_cores : -1.0];
    std::string memory = s.memory_bytes > 0 ? format_bytes(s.memory_bytes) : "--";
    if (s.gpu_memory_bytes > 0) memory += "  GPU " + format_bytes(s.gpu_memory_bytes);
    y = [self drawRow:@"Memory" value:ns(memory.c_str()) y:y meter:-1.0];
    if (have_frames) {
        std::snprintf(text, sizeof text, "%u × %u", s.frames.width, s.frames.height);
        y = [self drawRow:@"Frame" value:ns(text) y:y meter:-1.0];
    } else {
        y = [self drawRow:@"Frame" value:@"--" y:y meter:-1.0];
    }
    y = [self drawRow:@"Heat" value:heat_name(s.heat) y:y
                meter:s.heat < NSProcessInfoThermalStateSerious ? heat_percent(s.heat) : -1.0];

    // The host machine.
    y += 3.0;
    [rgba(255, 255, 255, 0.12) setFill];
    NSRectFill(NSMakeRect(kPad, y, kFullWidth - 2 * kPad, 1.0));
    y += 6.0;
    NSFont* footer = [NSFont systemFontOfSize:10.5 weight:NSFontWeightRegular];
    draw_text(host_line(0), NSMakePoint(kPad, y), footer, label_color());
    y += 14.0;
    NSString* second = [host_line(1) stringByAppendingString:@" · Vitreo"];
    draw_text(second, NSMakePoint(kPad, y), footer, faint_color());
}

- (void)drawRect:(NSRect)dirty {
    (void)dirty;
    if (g_mode == Mode::compact) {
        [self drawCompact];
    } else if (g_mode == Mode::full) {
        [self drawFull];
    }
}
@end

// --- The toggle, its menu items and the refresh timer --------------------------

@interface VtrPerfOverlayController : NSObject
+ (instancetype)shared;
- (void)setMode:(Mode)mode;
- (void)cycle:(id)sender;
- (void)choose:(id)sender;
- (void)tick:(NSTimer*)timer;
@end

@implementation VtrPerfOverlayController
+ (instancetype)shared {
    static VtrPerfOverlayController* controller = nil;
    if (controller == nil) controller = [[VtrPerfOverlayController alloc] init];
    return controller;
}

- (void)setMode:(Mode)mode {
    g_mode = mode;
    remember_mode(mode);
    [self tick:nil];
}

- (void)cycle:(id)sender {
    (void)sender;
    [self setMode:static_cast<Mode>((static_cast<int>(g_mode) + 1) % 3)];
}

- (void)choose:(id)sender {
    [self setMode:static_cast<Mode>([(NSMenuItem*)sender tag])];
}

- (BOOL)validateMenuItem:(NSMenuItem*)item {
    if (item.action == @selector(choose:)) {
        item.state = item.tag == static_cast<NSInteger>(g_mode) ? NSControlStateValueOn
                                                                : NSControlStateValueOff;
    }
    return YES;
}

- (void)tick:(NSTimer*)timer {
    (void)timer;
    const bool shown = g_mode != Mode::off;
    vitreo::graphics::set_gpu_busy_wanted(shown);
    if (shown) take_sample();
    for (NSWindow* window in [NSApp windows]) {
        for (NSView* view in [[window contentView] subviews]) {
            if (![view isKindOfClass:[VtrPerfOverlayView class]]) continue;
            if (view.hidden == shown) view.hidden = !shown;
            if (shown) [(VtrPerfOverlayView*)view refresh];
        }
    }
}
@end

// --- C entry points -----------------------------------------------------------

void vtr_perf_overlay_attach(void* content_view) {
    static bool initialized = false;
    if (!initialized) {
        initialized = true;
        g_mode = initial_mode();
    }
    NSView* content = (__bridge NSView*)content_view;
    if (content == nil) return;
    for (NSView* view in [content subviews]) {
        if ([view isKindOfClass:[VtrPerfOverlayView class]]) return;
    }
    VtrPerfOverlayView* view =
        [[VtrPerfOverlayView alloc] initWithFrame:NSMakeRect(kMargin, kMargin, 10, 10)];
    view.autoresizingMask = content.isFlipped
                                ? (NSViewMaxXMargin | NSViewMaxYMargin)
                                : (NSViewMaxXMargin | NSViewMinYMargin);
    view.hidden = g_mode == Mode::off;
    [content addSubview:view positioned:NSWindowAbove relativeTo:nil];
    [view release];
    if (g_timer == nil) {
        g_timer = [[NSTimer timerWithTimeInterval:kRefreshS
                                           target:[VtrPerfOverlayController shared]
                                         selector:@selector(tick:)
                                         userInfo:nil
                                          repeats:YES] retain];
        g_timer.tolerance = kRefreshS / 4;
        [[NSRunLoop mainRunLoop] addTimer:g_timer forMode:NSRunLoopCommonModes];
    }
    [[VtrPerfOverlayController shared] tick:nil];
}

bool vtr_perf_overlay_consume_key_event(void* ns_event) {
    NSEvent* event = (__bridge NSEvent*)ns_event;
    if (event == nil) return false;
    if (event.type == NSEventTypeKeyUp) {
        if (g_swallow_key_up && event.keyCode == kKeyCodeP) {
            g_swallow_key_up = false;
            return true;
        }
        return false;
    }
    if (event.type != NSEventTypeKeyDown || event.keyCode != kKeyCodeP) return false;
    const NSEventModifierFlags mods =
        event.modifierFlags & NSEventModifierFlagDeviceIndependentFlagsMask &
        (NSEventModifierFlagShift | NSEventModifierFlagControl |
         NSEventModifierFlagOption | NSEventModifierFlagCommand);
    if (mods != (NSEventModifierFlagOption | NSEventModifierFlagCommand)) return false;
    g_swallow_key_up = true;
    if (!event.isARepeat) [[VtrPerfOverlayController shared] cycle:nil];
    return true;
}

void vtr_perf_overlay_add_menu_item(void* view_menu) {
    NSMenu* menu = (__bridge NSMenu*)view_menu;
    if (menu == nil) return;
    VtrPerfOverlayController* controller = [VtrPerfOverlayController shared];
    for (NSMenuItem* item in [menu itemArray]) {
        if (item.submenu != nil && item.submenu.itemArray.count > 0 &&
            item.submenu.itemArray[0].target == controller) {
            return;
        }
    }
    NSMenu* submenu = [[NSMenu alloc] initWithTitle:@"Performance Overlay"];
    const struct {
        NSString* title;
        Mode mode;
    } choices[] = {{@"Off", Mode::off}, {@"Compact", Mode::compact}, {@"Full", Mode::full}};
    for (const auto& choice : choices) {
        NSMenuItem* item = [[NSMenuItem alloc] initWithTitle:choice.title
                                                      action:@selector(choose:)
                                               keyEquivalent:@""];
        item.target = controller;
        item.tag = static_cast<NSInteger>(choice.mode);
        [submenu addItem:item];
        [item release];
    }
    [submenu addItem:[NSMenuItem separatorItem]];
    // The event pump consumes ⌥⌘P before AppKit sees it; the equivalent
    // here only shows the shortcut.
    NSMenuItem* cycle = [[NSMenuItem alloc] initWithTitle:@"Next Overlay Mode"
                                                   action:@selector(cycle:)
                                            keyEquivalent:@"p"];
    cycle.keyEquivalentModifierMask = NSEventModifierFlagOption | NSEventModifierFlagCommand;
    cycle.target = controller;
    [submenu addItem:cycle];
    [cycle release];

    NSMenuItem* parent = [[NSMenuItem alloc] initWithTitle:@"Performance Overlay"
                                                    action:nil
                                             keyEquivalent:@""];
    parent.submenu = submenu;
    [submenu release];
    [menu insertItem:parent atIndex:0];
    [parent release];
}
