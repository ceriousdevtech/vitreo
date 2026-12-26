// SPDX-License-Identifier: LGPL-2.1-only
//
// IVideoDecoder on VTDecompressionSession.
//
// Contract sources: Apple VideoToolbox (VTDecompressionSessionCreate,
// VTDecompressionSessionDecodeFrame with
// kVTDecodeFrame_EnableAsynchronousDecompression / _1xRealTimePlayback,
// VTDecompressionSessionCanAcceptFormatDescription,
// VTDecompressionSessionFinishDelayedFrames,
// VTDecompressionSessionWaitForAsynchronousFrames,
// VTDecompressionSessionInvalidate, kVTVideoDecoderBadDataErr,
// kVTInvalidSessionErr), CoreMedia (CMVideoFormatDescriptionCreateFrom
// H264/HEVCParameterSets, CMBlockBufferCreateWithMemoryBlock,
// CMSampleBufferCreateReady), CoreVideo (CVPixelBufferLockBaseAddress,
// plane accessors), and the H.264 / HEVC parsers of media/codec for the
// structure VideoToolbox does not report: slice -> PPS -> SPS activation
// (H.264 7.4.1.2.1, HEVC 7.4.2.4.2), random-access points (H.264 IDR,
// HEVC IRAP with RASL skipping, 8.1), and output order (C.4.5.3 bumping:
// VideoToolbox returns pictures in decode order; they are reordered here
// by PTS with the SPS's reorder depth, and every IDR / BLA starts a new
// generation whose pictures follow all earlier ones). Input without a
// presentation time is ordered by picture order count instead (H.264 8.2.1,
// HEVC 8.3.1, media/codec/picture_order); an H.264 picture with
// memory_management_control_operation 5 also starts a generation (C.4.4:
// every earlier picture is output before it).
//
// Threading: decode / drain / flush run on one caller thread at a time and
// own the session; m_mu guards the picture queue, shared with the VT
// callback thread and with next_output on another caller thread. No lock is
// held while calling VTDecompressionSessionWaitForAsynchronousFrames.

#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <VideoToolbox/VideoToolbox.h>

#include "media/apple/vt_video_decoder.hpp"
#include "media/codec/annexb.hpp"
#include "media/codec/h264_ps.hpp"
#include "media/codec/hevc_ps.hpp"
#include "media/codec/picture_order.hpp"
#include "media/contracts/video_decoder.hpp"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <unordered_map>

namespace vitreo::media {

namespace apple {
namespace {
std::atomic<u64> g_late_callbacks{0};
std::atomic<u64> g_cpu_locks{0};
void note_vt_cpu_lock() { g_cpu_locks.fetch_add(1, std::memory_order_relaxed); }
}  // namespace
u64 vt_late_callbacks() { return g_late_callbacks.load(); }
u64 vt_cpu_locks() { return g_cpu_locks.load(); }
}  // namespace apple

namespace {

using namespace codec;

constexpr int32_t kTimescale = 10'000'000;  // 100 ns units

class VtImage final : public DecodedImage {
public:
    // Geometry and the surface come from the pixel buffer without a CPU
    // lock; the base address is locked on the first plane() (the D3D11 path
    // hands the IOSurface to the GPU and never reads it on the CPU) and
    // stays locked until the image dies.
    explicit VtImage(CVPixelBufferRef pb) : m_pb(CVPixelBufferRetain(pb)) {
        const OSType f = CVPixelBufferGetPixelFormatType(m_pb);
        m_bps = (f == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange ||
                 f == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange)
                    ? 2
                    : 1;
        const usize n = CVPixelBufferGetPlaneCount(m_pb);
        for (usize i = 0; i < 2 && i < n; ++i)
            m_pitch[i] = static_cast<u32>(CVPixelBufferGetBytesPerRowOfPlane(m_pb, i));
        m_width = static_cast<u32>(CVPixelBufferGetWidthOfPlane(m_pb, 0));
        m_height = static_cast<u32>(CVPixelBufferGetHeightOfPlane(m_pb, 0));
        size_t left = 0, right = 0, top = 0, bottom = 0;
        CVPixelBufferGetExtendedPixels(m_pb, &left, &right, &top, &bottom);
        m_extent_w = m_width + static_cast<u32>(right);
        m_extent_h = m_height + static_cast<u32>(bottom);
        m_surface = CVPixelBufferGetIOSurface(m_pb);
        if (m_surface) m_surface_id = IOSurfaceGetID(m_surface);
    }
    ~VtImage() override {
        if (m_locked.load(std::memory_order_acquire)) CVPixelBufferUnlockBaseAddress(m_pb, kCVPixelBufferLock_ReadOnly);
        CVPixelBufferRelease(m_pb);
    }
    const u8* plane(u32 i) const override {
        if (i >= 2) return nullptr;
        std::call_once(m_lock_once, [this] {
            CVPixelBufferLockBaseAddress(m_pb, kCVPixelBufferLock_ReadOnly);
            apple::note_vt_cpu_lock();
            const usize n = CVPixelBufferGetPlaneCount(m_pb);
            for (usize p = 0; p < 2 && p < n; ++p)
                m_plane[p] = static_cast<const u8*>(CVPixelBufferGetBaseAddressOfPlane(m_pb, p));
            m_locked.store(true, std::memory_order_release);
        });
        return m_plane[i];
    }
    u32 pitch(u32 i) const override { return i < 2 ? m_pitch[i] : 0; }
    u32 width() const override { return m_width; }
    u32 height() const override { return m_height; }
    u8 bytes_per_sample() const override { return m_bps; }
    void* native_surface() const override { return m_surface; }
    u64 surface_id() const override { return m_surface_id; }
    u32 surface_extent_width() const override { return m_extent_w; }
    u32 surface_extent_height() const override { return m_extent_h; }

private:
    CVPixelBufferRef m_pb;
    IOSurfaceRef m_surface{nullptr};  // owned by m_pb
    u64 m_surface_id{0};
    mutable std::once_flag m_lock_once;
    mutable std::atomic<bool> m_locked{false};
    mutable const u8* m_plane[2]{};
    u32 m_pitch[2]{};
    u32 m_width{0}, m_height{0}, m_extent_w{0}, m_extent_h{0};
    u8 m_bps{1};
};

struct QueueKey {
    u64 generation;
    i64 pts;
    u64 seq;
    bool operator<(const QueueKey& o) const {
        if (generation != o.generation) return generation < o.generation;
        if (pts != o.pts) return pts < o.pts;
        return seq < o.seq;
    }
};

struct Entry {
    DecodedPicture pic;
    bool ready{false};
    bool opens_generation{false};  // the IDR / format change that started its generation
};

class VtVideoDecoder final : public IVideoDecoder {
public:
    explicit VtVideoDecoder(VideoCodec codec) : m_codec(codec) {
        std::lock_guard<std::mutex> lock(live_mu());
        m_id = ++next_id();
        live()[m_id] = this;
    }

    // Teardown relies on VideoToolbox's guarantee: after
    // VTDecompressionSessionWaitForAsynchronousFrames returns every frame the
    // session owes has been delivered, and after
    // VTDecompressionSessionInvalidate the session makes no further output
    // callback. destroy_session() does both before any member is freed. As a
    // defensive guard that never reads freed memory, the callback's refcon is
    // this decoder's id in a process-wide live table (not the object
    // address): a callback that arrived after the id is removed finds nothing
    // and is only counted (vt_late_callbacks).
    ~VtVideoDecoder() override {
        destroy_session();
        std::lock_guard<std::mutex> lock(live_mu());
        live().erase(m_id);
    }

    void set_low_latency(bool on) override {
        m_low_latency = on;
        std::lock_guard<std::mutex> lock(m_mu);
        m_depth = current_depth();
    }

    void set_out_of_band_parameter_sets(std::span<const u8> annexb) override {
        for (auto nal : split_annexb(annexb)) store_parameter_set(nal);
    }

    DecodeStatus decode(const VideoInput& in) override;

    std::optional<DecodedPicture> next_output(bool wait) override {
        std::unique_lock<std::mutex> lock(m_mu);
        for (;;) {
            if (!m_front.empty()) {
                DecodedPicture p = std::move(m_front.front());
                m_front.pop_front();
                return p;
            }
            if (!due_locked()) return std::nullopt;
            auto it = m_entries.begin();
            if (it->second.ready) {
                DecodedPicture p = std::move(it->second.pic);
                m_out_gen = it->first.generation;
                if (p.has_pts && p.has_duration && p.duration > 0) m_next_pts = p.pts + p.duration;
                else m_next_pts.reset();
                m_seq_to_key.erase(it->first.seq);
                m_entries.erase(it);
                return p;
            }
            if (!wait) return std::nullopt;
            m_cv.wait(lock);
        }
    }

    bool output_due() const override {
        std::lock_guard<std::mutex> lock(m_mu);
        return !m_front.empty() || due_locked();
    }

    usize held() const override {
        std::lock_guard<std::mutex> lock(m_mu);
        return m_front.size() + m_entries.size();
    }

    void push_front(DecodedPicture p) override {
        std::lock_guard<std::mutex> lock(m_mu);
        m_front.push_front(std::move(p));
    }

    void drain() override {
        if (m_session) {
            VTDecompressionSessionFinishDelayedFrames(m_session);
        }
        std::lock_guard<std::mutex> lock(m_mu);
        ++m_generation;  // every submitted picture is now due
        m_need_random_access = true;
        m_cv.notify_all();
    }

    void flush() override {
        if (m_session) VTDecompressionSessionWaitForAsynchronousFrames(m_session);
        std::lock_guard<std::mutex> lock(m_mu);
        m_entries.clear();
        m_seq_to_key.clear();
        m_front.clear();
        m_next_pts.reset();
        m_out_gen = ~u64{0};
        ++m_generation;
        m_need_random_access = true;
        m_cv.notify_all();
    }

    std::string unsupported_reason() const override { return m_unsupported; }

    // VT output callback (VT thread).
    static void on_output(void* ref, void* frame_ref, OSStatus status, VTDecodeInfoFlags flags, CVImageBufferRef img,
                          CMTime, CMTime) {
        // The live-table lock is held for the whole callback so the
        // destructor cannot erase the id (and free the object) mid-callback.
        std::lock_guard<std::mutex> live_lock(live_mu());
        auto found = live().find(static_cast<u64>(reinterpret_cast<uintptr_t>(ref)));
        if (found == live().end()) {
            ++apple::g_late_callbacks;
            return;
        }
        VtVideoDecoder* self = found->second;
        const u64 seq = reinterpret_cast<uintptr_t>(frame_ref);
        std::lock_guard<std::mutex> lock(self->m_mu);
        if (status == kVTInvalidSessionErr) self->m_session_lost = true;
        auto k = self->m_seq_to_key.find(seq);
        if (k == self->m_seq_to_key.end()) return;  // flushed
        auto it = self->m_entries.find(k->second);
        if (img && (status == noErr || status == kVTVideoDecoderBadDataErr)) {
            it->second.pic.image = std::make_shared<VtImage>(img);
            it->second.pic.corrupt = status != noErr || (flags & kVTDecodeInfo_FrameDropped) != 0;
            it->second.ready = true;
        } else {
            // No image: the input is dropped.
            ++self->m_dropped;
            self->m_entries.erase(it);
            self->m_seq_to_key.erase(k);
        }
        self->m_cv.notify_all();
    }

private:
    bool hevc() const { return m_codec == VideoCodec::Hevc; }

    u32 current_depth() const {
        if (m_low_latency) return 0;
        return m_active_depth;
    }

    // Output order (C.4.5.3) by PTS within a generation, with two cases in
    // which the next picture in output order is known before the reorder
    // window fills: an H.264 IDR is the first picture of its generation in
    // output order (8.2.1: every later picture has a greater picture order
    // count), and a picture whose PTS continues the last output picture's
    // PTS + duration can have no picture before it. Without these, a stream
    // without VUI bitstream_restriction waits for MaxDpbFrames (up to 16)
    // pictures, while the Windows H.264 decoder refuses input after 9 held
    // pictures (mf_m3_decoder_probe "== Queue depth") and outputs as it
    // decodes (mf_video_mft_probe "H264 default: fed=24 first_notaccepting=-1").
    bool due_locked() const {
        if (m_entries.empty()) return false;
        const auto& [key, e] = *m_entries.begin();
        if (key.generation < m_generation) return true;
        if (m_entries.size() > m_depth) return true;
        if (!hevc() && e.opens_generation && key.generation != m_out_gen) return true;
        return key.generation == m_out_gen && m_next_pts && e.pic.has_pts && e.pic.pts == *m_next_pts;
    }

    void store_parameter_set(std::span<const u8> nal) {
        if (hevc()) {
            const u8 t = hevc_nal_type(nal);
            if (t == 32) {
                if (auto id = parse_hevc_vps_id(nal)) m_vps[*id].assign(nal.begin(), nal.end());
            } else if (t == 33) {
                if (auto s = parse_hevc_sps(nal)) {
                    m_sps[s->id].assign(nal.begin(), nal.end());
                    m_hevc_sps[s->id] = *s;
                }
            } else if (t == 34) {
                if (auto p = parse_hevc_pps_ids(nal)) {
                    m_pps[p->pps_id].assign(nal.begin(), nal.end());
                    m_pps_sps[p->pps_id] = p->sps_id;
                    if (auto full = parse_hevc_pps(nal)) m_hevc_pps[p->pps_id] = *full;
                    else m_hevc_pps.erase(p->pps_id);
                }
            }
        } else {
            const u8 t = h264_nal_type(nal);
            if (t == 7) {
                if (auto s = parse_h264_sps(nal)) {
                    m_sps[s->id].assign(nal.begin(), nal.end());
                    m_h264_sps[s->id] = *s;
                }
            } else if (t == 8) {
                if (auto p = parse_h264_pps_ids(nal)) {
                    m_pps[p->pps_id].assign(nal.begin(), nal.end());
                    m_pps_sps[p->pps_id] = p->sps_id;
                    if (auto full = parse_h264_pps(nal)) m_h264_pps[p->pps_id] = *full;
                    else m_h264_pps.erase(p->pps_id);
                }
            }
        }
    }

    bool is_parameter_set(u8 t) const { return hevc() ? (t >= 32 && t <= 34) : (t == 7 || t == 8); }
    bool is_vcl(u8 t) const { return hevc() ? t <= 31 : (t >= 1 && t <= 5); }
    bool is_aud(u8 t) const { return hevc() ? t == 35 : t == 9; }
    // end_of_seq / end_of_stream (H.264 10, 11; HEVC 36, 37).
    bool is_end_of_sequence(u8 t) const { return hevc() ? (t == 36 || t == 37) : (t == 10 || t == 11); }

    // PicOrderCnt of the picture whose first VCL NAL is nal (state advanced
    // in decoding order); nullopt when its slice header does not parse.
    std::optional<i64> picture_order(std::span<const u8> nal, u32 pps_id, u32 sps_id, bool no_rasl_output,
                                     bool& mmco5) {
        mmco5 = false;
        if (hevc()) {
            auto p = m_hevc_pps.find(pps_id);
            if (p == m_hevc_pps.end()) return std::nullopt;
            const HevcSps& sps = m_hevc_sps.at(sps_id);
            auto s = parse_hevc_slice_order(nal, sps, p->second);
            if (!s) return std::nullopt;
            return m_hevc_poc.next(sps, *s, no_rasl_output);
        }
        auto p = m_h264_pps.find(pps_id);
        if (p == m_h264_pps.end()) return std::nullopt;
        const H264Sps& sps = m_h264_sps.at(sps_id);
        auto s = parse_h264_slice_order(nal, sps, p->second);
        if (!s) return std::nullopt;
        mmco5 = s->mmco5;
        return m_h264_poc.next(sps, *s);
    }

    // pic_parameter_set_id of a slice (H.264 7.3.3, HEVC 7.3.6.1).
    std::optional<u32> slice_pps(std::span<const u8> nal) const {
        const auto r = rbsp_of(nal.subspan(0, std::min<usize>(nal.size(), 32)));
        if (hevc()) {
            BitReader b(r, 16);
            b.u(1);  // first_slice_segment_in_pic_flag
            if (hevc_is_irap(hevc_nal_type(nal))) b.u(1);  // no_output_of_prior_pics_flag
            const u32 id = b.ue();
            if (b.overrun() || id > 63) return std::nullopt;
            return id;
        }
        BitReader b(r, 8);
        b.ue();  // first_mb_in_slice
        b.ue();  // slice_type
        const u32 id = b.ue();
        if (b.overrun() || id > 255) return std::nullopt;
        return id;
    }

    void destroy_session() {
        if (m_session) {
            // Every frame VT owes is delivered (or failed) before Invalidate;
            // no callback can follow it.
            VTDecompressionSessionWaitForAsynchronousFrames(m_session);
            VTDecompressionSessionInvalidate(m_session);
            CFRelease(m_session);
            m_session = nullptr;
        }
        if (m_format) {
            CFRelease(m_format);
            m_format = nullptr;
        }
    }

    bool create_session(CMFormatDescriptionRef fmt, const PictureFormat& pf) {
        OSType pixel = pf.bit_depth > 8 ? (pf.color.full_range ? kCVPixelFormatType_420YpCbCr10BiPlanarFullRange
                                                               : kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange)
                                        : (pf.color.full_range ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
                                                               : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
        NSDictionary* spec = @{(id)kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder : @YES};
        NSDictionary* dst = @{
            (id)kCVPixelBufferPixelFormatTypeKey : @(pixel),
            (id)kCVPixelBufferIOSurfacePropertiesKey : @{},
            (id)kCVPixelBufferMetalCompatibilityKey : @YES,
        };
        VTDecompressionOutputCallbackRecord cb = {&VtVideoDecoder::on_output,
                                                  reinterpret_cast<void*>(static_cast<uintptr_t>(m_id))};
        VTDecompressionSessionRef s = nullptr;
        OSStatus st = VTDecompressionSessionCreate(nullptr, fmt, (__bridge CFDictionaryRef)spec,
                                                   (__bridge CFDictionaryRef)dst, &cb, &s);
        if (st != noErr) {
            m_unsupported = "VTDecompressionSessionCreate " + std::to_string(st) + " " +
                            std::to_string(pf.coded_width) + "x" + std::to_string(pf.coded_height);
            return false;
        }
        m_session = s;
        return true;
    }

    const VideoCodec m_codec;
    bool m_low_latency{false};
    std::map<u32, std::vector<u8>> m_vps, m_sps, m_pps;
    std::map<u32, u32> m_pps_sps;
    std::map<u32, H264Sps> m_h264_sps;
    std::map<u32, HevcSps> m_hevc_sps;
    std::map<u32, H264Pps> m_h264_pps;
    std::map<u32, HevcPps> m_hevc_pps;
    H264PocState m_h264_poc;
    HevcPocState m_hevc_poc;
    bool m_after_end_of_sequence{false};

    VTDecompressionSessionRef m_session{nullptr};
    CMFormatDescriptionRef m_format{nullptr};
    std::optional<PictureFormat> m_active_format;
    u32 m_active_depth{0};
    bool m_skip_rasl{false};
    std::string m_unsupported;

    mutable std::mutex m_mu;
    std::condition_variable m_cv;
    std::map<QueueKey, Entry> m_entries;
    std::unordered_map<u64, QueueKey> m_seq_to_key;
    std::deque<DecodedPicture> m_front;
    u64 m_generation{0};
    u64 m_out_gen{~u64{0}};          // generation of the last picture output
    std::optional<i64> m_next_pts;   // its PTS + duration
    u32 m_depth{0};
    u64 m_seq{0};
    i64 m_last_key_pts{0};
    u64 m_dropped{0};
    bool m_need_random_access{true};
    std::atomic<bool> m_session_lost{false};
    u64 m_id{0};

    static std::mutex& live_mu() {
        static std::mutex mu;
        return mu;
    }
    static std::unordered_map<u64, VtVideoDecoder*>& live() {
        static std::unordered_map<u64, VtVideoDecoder*> map;
        return map;
    }
    static u64& next_id() {
        static u64 id = 0;
        return id;
    }
};

DecodeStatus VtVideoDecoder::decode(const VideoInput& in) {
    std::vector<std::span<const u8>> vcl;
    std::vector<std::span<const u8>> other;
    bool any = false;
    bool end_of_sequence = false;  // in this AU, after its picture (7.4.1.2.3 / 7.4.2.4.4)
    for (auto nal : split_annexb(in.annexb)) {
        any = true;
        const u8 t = hevc() ? hevc_nal_type(nal) : h264_nal_type(nal);
        if (is_parameter_set(t)) {
            store_parameter_set(nal);
            continue;
        }
        if (is_aud(t)) continue;
        if (is_end_of_sequence(t)) {
            end_of_sequence = true;
            continue;
        }
        if (is_vcl(t)) vcl.push_back(nal);
        other.push_back(nal);  // slices and SEI, in order
    }
    if (!any || vcl.empty()) {
        if (end_of_sequence) m_after_end_of_sequence = true;
        return DecodeStatus::BadData;
    }
    const u8 first_type = hevc() ? hevc_nal_type(vcl[0]) : h264_nal_type(vcl[0]);
    const bool random_access = hevc() ? hevc_is_irap(first_type) : h264_is_idr(first_type);
    // HEVC: IDR (19, 20) and BLA (16..18) start a new coded video sequence,
    // and so does a CRA after an end of sequence (NoRaslOutputFlag 1, 8.1.3).
    const bool after_eos = m_after_end_of_sequence;
    m_after_end_of_sequence = end_of_sequence;
    const bool new_sequence = hevc() ? ((first_type >= 16 && first_type <= 20) || (first_type == 21 && after_eos))
                                     : h264_is_idr(first_type);

    if (m_session_lost.exchange(false)) {
        // kVTInvalidSessionErr: recreate at the next random-access point.
        destroy_session();
        m_active_format.reset();
        std::lock_guard<std::mutex> lock(m_mu);
        m_need_random_access = true;
    }
    bool need_ra = false;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        need_ra = m_need_random_access;
    }
    if (need_ra && !random_access) return DecodeStatus::SkippedUntilRandomAccess;
    if (hevc()) {
        if (random_access) {
            // 8.1.3: RASL pictures of a CRA that starts decoding (or of any
            // BLA) are not output.
            m_skip_rasl = (need_ra || after_eos) ? (first_type == 21 || first_type <= 18) : (first_type <= 18);
        } else if ((first_type == 8 || first_type == 9) && m_skip_rasl) {
            return DecodeStatus::SkippedUntilRandomAccess;
        }
    }

    // Activation: slice -> PPS -> SPS (-> VPS).
    auto pps_id = slice_pps(vcl[0]);
    if (!pps_id) return DecodeStatus::BadData;
    auto ps = m_pps_sps.find(*pps_id);
    if (ps == m_pps_sps.end() || !m_sps.count(ps->second)) return DecodeStatus::NoParameterSets;
    const u32 sps_id = ps->second;
    PictureFormat pf;
    u32 depth = 0, max_dpb_frames = 0;
    std::vector<const std::vector<u8>*> sets;
    if (hevc()) {
        const HevcSps& s = m_hevc_sps.at(sps_id);
        if (!m_vps.count(s.vps_id)) return DecodeStatus::NoParameterSets;
        pf = hevc_picture_format(s);
        depth = hevc_reorder_depth(s, false);
        sets.push_back(&m_vps.at(s.vps_id));
    } else {
        const H264Sps& s = m_h264_sps.at(sps_id);
        pf = h264_picture_format(s);
        depth = h264_reorder_depth(s, false);
        max_dpb_frames = h264_max_dpb_frames(s);
    }
    // Picture order count, advanced for every decoded picture; it orders
    // the pictures of input without presentation times.
    bool mmco5 = false;
    const bool no_rasl_output = hevc() && random_access && (first_type != 21 || need_ra || after_eos);
    const std::optional<i64> poc = picture_order(vcl[0], *pps_id, sps_id, no_rasl_output, mmco5);
    sets.push_back(&m_sps.at(sps_id));
    for (const auto& [id, bytes] : m_pps)
        if (m_pps_sps[id] == sps_id) sets.push_back(&bytes);

    std::vector<const uint8_t*> ptrs;
    std::vector<size_t> sizes;
    for (auto* v : sets) {
        ptrs.push_back(v->data());
        sizes.push_back(v->size());
    }
    CMFormatDescriptionRef fmt = nullptr;
    OSStatus st = hevc() ? CMVideoFormatDescriptionCreateFromHEVCParameterSets(nullptr, ptrs.size(), ptrs.data(),
                                                                               sizes.data(), 4, nullptr, &fmt)
                         : CMVideoFormatDescriptionCreateFromH264ParameterSets(nullptr, ptrs.size(), ptrs.data(),
                                                                               sizes.data(), 4, &fmt);
    if (st != noErr) return DecodeStatus::BadData;
    if (!m_format || !CMFormatDescriptionEqual(m_format, fmt)) {
        const bool same_picture = m_active_format && *m_active_format == pf;
        if (m_session && same_picture && VTDecompressionSessionCanAcceptFormatDescription(m_session, fmt)) {
            CFRelease(m_format);
            m_format = fmt;
        } else {
            if (m_session) VTDecompressionSessionFinishDelayedFrames(m_session);
            destroy_session();
            if (!create_session(fmt, pf)) {
                CFRelease(fmt);
                return DecodeStatus::Unsupported;
            }
            m_format = fmt;
        }
    } else {
        CFRelease(fmt);
    }
    const bool format_changed = !m_active_format || *m_active_format != pf;
    m_active_format = pf;
    m_active_depth = depth;

    // Length-prefixed sample (ISO/IEC 14496-15, 4-byte lengths).
    usize total = 0;
    for (auto n : other) total += 4 + n.size();
    CMBlockBufferRef bb = nullptr;
    st = CMBlockBufferCreateWithMemoryBlock(nullptr, nullptr, total, nullptr, nullptr, 0, total,
                                            kCMBlockBufferAssureMemoryNowFlag, &bb);
    if (st != noErr) return DecodeStatus::BadData;
    {
        std::vector<u8> avcc;
        avcc.reserve(total);
        for (auto n : other) {
            const u32 len = static_cast<u32>(n.size());
            avcc.push_back(static_cast<u8>(len >> 24));
            avcc.push_back(static_cast<u8>(len >> 16));
            avcc.push_back(static_cast<u8>(len >> 8));
            avcc.push_back(static_cast<u8>(len));
            avcc.insert(avcc.end(), n.begin(), n.end());
        }
        CMBlockBufferReplaceDataBytes(avcc.data(), bb, 0, total);
    }
    CMSampleTimingInfo ti;
    ti.duration = in.has_duration ? CMTimeMake(in.duration, kTimescale) : kCMTimeInvalid;
    ti.presentationTimeStamp = in.has_pts ? CMTimeMake(in.pts, kTimescale) : kCMTimeInvalid;
    ti.decodeTimeStamp = in.has_dts ? CMTimeMake(in.dts, kTimescale) : kCMTimeInvalid;
    size_t sample_size = total;
    CMSampleBufferRef sb = nullptr;
    st = CMSampleBufferCreateReady(nullptr, bb, m_format, 1, 1, &ti, 1, &sample_size, &sb);
    CFRelease(bb);
    if (st != noErr) return DecodeStatus::BadData;

    u64 seq = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        const bool opens = format_changed || new_sequence;
        if (opens || mmco5) ++m_generation;
        m_need_random_access = false;
        m_depth = current_depth();
        seq = ++m_seq;
        const i64 key_pts = in.has_pts ? in.pts : (poc ? *poc : m_last_key_pts);
        m_last_key_pts = key_pts;
        QueueKey key{m_generation, key_pts, seq};
        Entry e;
        e.pic.pts = in.pts;
        e.pic.has_pts = in.has_pts;
        e.pic.duration = in.duration;
        e.pic.has_duration = in.has_duration;
        e.pic.input_index = in.index;
        e.pic.format = pf;
        e.pic.max_dpb_frames = max_dpb_frames;
        e.opens_generation = opens;
        m_entries.emplace(key, std::move(e));
        m_seq_to_key.emplace(seq, key);
    }
    VTDecodeFrameFlags flags = kVTDecodeFrame_EnableAsynchronousDecompression;
    if (!m_low_latency) flags |= kVTDecodeFrame_1xRealTimePlayback;
    VTDecodeInfoFlags info = 0;
    st = VTDecompressionSessionDecodeFrame(m_session, sb, flags, reinterpret_cast<void*>(static_cast<uintptr_t>(seq)),
                                           &info);
    CFRelease(sb);
    if (st != noErr) {
        // A synchronous failure: the frame will not be delivered.
        std::lock_guard<std::mutex> lock(m_mu);
        auto k = m_seq_to_key.find(seq);
        if (k != m_seq_to_key.end()) {
            m_entries.erase(k->second);
            m_seq_to_key.erase(k);
        }
        if (st == kVTInvalidSessionErr) {
            m_session_lost = true;
            m_need_random_access = true;
        }
        m_cv.notify_all();
        return DecodeStatus::BadData;
    }
    return DecodeStatus::Accepted;
}

}  // namespace

std::unique_ptr<IVideoDecoder> create_video_decoder(VideoCodec codec) {
    return std::make_unique<VtVideoDecoder>(codec);
}

bool video_decoder_available(VideoCodec codec, u8 bit_depth) {
    // macOS ships software decoders for H.264 8-bit and HEVC Main / Main 10
    // next to the hardware ones (VTIsHardwareDecodeSupported only reports
    // the latter); VideoToolbox has no H.264 High 10 decoder.
    if (codec == VideoCodec::H264) return bit_depth == 8;
    return bit_depth == 8 || bit_depth == 10;
}

}  // namespace vitreo::media
