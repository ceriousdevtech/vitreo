// Media-type helpers, IMFAudioMediaType / IMFVideoMediaType and
// IMFMediaType::GetRepresentation. Each test re-runs the probe's own
// procedure (tools/oracle_probe/mf_platform_probe.c probe_audio_helpers /
// probe_video_helpers / probe_am / probe_compare, and mf_m1_types_probe.c) on
// Vitreo's objects and prints every row in the probe's format, then the whole
// section is compared line by line with the recording of the same bitness
// (mf_platform_probe{64,32}.expected sections "Media type helpers audio",
// "Media type helpers video", "AM media types", "Compare and frame rate";
// mf_m1_types_probe{64,32}.expected, every section).
#include "mf_platform_fixture.hpp"
#include "mf_oracle_replay.hpp"

#include "winapi/media/mfplat/mf_guids.hpp"
#include "winapi/media/mfplat/mf_media_type_helpers.hpp"

#include <cstdarg>
#include <cstdio>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;
using namespace vitreo::winapi::mfguid;

namespace {

// Probe-private GUIDs (tools/oracle_probe/mf_m1_types_probe.c).
constexpr MfGuid P_SUB = mf_guid(0x5e5e0001, 0x2222, 0x4b4b, 0x8c, 0x8c, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0x01);
constexpr MfGuid P_FMT = mf_guid(0x5e5e0002, 0x2222, 0x4b4b, 0x8c, 0x8c, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0x02);
constexpr MfGuid P_MAJ = mf_guid(0x5e5e0003, 0x2222, 0x4b4b, 0x8c, 0x8c, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0x03);
constexpr MfGuid V_GUID = mf_guid(0x5e5e5e5e, 0x2222, 0x4b4b, 0x8c, 0x8c, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff);
constexpr MfGuid MFAudioFormat_MP3_G = mf_guid(0x55, 0, 0x10, 0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71);

u32 fcc(const char* s) {
    return static_cast<u32>(s[0]) | (static_cast<u32>(s[1]) << 8) | (static_cast<u32>(s[2]) << 16) |
           (static_cast<u32>(s[3]) << 24);
}

/// mf_probe_common.h guid_name for the GUIDs these sections print.
std::string guid_name(const MfGuid& g) {
    struct N { MfGuid g; const char* n; };
    static const std::vector<N> k = {
        {MfGuid{}, "GUID_NULL"},
        {MFMediaType_Audio, "MFMediaType_Audio"}, {MFMediaType_Video, "MFMediaType_Video"},
        {base_with(fcc("H264")), "MFVideoFormat_H264"}, {base_with(fcc("NV12")), "MFVideoFormat_NV12"},
        {base_with(fcc("YUY2")), "MFVideoFormat_YUY2"}, {base_with(fcc("MPG1")), "MFVideoFormat_MPG1"},
        {base_with(fcc("AYUV")), "MFVideoFormat_AYUV"}, {base_with(fcc("NV11")), "MFVideoFormat_NV11"},
        {base_with(fcc("Y210")), "MFVideoFormat_Y210"},
        {MFVideoFormat_RGB32, "MFVideoFormat_RGB32"}, {MFVideoFormat_ARGB32, "MFVideoFormat_ARGB32"},
        {MFVideoFormat_RGB24, "MFVideoFormat_RGB24"}, {MFVideoFormat_RGB565, "MFVideoFormat_RGB565"},
        {MFVideoFormat_RGB555, "MFVideoFormat_RGB555"}, {MFVideoFormat_RGB8, "MFVideoFormat_RGB8"},
        {base_with(50), "MFVideoFormat_L8"}, {base_with(80), "MFVideoFormat_D16"},
        {MFVideoFormat_A2R10G10B10, "MFVideoFormat_A2R10G10B10"}, {MFVideoFormat_MPEG2, "MFVideoFormat_MPEG2"},
        {MFAudioFormat_PCM, "MFAudioFormat_PCM"}, {MFAudioFormat_Float, "MFAudioFormat_Float"},
        {MFAudioFormat_AAC, "MFAudioFormat_AAC"}, {MFAudioFormat_MP3_G, "MFAudioFormat_MP3"},
        {base_with(0x92), "MFAudioFormat_Dolby_AC3_SPDIF"}, {base_with(0x161), "MFAudioFormat_WMAudioV8"},
        {MfObjectTable::iid(MfIface::MediaType), "IID_IMFMediaType"},
#define K(x) {x, #x}
        K(MF_MT_MAJOR_TYPE), K(MF_MT_SUBTYPE), K(MF_MT_ALL_SAMPLES_INDEPENDENT), K(MF_MT_FIXED_SIZE_SAMPLES),
        K(MF_MT_SAMPLE_SIZE), K(MF_MT_AM_FORMAT_TYPE), K(MF_MT_USER_DATA), K(MF_MT_AUDIO_NUM_CHANNELS),
        K(MF_MT_AUDIO_SAMPLES_PER_SECOND), K(MF_MT_AUDIO_AVG_BYTES_PER_SECOND), K(MF_MT_AUDIO_BLOCK_ALIGNMENT),
        K(MF_MT_AUDIO_BITS_PER_SAMPLE), K(MF_MT_AUDIO_VALID_BITS_PER_SAMPLE), K(MF_MT_AUDIO_CHANNEL_MASK),
        K(MF_MT_AUDIO_PREFER_WAVEFORMATEX), K(MF_MT_AAC_PAYLOAD_TYPE), K(MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION),
        K(MF_MT_FRAME_SIZE), K(MF_MT_FRAME_RATE), K(MF_MT_PIXEL_ASPECT_RATIO), K(MF_MT_DRM_FLAGS),
        K(MF_MT_PAD_CONTROL_FLAGS), K(MF_MT_SOURCE_CONTENT_HINT), K(MF_MT_VIDEO_CHROMA_SITING),
        K(MF_MT_INTERLACE_MODE), K(MF_MT_TRANSFER_FUNCTION), K(MF_MT_VIDEO_PRIMARIES), K(MF_MT_YUV_MATRIX),
        K(MF_MT_VIDEO_LIGHTING), K(MF_MT_VIDEO_NOMINAL_RANGE), K(MF_MT_GEOMETRIC_APERTURE),
        K(MF_MT_MINIMUM_DISPLAY_APERTURE), K(MF_MT_PAN_SCAN_APERTURE), K(MF_MT_PAN_SCAN_ENABLED),
        K(MF_MT_AVG_BITRATE), K(MF_MT_AVG_BIT_ERROR_RATE), K(MF_MT_MAX_KEYFRAME_SPACING), K(MF_MT_DEFAULT_STRIDE),
        K(MF_MT_PALETTE), K(MF_MT_MPEG_START_TIME_CODE), K(MF_MT_MPEG2_PROFILE), K(MF_MT_MPEG2_LEVEL),
        K(MF_MT_MPEG2_FLAGS), K(MF_MT_MPEG_SEQUENCE_HEADER),
#undef K
    };
    for (const auto& n : k) if (n.g == g) return n.n;
    char b[64];
    if (is_base(g)) {
        const u32 d = g.data1;
        if (d < 0x10000) { std::snprintf(b, sizeof b, "base-tag-%u", d); return b; }
        const char c[4] = {static_cast<char>(d), static_cast<char>(d >> 8), static_cast<char>(d >> 16),
                           static_cast<char>(d >> 24)};
        bool printable = true;
        for (char x : c) printable = printable && x >= 0x20 && x < 0x7f;
        if (printable) { std::snprintf(b, sizeof b, "fourcc-%c%c%c%c", c[0], c[1], c[2], c[3]); return b; }
    }
    std::snprintf(b, sizeof b, "{%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}", g.data1, g.data2, g.data3,
                  g.data4[0], g.data4[1], g.data4[2], g.data4[3], g.data4[4], g.data4[5], g.data4[6], g.data4[7]);
    return b;
}

/// mf_platform_probe.c format_name.
std::string format_name(const MfGuid& g) {
    if (g == MfGuid{}) return "GUID_NULL";
    if (g == FORMAT_WaveFormatEx) return "FORMAT_WaveFormatEx";
    if (g == FORMAT_VideoInfo) return "FORMAT_VideoInfo";
    if (g == FORMAT_VideoInfo2) return "FORMAT_VideoInfo2";
    if (g == FORMAT_MFVideoFormat) return "FORMAT_MFVideoFormat";
    if (g == FORMAT_MPEG2Video) return "FORMAT_MPEG2Video";
    if (g == FORMAT_MPEGVideo) return "FORMAT_MPEGVideo";
    if (g == AM_MEDIA_TYPE_REPRESENTATION) return "AM_MEDIA_TYPE_REPRESENTATION";
    if (g == MFAudioFormat_PCM) return "KSDATAFORMAT_SUBTYPE_PCM";
    if (g == MFAudioFormat_Float) return "KSDATAFORMAT_SUBTYPE_IEEE_FLOAT";
    return guid_name(g);
}

/// mf_m1_types_probe.c fmt_name.
std::string fmt_name(const MfGuid& g) {
    if (g == FORMAT_WaveFormatEx) return "FORMAT_WaveFormatEx";
    if (g == FORMAT_VideoInfo) return "FORMAT_VideoInfo";
    if (g == FORMAT_VideoInfo2) return "FORMAT_VideoInfo2";
    if (g == FORMAT_MFVideoFormat) return "FORMAT_MFVideoFormat";
    if (g == FORMAT_MPEG2Video) return "FORMAT_MPEG2Video";
    if (g == FORMAT_MPEGVideo) return "FORMAT_MPEGVideo";
    if (g == FORMAT_None) return "FORMAT_None";
    if (g == MfGuid{}) return "GUID_NULL";
    if (g == P_FMT) return "P_FMT";
    if (g == P_SUB) return "P_SUB";
    if (g == P_MAJ) return "P_MAJ";
    return guid_name(g);
}

std::string fmt(const char* f, ...) {
    char b[2048];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(b, sizeof b, f, ap);
    va_end(ap);
    return b;
}

// Little-endian builders for the SDK structs the probes pass in.
struct Bytes {
    std::vector<u8> b;
    explicit Bytes(usize n = 0) : b(n, 0) {}
    void u16_(usize at, u16 v) { std::memcpy(b.data() + at, &v, 2); }
    void u32_(usize at, u32 v) { std::memcpy(b.data() + at, &v, 4); }
    void u64_(usize at, u64 v) { std::memcpy(b.data() + at, &v, 8); }
    void guid_(usize at, const MfGuid& g) { std::memcpy(b.data() + at, &g, 16); }
    void rect(usize at, i32 l, i32 t, i32 r, i32 bo) {
        u32_(at, static_cast<u32>(l)); u32_(at + 4, static_cast<u32>(t));
        u32_(at + 8, static_cast<u32>(r)); u32_(at + 12, static_cast<u32>(bo));
    }
};

Bytes wfx(u16 tag, u16 ch, u32 rate, u32 avg, u16 block, u16 bits, u16 cb_size, usize total = 18) {
    Bytes w(total);
    w.u16_(0, tag); w.u16_(2, ch); w.u32_(4, rate); w.u32_(8, avg); w.u16_(12, block); w.u16_(14, bits);
    w.u16_(16, cb_size);
    return w;
}

class MfTypeHelpersTest : public MfPlatformFixture {
protected:
    std::vector<std::string> out;

    void put(std::string s) { out.push_back(std::move(s)); }
    void row(const std::string& name, u32 h) { put(fmt("%s -> %08x", name.c_str(), h)); }
    /// ROW_SEH: an access violation is the row "<name>: exception c0000005".
    void row_seh(const std::string& name, u32 h) {
        if (pending_av()) { clear_pending(); put(name + ": exception c0000005"); return; }
        row(name, h);
    }
    void compare(const Recording& r, const std::string& section, usize from = 0, usize count = SIZE_MAX) {
        std::vector<std::string> want = r.section(section);
        if (from > 0 || count != SIZE_MAX) {
            want = std::vector<std::string>(want.begin() + static_cast<long>(from),
                                            want.begin() + static_cast<long>(std::min(want.size(), from + count)));
        }
        for (usize i = 0; i < std::max(want.size(), out.size()); ++i) {
            const std::string w = i < want.size() ? want[i] : "<missing>";
            const std::string g = i < out.size() ? out[i] : "<missing>";
            EXPECT_EQ(g, w) << section << " line " << i;
            if (g != w) break;  // later lines follow from the first difference
        }
        EXPECT_EQ(out.size(), want.size()) << section;
        out.clear();
    }

    MfMediaTypeHelpers& h() { return mgr.types(); }
    GuestAddr new_type() {
        const GuestAddr o = out_ptr();
        EXPECT_EQ(mgr.create_object(marshaler, MfIface::MediaType, o), S_OK_HR);
        return static_cast<GuestAddr>(rd_ptr(o));
    }
    MfAttributeStore& st(GuestAddr t) { return mgr.table().find_as<MfAttributeObject>(t)->attrs; }
    void set_u32(GuestAddr t, const MfGuid& k, u32 v) { st(t).set_u32(marshaler, k, v); }
    void set_u64(GuestAddr t, const MfGuid& k, u64 v) { st(t).set_u64(marshaler, k, v); }
    void set_pair(GuestAddr t, const MfGuid& k, u32 hi, u32 lo) { set_u64(t, k, (u64{hi} << 32) | lo); }
    void set_guid(GuestAddr t, const MfGuid& k, const MfGuid& v) { st(t).set_guid(marshaler, k, v); }
    void set_blob(GuestAddr t, const MfGuid& k, std::vector<u8> v) { st(t).set_blob(marshaler, k, std::move(v)); }
    void set_double(GuestAddr t, const MfGuid& k, double v) {
        MfAttributeStore::Item it;
        it.key = k;
        it.vt = kVtR8;
        it.dbl = v;
        st(t).set(marshaler, it);
    }
    void release_type(GuestAddr t) { (void)mgr.table().release(marshaler, t); }
    std::vector<MfAttributeStore::Item> items(GuestAddr t) {
        u32 hr_ = 0;
        auto v = MfAttributeStore::read_any(mgr.runtime(), marshaler, t, hr_);
        return v.value_or(std::vector<MfAttributeStore::Item>{});
    }

    GuestAddr audio_type(const MfGuid* sub, u32 rate, u32 ch, u32 bits, u32 block, u32 avg) {
        const GuestAddr t = new_type();
        set_guid(t, MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        if (sub) set_guid(t, MF_MT_SUBTYPE, *sub);
        if (rate) set_u32(t, MF_MT_AUDIO_SAMPLES_PER_SECOND, rate);
        if (ch) set_u32(t, MF_MT_AUDIO_NUM_CHANNELS, ch);
        if (bits) set_u32(t, MF_MT_AUDIO_BITS_PER_SAMPLE, bits);
        if (block) set_u32(t, MF_MT_AUDIO_BLOCK_ALIGNMENT, block);
        if (avg) set_u32(t, MF_MT_AUDIO_AVG_BYTES_PER_SECOND, avg);
        return t;
    }
    GuestAddr video_type(const MfGuid* sub, u32 w, u32 hh) {
        const GuestAddr t = new_type();
        set_guid(t, MF_MT_MAJOR_TYPE, MFMediaType_Video);
        if (sub) set_guid(t, MF_MT_SUBTYPE, *sub);
        if (w) set_pair(t, MF_MT_FRAME_SIZE, w, hh);
        return t;
    }

    /// mf_probe_common.h attr_value_text.
    std::string value_text(const MfAttributeStore::Item& it) {
        switch (it.vt) {
            case kVtUi4: return fmt("u32=%u", it.u32v);
            case kVtUi8: return fmt("u64=%u,%u", static_cast<u32>(it.u64v >> 32), static_cast<u32>(it.u64v));
            case kVtR8: return fmt("dbl=%.6g", it.dbl);
            case kVtClsid: {
                const std::string n = guid_name(it.guid);
                return "guid=" + (n[0] == '{' ? std::string("unnamed") : n);
            }
            case kVtLpwstr: return fmt("str len=%u", static_cast<u32>(it.str.size()));
            case kVtBlob: return fmt("blob len=%u", static_cast<u32>(it.blob.size()));
            case kVtUnknown: return "unknown";
            default: return fmt("type=%u", it.vt);
        }
    }
    /// mf_probe_common.h dump_attrs.
    void dump_attrs(const std::string& prefix, GuestAddr t) {
        const auto v = items(t);
        put(fmt("%s count -> 00000000 %u", prefix.c_str(), static_cast<u32>(v.size())));
        for (const auto& it : v) put(prefix + " " + guid_name(it.key) + " -> 00000000 " + value_text(it));
    }
    /// mf_m1_types_probe.c dump.
    void dump(const std::string& prefix, GuestAddr t) {
        const auto v = items(t);
        put(fmt("%s count=%u", prefix.c_str(), static_cast<u32>(v.size())));
        for (const auto& it : v) {
            const std::string k = guid_name(it.key);
            switch (it.vt) {
                case kVtUi4: put(fmt("%s %s u32=%u", prefix.c_str(), k.c_str(), it.u32v)); break;
                case kVtUi8:
                    put(fmt("%s %s u64=%u,%u", prefix.c_str(), k.c_str(), static_cast<u32>(it.u64v >> 32),
                            static_cast<u32>(it.u64v)));
                    break;
                case kVtR8: put(fmt("%s %s dbl=%.9g", prefix.c_str(), k.c_str(), it.dbl)); break;
                case kVtClsid: put(prefix + " " + k + " guid=" + fmt_name(it.guid)); break;
                case kVtBlob:
                    put(hex(fmt("%s %s blob len=%u", prefix.c_str(), k.c_str(), static_cast<u32>(it.blob.size())),
                            it.blob));
                    break;
                default: put(fmt("%s %s vt=%u", prefix.c_str(), k.c_str(), it.vt)); break;
            }
        }
    }
    static std::string hex(const std::string& name, const std::vector<u8>& b) {
        std::string s = name + ":";
        for (u8 x : b) s += fmt(" %02x", x);
        return s;
    }
    /// mf_platform_probe.c hexdump: "<name>[line]: bytes", 32 a line.
    static std::vector<std::string> hexdump(const std::string& name, const u8* p, usize n) {
        std::vector<std::string> v;
        for (usize i = 0, line = 0; i < n; i += 32, ++line) {
            std::string s;
            for (usize j = i; j < n && j < i + 32; ++j) s += fmt(s.empty() ? "%02x" : " %02x", p[j]);
            v.push_back(fmt("%s[%u]: ", name.c_str(), static_cast<u32>(line)) + s);
        }
        return v;
    }
    std::vector<u8> guest_bytes(GuestAddr p, usize n) { return read_bytes(p, n); }

    // ---- export-level calls ------------------------------------------------
    u32 init_wfx(GuestAddr t, const Bytes& w, u32 cb) { return h().init_from_wave_format_ex(marshaler, t, put_bytes(w.b), cb); }
    /// MFCreateWaveFormatExFromMFMediaType; returns {hr, bytes}.
    std::pair<u32, std::vector<u8>> to_wfx(GuestAddr t, u32 flags) {
        const GuestAddr po = out_ptr(), pc = alloc(4);
        fill(pc, 4, 0xCC);
        const u32 hr_ = h().create_wave_format_ex(marshaler, t, po, pc, flags);
        if (hr_ != S_OK_HR) return {hr_, {}};
        const GuestAddr p = static_cast<GuestAddr>(rd_ptr(po));
        auto b = read_bytes(p, rd32(pc));
        mgr.services().task_free(p);
        return {hr_, b};
    }
    /// mf_platform_probe.c wfx_row.
    void wfx_row(const std::string& name, u32 hr_, const std::vector<u8>& w) {
        if (hr_ != S_OK_HR) { row(name, hr_); return; }
        Bytes b;
        b.b = w;
        auto r16 = [&](usize a) { u16 v; std::memcpy(&v, w.data() + a, 2); return v; };
        auto r32 = [&](usize a) { u32 v; std::memcpy(&v, w.data() + a, 4); return v; };
        std::string s = fmt("%s -> %08x cb=%u tag=0x%x ch=%u rate=%u avg=%u block=%u bits=%u cbSize=%u", name.c_str(),
                            hr_, static_cast<u32>(w.size()), r16(0), r16(2), r32(4), r32(8), r16(12), r16(14), r16(16));
        if (r16(0) == 0xFFFE && w.size() >= 40) {
            MfGuid sub;
            std::memcpy(&sub, w.data() + 24, 16);
            put(s + fmt(" valid=%u mask=0x%x sub=", r16(18), r32(20)) + format_name(sub));
        } else if (w.size() > 18) {
            auto lines = hexdump("", w.data() + 18, w.size() - 18);
            put(s + lines[0]);
            for (usize i = 1; i < lines.size(); ++i) put(lines[i]);
        } else {
            put(s);
        }
    }
    void from_wfx(const std::string& name, const Bytes& w, u32 cb) {
        const GuestAddr t = new_type();
        const u32 hr_ = init_wfx(t, w, cb);
        row("MFInitMediaTypeFromWaveFormatEx " + name, hr_);
        if (hr_ == S_OK_HR) {
            dump_attrs("  " + name, t);
            for (u32 f = 0; f < 2; ++f) {
                auto [h2, b] = to_wfx(t, f);
                wfx_row(fmt("  %s back flags=%u", name.c_str(), f), h2, b);
            }
        }
        release_type(t);
    }
    std::pair<u32, GuestAddr> qi_cell(GuestAddr cell, const MfGuid& iid) {
        const GuestAddr riid = put_guid(iid), po = out_ptr();
        const u32 hr_ = mgr.table().query_interface(marshaler, cell, riid, po);
        return {hr_, hr_ == S_OK_HR ? static_cast<GuestAddr>(rd_ptr(po)) : 0};
    }
    void qi_row(const std::string& prefix, GuestAddr cell, const MfGuid& iid) {
        auto [hr_, p] = qi_cell(cell, iid);
        row(prefix + " QI " + guid_name(iid), hr_);
        if (p) (void)mgr.table().release(marshaler, p);
    }
    /// mf_platform_probe.c vf_row.
    void vf_row(const std::string& name, u32 hr_, const std::vector<u8>& f) {
        if (hr_ != S_OK_HR || f.empty()) { row(name, hr_); return; }
        auto r32 = [&](usize a) { u32 v; std::memcpy(&v, f.data() + a, 4); return v; };
        auto r16s = [&](usize a) { i16 v; std::memcpy(&v, f.data() + a, 2); return static_cast<int>(v); };
        auto ri32 = [&](usize a) { i32 v; std::memcpy(&v, f.data() + a, 4); return static_cast<long>(v); };
        u64 flags, bitrate;
        std::memcpy(&flags, f.data() + 112, 8);
        std::memcpy(&bitrate, f.data() + 136, 8);
        MfGuid g;
        std::memcpy(&g, f.data() + 120, 16);
        put(fmt("%s -> %08x cb=%u dwSize=%u w=%u h=%u par=%u/%u chroma=%u interlace=%u transfer=%u primaries=%u "
                "matrix=%u lighting=%u fps=%u/%u range=%u",
                name.c_str(), hr_, static_cast<u32>(f.size()), r32(0), r32(8), r32(12), r32(16), r32(20), r32(24),
                r32(28), r32(32), r32(36), r32(40), r32(44), r32(48), r32(52), r32(56)));
        put(fmt("%s rest: geo=%d,%d,%ld,%ld disp=%ld,%ld pan=%ld,%ld flags=%llu fmt=", name.c_str(), r16s(62),
                r16s(66), ri32(68), ri32(72), ri32(84), ri32(88), ri32(100), ri32(104),
                static_cast<unsigned long long>(flags)) +
            guid_name(g) + fmt(" avgbitrate=%u surface=%u palette=%u", static_cast<u32>(bitrate), r32(160), r32(164)));
    }
    std::vector<u8> vf_init_rgb(u32 w, u32 hh, u32 d3dfmt) {
        const GuestAddr p = alloc(176);
        EXPECT_EQ(h().init_video_format_rgb(marshaler, p, w, hh, d3dfmt), S_OK_HR);
        return read_bytes(p, 176);
    }
    std::vector<u8> vf_init(u32 s) {
        const GuestAddr p = alloc(176);
        EXPECT_EQ(h().init_video_format(marshaler, p, s), S_OK_HR);
        return read_bytes(p, 176);
    }
    std::pair<u32, std::vector<u8>> to_vf(GuestAddr t) {
        const GuestAddr po = out_ptr(), pc = alloc(4);
        const u32 hr_ = h().create_mf_video_format(marshaler, t, po, pc);
        if (hr_ != S_OK_HR) return {hr_, {}};
        const GuestAddr p = static_cast<GuestAddr>(rd_ptr(po));
        auto b = read_bytes(p, rd32(pc));
        mgr.services().task_free(p);
        return {hr_, b};
    }
    void dump_type(const std::string& name, u32 hr_, GuestAddr t) {
        row(name, hr_);
        if (hr_ == S_OK_HR && t) dump_attrs("  " + name, t);
    }
    /// The AM_MEDIA_TYPE fields a probe prints (pointers excluded).
    mfconv::AmMediaType read_am(GuestAddr at) {
        mfconv::AmMediaType am;
        EXPECT_TRUE(mf_read_am(marshaler, at, am));
        return am;
    }
    void free_am(GuestAddr at, bool block) {
        const auto pb = marshaler.read_ptr(at + (is64 ? 80u : 68u)).value();
        if (pb) mgr.services().task_free(static_cast<GuestAddr>(pb));
        if (block) mgr.services().task_free(at);
    }
    void am_row(const std::string& name, u32 hr_, const mfconv::AmMediaType& am) {
        if (hr_ != S_OK_HR) { row(name, hr_); return; }
        put(fmt("%s -> %08x major=", name.c_str(), hr_) + guid_name(am.major) + " sub=" + guid_name(am.subtype) +
            fmt(" fixed=%d temporal=%d sample=%u format=", static_cast<int>(am.fixed_size),
                static_cast<int>(am.temporal), am.sample_size) +
            format_name(am.format_type) + fmt(" cbFormat=%u punk=null", static_cast<u32>(am.format.size())));
    }
    /// MFCreateAMMediaTypeFromMFMediaType; returns {hr, block address}.
    std::pair<u32, GuestAddr> create_am(GuestAddr t, const MfGuid& f) {
        const GuestAddr po = out_ptr();
        const u32 hr_ = h().create_am_media_type(marshaler, t, f, po);
        return {hr_, hr_ == S_OK_HR ? static_cast<GuestAddr>(rd_ptr(po)) : 0};
    }
    u32 is_equal(GuestAddr a, GuestAddr b, u32& flags) {
        const GuestAddr pf = alloc(4);
        (void)marshaler.write_u32(pf, 0);
        const u32 hr_ = hr(MfIface::MediaType, a, 35, {b, pf});
        flags = rd32(pf);
        return hr_;
    }
    /// GetRepresentation through the vtable (GUID by value per ABI).
    u32 get_rep(MfIface iface, GuestAddr t, const MfGuid& g, GuestAddr ppv, u32 slot = 36,
                std::optional<i32> stride = std::nullopt) {
        std::vector<u64> args;
        if (is64) {
            args.push_back(put_guid(g));
        } else {
            u32 d[4];
            std::memcpy(d, &g, 16);
            for (u32 x : d) args.push_back(x);
        }
        args.push_back(ppv);
        if (stride) args.push_back(static_cast<u32>(*stride));
        return hr(iface, t, slot, args);
    }
    u32 free_rep(MfIface iface, GuestAddr t, const MfGuid& g, GuestAddr pv) {
        std::vector<u64> args;
        if (is64) {
            args.push_back(put_guid(g));
        } else {
            u32 d[4];
            std::memcpy(d, &g, 16);
            for (u32 x : d) args.push_back(x);
        }
        args.push_back(pv);
        return hr(iface, t, 37, args);
    }
};

// ===========================================================================
// mf_platform_probe "Media type helpers audio"
// ===========================================================================

TEST_P(MfTypeHelpersTest, AudioHelperRowsMatch) {
    const Recording r = Recording::load("mf_platform_probe", is64 ? 64 : 32);
    {
        Bytes w = wfx(1, 2, 48000, 192000, 4, 16, 0);
        from_wfx("PCM 48k/2/16", w, 18);
        from_wfx("PCM cb 16", w, 16);
        from_wfx("PCM cb 17", w, 17);
        w.u16_(16, 4);
        from_wfx("PCM cbSize 4 cb 18", w, 18);
    }
    {
        Bytes x = wfx(0xFFFE, 6, 44100, 44100 * 24, 24, 32, 22, 40);
        x.u16_(18, 32);
        x.u32_(20, 0x3F);
        x.guid_(24, MFAudioFormat_Float);
        from_wfx("EXTENSIBLE float 44.1k/6/32 mask 0x3F", x, 40);
        x.guid_(24, MFAudioFormat_PCM);
        x.u16_(14, 24);
        x.u16_(18, 20);
        x.u16_(12, 18);
        x.u32_(8, 44100 * 18);
        from_wfx("EXTENSIBLE PCM 24 valid 20", x, 40);
        x.u16_(16, 10);
        from_wfx("EXTENSIBLE cbSize 10", x, 40);
        x.u16_(16, 22);
        from_wfx("EXTENSIBLE cb 30", x, 30);
    }
    from_wfx("IEEE_FLOAT 48k/2/32", wfx(3, 2, 48000, 384000, 8, 32, 0), 18);
    {
        // MPEGLAYER3WAVEFORMAT (mmreg.h): wID, fdwFlags, nBlockSize, nFramesPerBlock, nCodecDelay.
        Bytes m3 = wfx(0x55, 2, 44100, 16000, 1, 0, 12, 30);
        m3.u16_(18, 1);    // MPEGLAYER3_ID_MPEG
        m3.u32_(20, 2);    // MPEGLAYER3_FLAG_PADDING_OFF
        m3.u16_(24, 417);
        m3.u16_(26, 1);
        from_wfx("MPEGLAYER3 44.1k/2", m3, 30);
    }
    {
        Bytes he = wfx(0x1610, 2, 48000, 16000, 1, 0, 14, 32);
        he.u16_(20, 0xFE);  // wAudioProfileLevelIndication
        he.b[30] = 0x11;
        he.b[31] = 0x90;
        from_wfx("HEAAC 48k/2 ASC 2 bytes", he, 32);
    }
    from_wfx("unknown tag 0x5a5a", wfx(0x5A5A, 2, 48000, 192000, 4, 16, 0), 18);
    row_seh("MFInitMediaTypeFromWaveFormatEx(NULL wfx)", h().init_from_wave_format_ex(marshaler, 0, 0, 18));
    {
        GuestAddr t = audio_type(&MFAudioFormat_PCM, 48000, 0, 16, 4, 192000);
        auto [h1, b1] = to_wfx(t, 0);
        wfx_row("MFCreateWaveFormatExFromMFMediaType PCM missing channels", h1, b1);
        release_type(t);
        t = audio_type(&MFAudioFormat_PCM, 48000, 8, 16, 16, 768000);
        auto [h2, b2] = to_wfx(t, 0);
        wfx_row("MFCreateWaveFormatExFromMFMediaType PCM 8 channels no mask", h2, b2);
        set_u32(t, MF_MT_AUDIO_CHANNEL_MASK, 0x63F);
        auto [h3, b3] = to_wfx(t, 0);
        wfx_row("MFCreateWaveFormatExFromMFMediaType PCM 8 channels mask 0x63F", h3, b3);
        release_type(t);
        t = audio_type(&MFAudioFormat_PCM, 48000, 2, 24, 6, 288000);
        set_u32(t, MF_MT_AUDIO_VALID_BITS_PER_SAMPLE, 20);
        auto [h4, b4] = to_wfx(t, 0);
        wfx_row("MFCreateWaveFormatExFromMFMediaType PCM 24 valid 20", h4, b4);
        release_type(t);
        const MfGuid nv12 = base_with(kFourccNV12);
        t = video_type(&nv12, 64, 64);
        auto [h5, b5] = to_wfx(t, 0);
        wfx_row("MFCreateWaveFormatExFromMFMediaType video type", h5, b5);
        release_type(t);
    }
    {
        const Bytes w = wfx(1, 2, 48000, 192000, 4, 16, 0);
        const GuestAddr po = out_ptr();
        const u32 hr_ = h().create_audio_media_type(marshaler, put_bytes(w.b), po);
        row("MFCreateAudioMediaType PCM", hr_);
        const GuestAddr a = static_cast<GuestAddr>(rd_ptr(po));
        const GuestAddr g = static_cast<GuestAddr>(method(MfIface::AudioMediaType, a, 38));
        put(std::string("IMFAudioMediaType GetAudioFormat: ") +
            (g == 0 ? "null" : read_bytes(g, 18) == w.b ? "equal-content" : "other-content"));
        dump_attrs("  MFCreateAudioMediaType PCM", a);
        qi_row("audio media type", a, MfObjectTable::iid(MfIface::MediaType));
        qi_row("audio media type", a, MfObjectTable::iid(MfIface::AudioMediaType));
        qi_row("audio media type", a, MfObjectTable::iid(MfIface::VideoMediaType));
        const GuestAddr mt = new_type();
        qi_row("plain media type", mt, MfObjectTable::iid(MfIface::AudioMediaType));
        qi_row("plain media type", mt, MfObjectTable::iid(MfIface::VideoMediaType));
        release_type(mt);
        EXPECT_EQ(release(MfIface::AudioMediaType, a), 0u);
    }
    compare(r, "Media type helpers audio");
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

// ===========================================================================
// mf_platform_probe "Media type helpers video"
// ===========================================================================

Bytes vih_bytes(i32 w, i32 hh, u16 bits, u32 comp, u32 size_image, bool v2 = false) {
    Bytes v(v2 ? 112 : 88);
    const usize bmi = v2 ? 72 : 48;
    v.u32_(bmi, 40);
    v.u32_(bmi + 4, static_cast<u32>(w));
    v.u32_(bmi + 8, static_cast<u32>(hh));
    v.u16_(bmi + 12, 1);
    v.u16_(bmi + 14, bits);
    v.u32_(bmi + 16, comp);
    v.u32_(bmi + 20, size_image);
    return v;
}

TEST_P(MfTypeHelpersTest, VideoHelperRowsMatch) {
    const Recording r = Recording::load("mf_platform_probe", is64 ? 64 : 32);
    for (const MfGuid& sub : {base_with(kFourccNV12), MFVideoFormat_RGB32, base_with(fcc("H264")), base_with(kFourccYUY2)}) {
        const GuestAddr po = out_ptr();
        const u32 hr_ = h().create_video_media_type_from_subtype(marshaler, put_guid(sub), po);
        const GuestAddr v = hr_ == S_OK_HR ? static_cast<GuestAddr>(rd_ptr(po)) : 0;
        dump_type("MFCreateVideoMediaTypeFromSubtype " + guid_name(sub), hr_, v);
        if (v) (void)release(MfIface::VideoMediaType, v);
    }
    auto vih_case = [&](const std::string& name, const Bytes& v, u32 cb, const MfGuid* sub, bool v2) {
        const GuestAddr t = new_type();
        const u32 hr_ = h().init_from_video_info_header(marshaler, t, put_bytes(v.b), cb, sub ? put_guid(*sub) : 0, v2);
        dump_type(name, hr_, t);
        release_type(t);
    };
    {
        Bytes v = vih_bytes(320, 240, 32, 0, 320 * 240 * 4);
        v.rect(0, 0, 0, 320, 240);
        v.rect(16, 0, 0, 320, 240);
        v.u32_(32, 1000000);
        v.u64_(40, 333667);
        vih_case("MFInitMediaTypeFromVideoInfoHeader RGB32 320x240 bottom-up subtype NULL", v, 88, nullptr, false);
        vih_case("MFInitMediaTypeFromVideoInfoHeader RGB32 explicit subtype", v, 88, &MFVideoFormat_RGB32, false);
        v.u32_(56, static_cast<u32>(-240));
        vih_case("MFInitMediaTypeFromVideoInfoHeader RGB32 top-down", v, 88, nullptr, false);
        v.u32_(56, 240);
        v.u32_(64, kFourccNV12);
        v.u16_(62, 12);
        v.u32_(68, 320 * 240 * 3 / 2);
        vih_case("MFInitMediaTypeFromVideoInfoHeader NV12 320x240", v, 88, nullptr, false);
        const GuestAddr t = new_type();
        row("MFInitMediaTypeFromVideoInfoHeader cb short",
            h().init_from_video_info_header(marshaler, t, put_bytes(v.b), 87, 0, false));
        release_type(t);
    }
    {
        Bytes v2 = vih_bytes(720, 480, 16, kFourccYUY2, 720 * 480 * 2, true);
        v2.rect(0, 0, 0, 720, 480);
        v2.rect(16, 0, 0, 720, 480);
        v2.u64_(40, 333667);
        v2.u32_(48, 0x1 | 0x4);  // AMINTERLACE_IsInterlaced | AMINTERLACE_Field1First
        v2.u32_(56, 4);
        v2.u32_(60, 3);
        vih_case("MFInitMediaTypeFromVideoInfoHeader2 YUY2 720x480 4:3 interlaced", v2, 112, nullptr, true);
    }
    auto mpeg_case = [&](const std::string& name, const Bytes& v, u32 cb, const MfGuid& sub, bool mpeg2) {
        const GuestAddr t = new_type();
        const u32 hr_ = h().init_from_mpeg_video_info(marshaler, t, put_bytes(v.b), cb, put_guid(sub), mpeg2);
        dump_type(name, hr_, t);
        release_type(t);
    };
    {
        static const u8 seq[12] = {0x00, 0x00, 0x01, 0xB3, 0x16, 0x00, 0xF0, 0x13, 0xFF, 0xFF, 0xE0, 0x18};
        Bytes m1(104 + 12);
        m1.rect(0, 0, 0, 352, 240);
        m1.u64_(40, 333667);
        m1.u32_(48, 40);
        m1.u32_(52, 352);
        m1.u32_(56, 240);
        m1.u32_(92, 12);
        std::memcpy(m1.b.data() + 96, seq, 12);
        mpeg_case("MFInitMediaTypeFromMPEG1VideoInfo 352x240 seq 12", m1, 104 - 1 + 12, base_with(fcc("MPG1")), false);
    }
    {
        static const u8 seq[12] = {0x00, 0x00, 0x01, 0xB3, 0x2D, 0x01, 0xE0, 0x24, 0xFF, 0xFF, 0xE0, 0x18};
        Bytes m2(136 + 12);
        m2.rect(0, 0, 0, 720, 480);
        m2.u64_(40, 333667);
        m2.u32_(56, 16);
        m2.u32_(60, 9);
        m2.u32_(72, 40);
        m2.u32_(76, 720);
        m2.u32_(80, 480);
        m2.u32_(120, 4);
        m2.u32_(124, 8);
        m2.u32_(116, 12);
        std::memcpy(m2.b.data() + 132, seq, 12);
        mpeg_case("MFInitMediaTypeFromMPEG2VideoInfo 720x480 16:9 seq 12", m2, 136 - 4 + 12, MFVideoFormat_MPEG2, true);
    }
    {
        for (u32 s = 0; s <= 9; ++s) {
            const GuestAddr p = alloc(176);
            fill(p, 176, 0xCC);
            const u32 hr_ = h().init_video_format(marshaler, p, s);
            vf_row(fmt("MFInitVideoFormat(%u)", s), hr_, hr_ == S_OK_HR ? read_bytes(p, 176) : std::vector<u8>{});
        }
        const GuestAddr p = alloc(176);
        row("MFInitVideoFormat(99)", h().init_video_format(marshaler, p, 99));
        for (u32 f : {22u, 21u, 20u, 23u, 24u, 0x5A5Au}) {
            fill(p, 176, 0xCC);
            const u32 hr_ = h().init_video_format_rgb(marshaler, p, 640, 480, f);
            vf_row(fmt("MFInitVideoFormat_RGB(640, 480, %u)", f), hr_, read_bytes(p, 176));
        }
        auto vf_case = [&](const std::string& name, const std::vector<u8>& f, u32 cb) {
            const GuestAddr t = new_type();
            const u32 hr_ = h().init_from_mf_video_format(marshaler, t, put_bytes(f), cb);
            if (cb == 176) dump_type(name, hr_, t);
            else row(name, hr_);
            release_type(t);
        };
        vf_case("MFInitMediaTypeFromMFVideoFormat RGB 640x480", vf_init_rgb(640, 480, 22), 176);
        vf_case("MFInitMediaTypeFromMFVideoFormat NTSC", vf_init(1), 176);
        vf_case("MFInitMediaTypeFromMFVideoFormat cb short", vf_init(1), 175);
    }
    {
        const MfGuid nv12 = base_with(kFourccNV12);
        GuestAddr t = video_type(&nv12, 176, 144);
        set_pair(t, MF_MT_FRAME_RATE, 30000, 1001);
        set_pair(t, MF_MT_PIXEL_ASPECT_RATIO, 12, 11);
        set_u32(t, MF_MT_INTERLACE_MODE, 2);
        auto [h1, f1] = to_vf(t);
        vf_row("MFCreateMFVideoFormatFromMFMediaType NV12 176x144 30000/1001 par 12/11", h1, f1);
        release_type(t);
        t = video_type(&MFVideoFormat_RGB32, 0, 0);
        auto [h2, f2] = to_vf(t);
        vf_row("MFCreateMFVideoFormatFromMFMediaType RGB32 no frame size", h2, f2);
        release_type(t);
    }
    {
        const std::vector<u8> f = vf_init_rgb(64, 48, 22);
        const GuestAddr po = out_ptr();
        const u32 hr_ = h().create_video_media_type(marshaler, put_bytes(f), po);
        const GuestAddr v = static_cast<GuestAddr>(rd_ptr(po));
        dump_type("MFCreateVideoMediaType RGB 64x48", hr_, v);
        const GuestAddr g = static_cast<GuestAddr>(method(MfIface::VideoMediaType, v, 38));
        put(std::string("IMFVideoMediaType GetVideoFormat: ") +
            (g == 0 ? "null" : read_bytes(g, 176) == f ? "equal-content" : "other-content"));
        const GuestAddr ppv = out_ptr();
        const u32 hr2 = get_rep(MfIface::VideoMediaType, v, AM_MEDIA_TYPE_REPRESENTATION, ppv, 39, -256);
        if (hr2 == S_OK_HR) {
            const GuestAddr am = static_cast<GuestAddr>(rd_ptr(ppv));
            const auto a = read_am(am);
            put(fmt("GetVideoRepresentation(AM, -256) -> %08x formattype=", hr2) + format_name(a.format_type) +
                fmt(" cbFormat=%u", static_cast<u32>(a.format.size())));
            EXPECT_EQ(free_rep(MfIface::VideoMediaType, v, AM_MEDIA_TYPE_REPRESENTATION, am), S_OK_HR);
        } else {
            row("GetVideoRepresentation(AM, -256)", hr2);
        }
        qi_row("video media type", v, MfObjectTable::iid(MfIface::VideoMediaType));
        qi_row("video media type", v, MfObjectTable::iid(MfIface::AudioMediaType));
        EXPECT_EQ(release(MfIface::VideoMediaType, v), 0u);
        const GuestAddr fp = put_bytes(f);
        put(fmt("MFGetUncompressedVideoFormat RGB32 -> 00000000 %u", h().get_uncompressed_video_format(marshaler, fp)));
        const GuestAddr ntsc = put_bytes(vf_init(1));
        put(fmt("MFGetUncompressedVideoFormat NTSC -> 00000000 %u", h().get_uncompressed_video_format(marshaler, ntsc)));
        Bytes z(176);
        z.u32_(0, 176);
        z.guid_(120, base_with(kFourccNV12));
        put(fmt("MFGetUncompressedVideoFormat NV12 guid -> 00000000 %u",
                h().get_uncompressed_video_format(marshaler, put_bytes(z.b))));
        put(fmt("MFGetUncompressedVideoFormat zero -> 00000000 %u",
                h().get_uncompressed_video_format(marshaler, put_bytes(std::vector<u8>(176, 0)))));
    }
    compare(r, "Media type helpers video");
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
    EXPECT_TRUE(task_live.empty());
}

// ===========================================================================
// mf_platform_probe "AM media types" and "Compare and frame rate"
// ===========================================================================

TEST_P(MfTypeHelpersTest, AmMediaTypeRowsMatch) {
    const Recording r = Recording::load("mf_platform_probe", is64 ? 64 : 32);
    put(fmt("sizeof(AM_MEDIA_TYPE)=%u sizeof(MFVIDEOFORMAT)=%u sizeof(VIDEOINFOHEADER)=%u sizeof(VIDEOINFOHEADER2)=%u",
            mf_am_struct_size(is64), mfconv::kMfVideoFormatSize, mfconv::kVideoInfoHeaderSize,
            mfconv::kVideoInfoHeader2Size));
    const MfGuid fmts[6] = {MfGuid{}, FORMAT_WaveFormatEx, FORMAT_VideoInfo, FORMAT_VideoInfo2, FORMAT_MFVideoFormat,
                            FORMAT_MPEG2Video};
    const MfGuid nv12 = base_with(kFourccNV12);
    GuestAddr types[2];
    types[0] = audio_type(&MFAudioFormat_PCM, 48000, 2, 16, 4, 192000);
    set_u32(types[0], MF_MT_ALL_SAMPLES_INDEPENDENT, 1);
    types[1] = video_type(&nv12, 176, 144);
    set_pair(types[1], MF_MT_FRAME_RATE, 30, 1);
    const char* tn[2] = {"audio PCM", "video NV12 176x144"};
    for (int t = 0; t < 2; ++t) {
        for (const MfGuid& f : fmts) {
            auto [hr_, am_at] = create_am(types[t], f);
            const std::string name = std::string(tn[t]) + " " + format_name(f);
            am_row("MFCreateAMMediaTypeFromMFMediaType " + name, hr_, hr_ == S_OK_HR ? read_am(am_at) : mfconv::AmMediaType{});
            if (hr_ == S_OK_HR) {
                const GuestAddr back = new_type();
                const u32 h2 = h().init_from_am_media_type(marshaler, back, am_at);
                u32 flags = 0;
                if (h2 == S_OK_HR) (void)is_equal(types[t], back, flags);
                put(fmt("  MFInitMediaTypeFromAMMediaType back -> %08x isequal=0x%x", h2, flags));
                if (h2 == S_OK_HR) dump_attrs("  back " + name, back);
                release_type(back);
                free_am(am_at, true);
            }
            const GuestAddr a2 = alloc(mf_am_struct_size(is64));
            fill(a2, mf_am_struct_size(is64), 0);
            const u32 h3 = h().init_am_media_type(marshaler, types[t], f, a2);
            am_row("MFInitAMMediaTypeFromMFMediaType " + name, h3, h3 == S_OK_HR ? read_am(a2) : mfconv::AmMediaType{});
            if (h3 == S_OK_HR) free_am(a2, false);
        }
    }
    struct Rep { int type; MfGuid g; const char* n; };
    const Rep reps[] = {{1, AM_MEDIA_TYPE_REPRESENTATION, "IMFMediaType GetRepresentation(AM_MEDIA_TYPE_REPRESENTATION) video"},
                        {0, FORMAT_WaveFormatEx, "IMFMediaType GetRepresentation(FORMAT_WaveFormatEx) audio"},
                        {1, FORMAT_MFVideoFormat, "IMFMediaType GetRepresentation(FORMAT_MFVideoFormat) video"},
                        {0, FORMAT_VideoInfo, "IMFMediaType GetRepresentation(FORMAT_VideoInfo) audio"},
                        {1, V_GUID, "IMFMediaType GetRepresentation(probe GUID) video"}};
    for (const Rep& rp : reps) {
        const GuestAddr ppv = out_ptr();
        const u32 hr_ = get_rep(MfIface::MediaType, types[rp.type], rp.g, ppv);
        if (hr_ == S_OK_HR) {
            const GuestAddr am = static_cast<GuestAddr>(rd_ptr(ppv));
            am_row(rp.n, hr_, read_am(am));
            EXPECT_EQ(free_rep(MfIface::MediaType, types[rp.type], rp.g, am), S_OK_HR);
        } else {
            EXPECT_TRUE(untouched_ptr(ppv)) << rp.n;  // recorded: *ppv untouched on failure
            row(rp.n, hr_);
        }
    }
    release_type(types[0]);
    release_type(types[1]);
    compare(r, "AM media types");
    EXPECT_TRUE(task_live.empty());
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

TEST_P(MfTypeHelpersTest, CompareAndFrameRateRowsMatch) {
    const Recording r = Recording::load("mf_platform_probe", is64 ? 64 : 32);
    const MfGuid nv12 = base_with(kFourccNV12), yuy2 = base_with(kFourccYUY2);
    const GuestAddr full = video_type(&nv12, 176, 144);
    set_pair(full, MF_MT_FRAME_RATE, 30, 1);
    const GuestAddr part = new_type();
    auto cmp = [&](const char* n) { put(fmt("%s -> 00000000 %u", n, h().compare_full_to_partial(marshaler, full, part))); };
    set_guid(part, MF_MT_MAJOR_TYPE, MFMediaType_Video);
    set_guid(part, MF_MT_SUBTYPE, nv12);
    cmp("MFCompareFullToPartialMediaType subset");
    set_guid(part, MF_MT_SUBTYPE, yuy2);
    cmp("MFCompareFullToPartialMediaType mismatched subtype");
    set_guid(part, MF_MT_SUBTYPE, nv12);
    set_u32(part, MF_MT_INTERLACE_MODE, 2);
    cmp("MFCompareFullToPartialMediaType partial has extra key");
    st(part).erase(marshaler, MF_MT_INTERLACE_MODE);
    st(part).erase(marshaler, MF_MT_MAJOR_TYPE);
    cmp("MFCompareFullToPartialMediaType partial missing major");
    set_guid(part, MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    cmp("MFCompareFullToPartialMediaType mismatched major");
    st(part).clear(marshaler);
    set_guid(part, MF_MT_MAJOR_TYPE, MFMediaType_Video);
    cmp("MFCompareFullToPartialMediaType major only");
    set_pair(part, MF_MT_FRAME_SIZE, 176, 144);
    cmp("MFCompareFullToPartialMediaType major + equal frame size");
    set_pair(part, MF_MT_FRAME_SIZE, 177, 144);
    cmp("MFCompareFullToPartialMediaType major + other frame size");
    release_type(part);
    release_type(full);
    for (u64 a : {333667ull, 333666ull, 400000ull, 166833ull, 417083ull, 0ull, 1ull, 10000000ull, 20000000ull}) {
        const GuestAddr pn = alloc(4), pd = alloc(4);
        const u32 hr_ = h().average_time_to_frame_rate(marshaler, a, pn, pd);
        put(fmt("MFAverageTimePerFrameToFrameRate(%llu) -> %08x %u/%u", static_cast<unsigned long long>(a), hr_, rd32(pn),
                rd32(pd)));
    }
    compare(r, "Compare and frame rate");
}

INSTANTIATE_TEST_SUITE_P(, MfTypeHelpersTest, ::testing::Bool(), bits_name);

// ===========================================================================
// mf_m1_types_probe: every conversion byte by byte
// ===========================================================================

class MfTypesProbeTest : public MfTypeHelpersTest {
protected:
    Recording rec() const { return Recording::load("mf_m1_types_probe", is64 ? 64 : 32); }

    void wfx_from(const std::string& name, const Bytes& w, u32 cb) {
        const GuestAddr t = new_type();
        const u32 hr_ = init_wfx(t, w, cb);
        put(fmt("wfx %s init -> %08x", name.c_str(), hr_));
        if (hr_ == S_OK_HR) {
            dump("wfx " + name, t);
            for (u32 f = 0; f < 3; ++f) {
                auto [h2, b] = to_wfx(t, f);
                put(fmt("wfx %s back flags=%u -> %08x cb=%u", name.c_str(), f, h2, h2 == S_OK_HR ? static_cast<u32>(b.size()) : 0u));
                if (h2 == S_OK_HR) put(hex(fmt("wfx %s back flags=%u bytes", name.c_str(), f), b));
            }
        }
        release_type(t);
    }
    void type_to_wfx(const std::string& name, GuestAddr t) {
        for (u32 f = 0; f < 2; ++f) {
            auto [h2, b] = to_wfx(t, f);
            put(fmt("mt2wfx %s flags=%u -> %08x cb=%u", name.c_str(), f, h2, h2 == S_OK_HR ? static_cast<u32>(b.size()) : 0u));
            if (h2 == S_OK_HR) put(hex(fmt("mt2wfx %s flags=%u bytes", name.c_str(), f), b));
        }
        release_type(t);
    }
    void vih_case(const std::string& name, const Bytes& v, u32 cb, const MfGuid* sub, bool v2) {
        const GuestAddr t = new_type();
        const u32 hr_ = h().init_from_video_info_header(marshaler, t, put_bytes(v.b), cb, sub ? put_guid(*sub) : 0, v2);
        put(fmt("%s %s -> %08x", v2 ? "vih2" : "vih", name.c_str(), hr_));
        if (hr_ == S_OK_HR) dump(std::string(v2 ? "vih2 " : "vih ") + name, t);
        release_type(t);
    }
    static Bytes base_vih(i32 w, i32 hh, u16 bits, u32 comp) {
        Bytes v = vih_bytes(w, hh, bits, comp, 0);
        v.u64_(40, 333667);
        return v;
    }
    void vf_case(const std::string& name, const std::vector<u8>& f) {
        const GuestAddr t = new_type();
        const u32 hr_ = h().init_from_mf_video_format(marshaler, t, put_bytes(f), 176);
        put(fmt("vf %s -> %08x", name.c_str(), hr_));
        if (hr_ == S_OK_HR) {
            dump("vf " + name, t);
            auto [h2, b] = to_vf(t);
            put(fmt("vf %s back -> %08x cb=%u", name.c_str(), h2, static_cast<u32>(b.size())));
            if (h2 == S_OK_HR) put(hex(fmt("vf %s back bytes", name.c_str()), b));
        }
        release_type(t);
    }
    void am_dump(const std::string& name, u32 hr_, const mfconv::AmMediaType* am) {
        if (hr_ != S_OK_HR || am == nullptr) { put(fmt("%s -> %08x", name.c_str(), hr_)); return; }
        put(fmt("%s -> %08x", name.c_str(), hr_) + " major=" + fmt_name(am->major) + " sub=" + fmt_name(am->subtype) +
            fmt(" fixed=%d temporal=%d sample=%u format=", static_cast<int>(am->fixed_size), static_cast<int>(am->temporal),
                am->sample_size) +
            fmt_name(am->format_type) + fmt(" cbFormat=%u punk=null", static_cast<u32>(am->format.size())));
        if (!am->format.empty()) put(hex(name + " format bytes", am->format));
    }
    void am_round_trip(const std::string& name, GuestAddr t, const MfGuid& f) {
        auto [hr_, at] = create_am(t, f);
        const std::string n = "am " + name + " " + fmt_name(f);
        if (hr_ != S_OK_HR) { am_dump(n, hr_, nullptr); return; }
        const auto am = read_am(at);
        am_dump(n, hr_, &am);
        const GuestAddr back = new_type();
        const u32 h2 = h().init_from_am_media_type(marshaler, back, at);
        u32 flags = 0;
        if (h2 == S_OK_HR) (void)is_equal(t, back, flags);
        put(fmt("%s back -> %08x isequal=0x%x", n.c_str(), h2, flags));
        if (h2 == S_OK_HR) dump(n + " back", back);
        release_type(back);
        free_am(at, true);
    }
    GuestAddr write_am(const mfconv::AmMediaType& am) {
        const GuestAddr at = alloc(mf_am_struct_size(is64));
        EXPECT_EQ(mf_write_am(mgr.runtime(), marshaler, at, am), S_OK_HR);
        return at;
    }
    void am_init_from(const std::string& name, const mfconv::AmMediaType& am) {
        const GuestAddr at = write_am(am);
        const GuestAddr t = new_type();
        const u32 hr_ = h().init_from_am_media_type(marshaler, t, at);
        put(fmt("am2mt %s -> %08x", name.c_str(), hr_));
        if (hr_ == S_OK_HR) dump("am2mt " + name, t);
        release_type(t);
        free_am(at, false);
    }
    GuestAddr rich_video() {
        const GuestAddr t = new_type();
        set_guid(t, MF_MT_MAJOR_TYPE, MFMediaType_Video);
        set_guid(t, MF_MT_SUBTYPE, MFVideoFormat_RGB32);
        set_pair(t, MF_MT_FRAME_SIZE, 176, 120);
        set_pair(t, MF_MT_FRAME_RATE, 25, 1);
        set_pair(t, MF_MT_PIXEL_ASPECT_RATIO, 10, 11);
        set_u32(t, MF_MT_DEFAULT_STRIDE, static_cast<u32>(-704));
        set_u32(t, MF_MT_AVG_BITRATE, 777);
        set_u32(t, MF_MT_AVG_BIT_ERROR_RATE, 3);
        set_u32(t, MF_MT_INTERLACE_MODE, 3);
        set_u32(t, MF_MT_ALL_SAMPLES_INDEPENDENT, 1);
        set_u32(t, MF_MT_FIXED_SIZE_SAMPLES, 1);
        set_u32(t, MF_MT_SAMPLE_SIZE, 84480);
        set_blob(t, MF_MT_MINIMUM_DISPLAY_APERTURE, area(8, 4, 160, 112));
        set_u32(t, MF_MT_YUV_MATRIX, 1);
        set_u32(t, MF_MT_VIDEO_NOMINAL_RANGE, 2);
        return t;
    }
    static std::vector<u8> area(i16 x, i16 y, i32 cx, i32 cy) {
        Bytes a(16);
        a.u16_(2, static_cast<u16>(x));
        a.u16_(6, static_cast<u16>(y));
        a.u32_(8, static_cast<u32>(cx));
        a.u32_(12, static_cast<u32>(cy));
        return a.b;
    }
    std::string attr_text(GuestAddr t, const MfGuid& k) {
        for (const auto& it : items(t)) if (it.key == k) return value_text(it);
        return "absent(c00d36e6)";
    }
    void rate_row(u64 a) {
        const GuestAddr pn = alloc(4), pd = alloc(4);
        fill(pn, 4, 0xCC);
        fill(pd, 4, 0xCC);
        const u32 hr_ = h().average_time_to_frame_rate(marshaler, a, pn, pd);
        put(fmt("MFAverageTimePerFrameToFrameRate(%llu) -> %08x %u/%u", static_cast<unsigned long long>(a), hr_, rd32(pn),
                rd32(pd)));
    }
};

TEST_P(MfTypesProbeTest, StructSizesMatchRecording) {
    const Recording r = rec();
    EXPECT_EQ("sizeof(MPEG1VIDEOINFO)=" + r.fact("sizeof(MPEG1VIDEOINFO)="),
              fmt("sizeof(MPEG1VIDEOINFO)=%u sizeof(MPEG2VIDEOINFO)=%u sizeof(HEAACWAVEINFO)=30",
                  mfconv::kMpeg1VideoInfoSize, mfconv::kMpeg2VideoInfoSize));
}

TEST_P(MfTypesProbeTest, WaveFormatConversionsMatchRecording) {
    const Recording r = rec();
    {
        Bytes w = wfx(1, 1, 8000, 8000, 1, 8, 0);
        wfx_from("PCM 8k/1/8", w, 18);
        w = wfx(1, 6, 8000, 96000, 12, 16, 0);
        wfx_from("PCM 8k/6/16 plain", w, 18);
        w = wfx(1, 2, 8000, 48000, 6, 24, 0);
        wfx_from("PCM 8k/2/24 plain", w, 18);
        w = wfx(1, 2, 8000, 64000, 8, 32, 0);
        wfx_from("PCM 8k/2/32 plain", w, 18);
        w = wfx(3, 2, 8000, 128000, 16, 64, 0);
        wfx_from("FLOAT 8k/2/64 plain", w, 18);
        w = wfx(1, 2, 0, 32000, 4, 16, 0);
        wfx_from("PCM rate 0", w, 18);
        w = wfx(1, 0, 8000, 32000, 4, 16, 0);
        wfx_from("PCM channels 0", w, 18);
    }
    {
        Bytes x = wfx(0xFFFE, 2, 48000, 192000, 4, 16, 22, 40);
        x.u16_(18, 16);
        x.u32_(20, 3);
        x.guid_(24, MFAudioFormat_PCM);
        wfx_from("EXT PCM 2/16 mask 3", x, 40);
        x.u32_(20, 0);
        wfx_from("EXT PCM 2/16 mask 0", x, 40);
        x.u32_(20, 3);
        x.u16_(18, 0);
        wfx_from("EXT PCM 2/16 valid 0", x, 40);
        x.u16_(18, 16);
        x.guid_(24, P_SUB);
        wfx_from("EXT probe subformat", x, 40);
        x.guid_(24, MFAudioFormat_Float);
        x.u16_(14, 32);
        x.u16_(12, 8);
        x.u32_(8, 384000);
        x.u16_(18, 32);
        wfx_from("EXT FLOAT 2/32 mask 3", x, 40);
    }
    {
        Bytes x = wfx(0xFFFE, 2, 48000, 192000, 4, 16, 30, 48);
        x.u16_(18, 16);
        x.u32_(20, 3);
        x.guid_(24, MFAudioFormat_PCM);
        x.b[40] = 0x11;
        x.b[47] = 0x77;
        wfx_from("EXT PCM cbSize 30", x, 48);
    }
    {
        Bytes w = wfx(2, 2, 22050, 22311, 1024, 4, 32, 50);
        for (int i = 0; i < 32; ++i) w.b[18 + i] = static_cast<u8>(i * 7 + 1);
        w.b[18] = 0xF4;
        w.b[19] = 0x03;
        wfx_from("ADPCM 22k/2 cbSize 32", w, 50);
        w.u16_(0, 0x0161);
        w.u16_(14, 16);
        w.u16_(12, 2973);
        w.u16_(16, 10);
        wfx_from("WMA2 cbSize 10", w, 28);
        w.u16_(0, 0x0092);
        w.u16_(16, 0);
        w.u16_(12, 4);
        w.u16_(14, 16);
        wfx_from("AC3 SPDIF", w, 18);
    }
    {
        Bytes he = wfx(0x1610, 2, 44100, 24000, 1, 16, 12, 30);
        he.u16_(18, 1);
        he.u16_(20, 0x29);
        wfx_from("HEAAC ADTS no ASC", he, 30);
        he.u16_(0, 0x00FF);
        he.u16_(16, 0);
        wfx_from("RAW_AAC1 cbSize 0", he, 18);
    }
    {
        const std::vector<u8> ud = {1, 0, 0xfe, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x11, 0x90};
        const std::vector<u8> ud4 = {9, 8, 7, 6};
        type_to_wfx("Float 2/32", audio_type(&MFAudioFormat_Float, 48000, 2, 32, 8, 384000));
        type_to_wfx("PCM no fields", audio_type(&MFAudioFormat_PCM, 0, 0, 0, 0, 0));
        GuestAddr t = audio_type(&MFAudioFormat_PCM, 48000, 2, 16, 4, 192000);
        set_u32(t, MF_MT_AUDIO_CHANNEL_MASK, 3);
        type_to_wfx("PCM 2/16 mask 3", t);
        t = audio_type(&MFAudioFormat_PCM, 48000, 2, 16, 4, 192000);
        set_u32(t, MF_MT_AUDIO_VALID_BITS_PER_SAMPLE, 16);
        type_to_wfx("PCM 2/16 valid 16", t);
        type_to_wfx("PCM 1/32", audio_type(&MFAudioFormat_PCM, 48000, 1, 32, 4, 192000));
        type_to_wfx("PCM 3/16", audio_type(&MFAudioFormat_PCM, 48000, 3, 16, 6, 288000));
        t = audio_type(&MFAudioFormat_PCM, 48000, 2, 16, 4, 192000);
        set_u32(t, MF_MT_AUDIO_SAMPLES_PER_BLOCK, 7);
        type_to_wfx("PCM samples per block 7", t);
        t = audio_type(&MFAudioFormat_PCM, 0, 2, 16, 4, 192000);
        set_double(t, MF_MT_AUDIO_FLOAT_SAMPLES_PER_SECOND, 44100.5);
        type_to_wfx("PCM float rate only", t);
        t = audio_type(&MFAudioFormat_AAC, 48000, 2, 16, 1, 16000);
        set_blob(t, MF_MT_USER_DATA, ud);
        type_to_wfx("AAC user data 14", t);
        t = audio_type(&MFAudioFormat_AAC, 48000, 2, 16, 1, 16000);
        set_u32(t, MF_MT_AAC_PAYLOAD_TYPE, 1);
        set_u32(t, MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, 0x29);
        type_to_wfx("AAC no user data payload 1", t);
        type_to_wfx("MP3 no user data", audio_type(&MFAudioFormat_MP3_G, 44100, 2, 0, 1, 16000));
        const MfGuid base5a = base_with(0x5A5A);
        t = audio_type(&MFAudioFormat_Base, 48000, 2, 16, 4, 192000);
        set_guid(t, MF_MT_SUBTYPE, base5a);
        set_blob(t, MF_MT_USER_DATA, ud4);
        type_to_wfx("base 0x5a5a user data 4", t);
        type_to_wfx("probe subtype", audio_type(&P_SUB, 48000, 2, 16, 4, 192000));
        type_to_wfx("no subtype", audio_type(nullptr, 48000, 2, 16, 4, 192000));
        t = new_type();
        set_guid(t, MF_MT_SUBTYPE, MFAudioFormat_PCM);
        type_to_wfx("no major", t);
        t = audio_type(&MFAudioFormat_PCM, 48000, 2, 16, 4, 192000);
        set_blob(t, MF_MT_USER_DATA, ud4);
        type_to_wfx("PCM user data 4", t);
        t = audio_type(&MFAudioFormat_PCM, 48000, 2, 16, 4, 192000);
        set_u32(t, MF_MT_AUDIO_CHANNEL_MASK, 3);
        set_blob(t, MF_MT_USER_DATA, ud4);
        type_to_wfx("PCM mask 3 user data 4", t);
    }
    {
        const Bytes w = wfx(1, 2, 48000, 192000, 4, 16, 0);
        const GuestAddr t = audio_type(&MFAudioFormat_PCM, 48000, 2, 16, 4, 192000);
        GuestAddr po = out_ptr(), pc = alloc(4);
        row_seh("MFCreateWaveFormatExFromMFMediaType(NULL type)", h().create_wave_format_ex(marshaler, 0, po, pc, 0));
        row_seh("MFCreateWaveFormatExFromMFMediaType(NULL out)", h().create_wave_format_ex(marshaler, t, 0, pc, 0));
        po = out_ptr();
        const u32 hs = h().create_wave_format_ex(marshaler, t, po, 0, 0);
        row_seh("MFCreateWaveFormatExFromMFMediaType(NULL size)", hs);
        if (hs == S_OK_HR) mgr.services().task_free(static_cast<GuestAddr>(rd_ptr(po)));
        row_seh("MFInitMediaTypeFromWaveFormatEx(NULL type)", init_wfx(0, w, 18));
        po = out_ptr();
        const u32 ha = h().create_audio_media_type(marshaler, 0, po);
        row_seh("MFCreateAudioMediaType(NULL wfx)", ha);
        if (ha == S_OK_HR) (void)release(MfIface::AudioMediaType, static_cast<GuestAddr>(rd_ptr(po)));
        row_seh("MFCreateAudioMediaType(NULL out)", h().create_audio_media_type(marshaler, put_bytes(w.b), 0));
        Bytes x = wfx(0xFFFE, 6, 48000, 576000, 12, 16, 22, 40);
        x.u16_(18, 16);
        x.u32_(20, 0x3F);
        x.guid_(24, MFAudioFormat_PCM);
        po = out_ptr();
        const u32 he = h().create_audio_media_type(marshaler, put_bytes(x.b), po);
        put(fmt("MFCreateAudioMediaType(EXT 6ch) -> %08x", he));
        const GuestAddr a = static_cast<GuestAddr>(rd_ptr(po));
        GuestAddr g = static_cast<GuestAddr>(method(MfIface::AudioMediaType, a, 38));
        put(hex("MFCreateAudioMediaType(EXT 6ch) GetAudioFormat bytes", read_bytes(g, 18 + memory.read_u16(g + 16).value())));
        dump("MFCreateAudioMediaType(EXT 6ch)", a);
        EXPECT_EQ(hr(MfIface::AudioMediaType, a, 21, {put_guid(MF_MT_AUDIO_NUM_CHANNELS), 2}), S_OK_HR);
        g = static_cast<GuestAddr>(method(MfIface::AudioMediaType, a, 38));
        put(fmt("GetAudioFormat after SetUINT32(channels 2): ch=%u", g ? memory.read_u16(g + 2).value() : 0u));
        EXPECT_EQ(release(MfIface::AudioMediaType, a), 0u);
        release_type(t);
    }
    compare(r, "WAVEFORMATEX conversions");
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
    EXPECT_TRUE(task_live.empty());
}

TEST_P(MfTypesProbeTest, VideoInfoConversionsMatchRecording) {
    const Recording r = rec();
    Bytes v = base_vih(320, 240, 32, 0);
    v.rect(0, 8, 0, 312, 240);
    vih_case("RGB32 bottom-up rcSource 8,0,312,240", v, 88, nullptr, false);
    v.rect(16, 0, 0, 640, 480);
    vih_case("RGB32 bottom-up rcSource 8,0,312,240 rcTarget 640x480", v, 88, nullptr, false);
    v = base_vih(320, -240, 32, 0);
    v.rect(0, 0, 0, 320, 240);
    vih_case("RGB32 top-down rcSource full", v, 88, nullptr, false);
    v.rect(0, 0, 0, 0, 0);
    vih_case("RGB32 top-down rcSource empty", v, 88, nullptr, false);
    v.rect(0, 16, 8, 304, 232);
    vih_case("RGB32 top-down rcSource 16,8,304,232", v, 88, nullptr, false);
    v = base_vih(320, 240, 32, 0);
    v.rect(16, 0, 0, 320, 240);
    vih_case("RGB32 bottom-up rcTarget only", v, 88, nullptr, false);
    vih_case("RGB24", base_vih(320, 240, 24, 0), 88, nullptr, false);
    vih_case("RGB 16 BI_RGB", base_vih(320, 240, 16, 0), 88, nullptr, false);
    vih_case("RGB 16 BI_BITFIELDS", base_vih(320, 240, 16, 3), 88, nullptr, false);
    vih_case("RGB8 no palette", base_vih(320, 240, 8, 0), 88, nullptr, false);
    {
        Bytes p = base_vih(64, 48, 8, 0);
        p.b.resize(88 + 16);
        p.u32_(48 + 32, 4);
        for (int i = 0; i < 16; ++i) p.b[88 + i] = static_cast<u8>(0x10 + i);
        vih_case("RGB8 palette 4", p, 104, nullptr, false);
        vih_case("RGB8 palette 4 cb without palette", p, 88, nullptr, false);
    }
    vih_case("YUY2 negative height", base_vih(320, -240, 16, kFourccYUY2), 88, nullptr, false);
    v = base_vih(320, 240, 12, kFourccNV12);
    v.u32_(68, 12345);
    vih_case("NV12 biSizeImage 12345", v, 88, nullptr, false);
    v.u32_(68, 0);
    v.u64_(40, 0);
    v.u32_(32, 0);
    v.u32_(36, 5);
    vih_case("NV12 no time no bitrate error 5", v, 88, nullptr, false);
    v = base_vih(320, 240, 24, fcc("H264"));
    v.u32_(32, 2000000);
    v.u32_(68, 9999);
    vih_case("H264 compressed", v, 88, nullptr, false);
    v = base_vih(320, 240, 32, 0);
    vih_case("RGB32 explicit subtype ARGB32", v, 88, &MFVideoFormat_ARGB32, false);
    vih_case("RGB32 explicit probe subtype", v, 88, &P_SUB, false);
    vih_case("RGB32 cb 0", v, 0, nullptr, false);
    {
        const GuestAddr t = new_type();
        row_seh("MFInitMediaTypeFromVideoInfoHeader(NULL vih)", h().init_from_video_info_header(marshaler, t, 0, 88, 0, false));
        release_type(t);
    }
    {
        const u32 ilace[] = {0, 1, 5, 3, 7, 0x31, 5, 0x45};
        Bytes v2(112);
        for (u32 f : ilace) {
            v2 = vih_bytes(720, 576, 12, kFourccNV12, 0, true);
            v2.u64_(40, 400000);
            v2.u32_(48, f);
            v2.u32_(56, 16);
            v2.u32_(60, 9);
            vih_case(fmt("NV12 720x576 16:9 interlace 0x%x", f), v2, 112, nullptr, true);
        }
        v2.u32_(48, 0);
        v2.u32_(56, 0);
        v2.u32_(60, 0);
        vih_case("NV12 aspect 0:0", v2, 112, nullptr, true);
        v2.u32_(56, 4);
        v2.u32_(60, 3);
        v2.u32_(64, 1u | 0x80u | (1u << 8) | (2u << 12) | (3u << 15) | (2u << 20) | (4u << 22) | (5u << 27));
        vih_case("NV12 color info", v2, 112, nullptr, true);
        v2.u32_(64, 1u | 4u);
        vih_case("NV12 pad 16x9", v2, 112, nullptr, true);
        v2.u32_(64, 0);
        v2.u32_(52, 1);  // AMCOPYPROTECT_RestrictDuplication
        vih_case("NV12 copy protect", v2, 112, nullptr, true);
        v2.u32_(52, 0);
        v2.rect(0, 0, 0, 704, 576);
        vih_case("NV12 rcSource 704", v2, 112, nullptr, true);
        vih_case("NV12 cb short", v2, 111, nullptr, true);
    }
    {
        Bytes m2(136 + 16);
        m2.u64_(40, 333667);
        m2.u32_(56, 4);
        m2.u32_(60, 3);
        m2.u32_(72, 40);
        m2.u32_(76, 1280);
        m2.u32_(80, 720);
        m2.u32_(32, 4000000);
        m2.u32_(112, 0x1234);
        m2.u32_(120, 100);
        m2.u32_(124, 31);
        m2.u32_(128, 4);
        m2.u32_(116, 16);
        for (int i = 0; i < 16; ++i) m2.b[132 + i] = static_cast<u8>(0xA0 + i);
        const MfGuid h264 = base_with(fcc("H264"));
        GuestAddr t = new_type();
        u32 hr_ = h().init_from_mpeg_video_info(marshaler, t, put_bytes(m2.b), 136 - 4 + 16, put_guid(h264), true);
        put(fmt("mpeg2 H264 720p flags 4 -> %08x", hr_));
        if (hr_ == S_OK_HR) dump("mpeg2 H264 720p flags 4", t);
        release_type(t);
        t = new_type();
        hr_ = h().init_from_mpeg_video_info(marshaler, t, put_bytes(m2.b), 136 - 4 + 15, put_guid(h264), true);
        put(fmt("mpeg2 cb one short of the sequence header -> %08x", hr_));
        release_type(t);
        t = new_type();
        hr_ = h().init_from_mpeg_video_info(marshaler, t, put_bytes(m2.b), 136 - 4 + 16, 0, true);
        put(fmt("mpeg2 NULL subtype -> %08x", hr_));
        if (hr_ == S_OK_HR) dump("mpeg2 NULL subtype", t);
        release_type(t);
    }
    {
        Bytes m1(104 + 8);
        m1.u64_(40, 400000);
        m1.u32_(32, 1150000);
        m1.u32_(48, 40);
        m1.u32_(52, 352);
        m1.u32_(56, 288);
        m1.u32_(88, 0x55);
        const GuestAddr t = new_type();
        const u32 hr_ = h().init_from_mpeg_video_info(marshaler, t, put_bytes(m1.b), 104, 0, false);
        put(fmt("mpeg1 no seq NULL subtype -> %08x", hr_));
        if (hr_ == S_OK_HR) dump("mpeg1 no seq NULL subtype", t);
        release_type(t);
    }
    compare(r, "VIDEOINFOHEADER conversions");
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

TEST_P(MfTypesProbeTest, MfVideoFormatConversionsMatchRecording) {
    const Recording r = rec();
    auto set32 = [](std::vector<u8>& f, usize at, u32 v) { std::memcpy(f.data() + at, &v, 4); };
    auto set64 = [](std::vector<u8>& f, usize at, u64 v) { std::memcpy(f.data() + at, &v, 8); };
    std::vector<u8> f = vf_init_rgb(64, 48, 22);
    vf_case("RGB32 64x48", f);
    set64(f, 112, 0x80000);
    vf_case("RGB32 64x48 bottom-up flag", f);
    set64(f, 112, 0x20000 | 0x80 | 2);
    f[94] = 4;
    set32(f, 100, 56);
    set32(f, 104, 48);
    vf_case("RGB32 64x48 pan scan + flags", f);
    f = vf_init_rgb(64, 48, 22);
    set64(f, 112, 0x20 | 0x40 | (3 << 2));
    vf_case("RGB32 64x48 protected + content hint", f);
    f = vf_init_rgb(64, 48, 22);
    for (usize at : {68u, 72u, 84u, 88u, 48u, 52u, 16u, 20u}) set32(f, at, 0);
    vf_case("RGB32 64x48 empty areas fps par", f);
    f = vf_init(8);
    {
        const MfGuid h264 = base_with(fcc("H264"));
        std::memcpy(f.data() + 120, &h264, 16);
    }
    set32(f, 160, 0);
    set64(f, 136, 8000000);
    set64(f, 144, 3);
    set32(f, 152, 60);
    vf_case("H264 1080i compressed", f);
    f.assign(176, 0);
    set32(f, 0, 176);
    {
        const MfGuid nv12 = base_with(kFourccNV12);
        std::memcpy(f.data() + 120, &nv12, 16);
    }
    vf_case("NV12 all zero", f);
    {
        std::vector<u8> z(176, 0);
        set32(z, 0, 100);
        const GuestAddr t = new_type();
        put(fmt("vf dwSize 100 cb 176 -> %08x", h().init_from_mf_video_format(marshaler, t, put_bytes(z), 176)));
        release_type(t);
    }
    const char* names[] = {"stride -256", "stride 512", "pan scan enabled", "apertures", "bitrate keyframe", "color",
                           "drm pad hint", "interlace field", "palette", "compressed H264", "original 4cc"};
    for (int i = 0; i < 11; ++i) {
        const int which = i + 1;
        const GuestAddr t = new_type();
        set_guid(t, MF_MT_MAJOR_TYPE, MFMediaType_Video);
        set_guid(t, MF_MT_SUBTYPE, which == 10 ? base_with(fcc("H264")) : which == 9 ? MFVideoFormat_RGB8 : MFVideoFormat_RGB32);
        set_pair(t, MF_MT_FRAME_SIZE, 64, 48);
        switch (which) {
            case 1: set_u32(t, MF_MT_DEFAULT_STRIDE, static_cast<u32>(-256)); break;
            case 2: set_u32(t, MF_MT_DEFAULT_STRIDE, 512); break;
            case 3: set_u32(t, MF_MT_PAN_SCAN_ENABLED, 1); break;
            case 4:
                set_blob(t, MF_MT_GEOMETRIC_APERTURE, area(4, 2, 56, 44));
                set_blob(t, MF_MT_MINIMUM_DISPLAY_APERTURE, area(4, 2, 50, 44));
                set_blob(t, MF_MT_PAN_SCAN_APERTURE, area(4, 2, 40, 44));
                break;
            case 5:
                set_u32(t, MF_MT_AVG_BITRATE, 123456);
                set_u32(t, MF_MT_AVG_BIT_ERROR_RATE, 7);
                set_u32(t, MF_MT_MAX_KEYFRAME_SPACING, 30);
                break;
            case 6:
                set_u32(t, MF_MT_VIDEO_CHROMA_SITING, 6);
                set_u32(t, MF_MT_TRANSFER_FUNCTION, 5);
                set_u32(t, MF_MT_VIDEO_PRIMARIES, 4);
                set_u32(t, MF_MT_YUV_MATRIX, 2);
                set_u32(t, MF_MT_VIDEO_LIGHTING, 3);
                set_u32(t, MF_MT_VIDEO_NOMINAL_RANGE, 2);
                break;
            case 7:
                set_u32(t, MF_MT_DRM_FLAGS, 2);          // MFVideoDRMFlag_DigitallyProtected
                set_u32(t, MF_MT_PAD_CONTROL_FLAGS, 2);  // MFVideoPadFlag_PAD_TO_16x9
                set_u32(t, MF_MT_SOURCE_CONTENT_HINT, 1);  // MFVideoSrcContentHintFlag_16x9
                break;
            case 8: set_u32(t, MF_MT_INTERLACE_MODE, 4); break;
            case 9: set_blob(t, MF_MT_PALETTE, {1, 2, 3, 0, 4, 5, 6, 0}); break;
            case 10: set_u32(t, MF_MT_AVG_BITRATE, 500000); break;
            case 11: set_u32(t, MF_MT_ORIGINAL_4CC, fcc("YV12")); break;
        }
        auto [hr_, b] = to_vf(t);
        put(fmt("mt2vf %s -> %08x cb=%u", names[i], hr_, static_cast<u32>(b.size())));
        if (hr_ == S_OK_HR) put(hex(fmt("mt2vf %s bytes", names[i]), b));
        release_type(t);
    }
    {
        GuestAddr t = new_type();
        set_guid(t, MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        auto [h1, b1] = to_vf(t);
        put(fmt("mt2vf audio type -> %08x cb=%u", h1, static_cast<u32>(b1.size())));
        if (h1 == S_OK_HR) put(hex("mt2vf audio type bytes", b1));
        release_type(t);
        t = new_type();
        auto [h2, b2] = to_vf(t);
        put(fmt("mt2vf empty type -> %08x", h2));
        release_type(t);
        t = video_type(nullptr, 0, 0);
        set_guid(t, MF_MT_SUBTYPE, base_with(kFourccNV12));
        const GuestAddr pc = alloc(4), po = out_ptr();
        row_seh("MFCreateMFVideoFormatFromMFMediaType(NULL out)", h().create_mf_video_format(marshaler, t, 0, pc));
        const u32 h3 = h().create_mf_video_format(marshaler, t, po, 0);
        row_seh("MFCreateMFVideoFormatFromMFMediaType(NULL cb)", h3);
        if (h3 == S_OK_HR) mgr.services().task_free(static_cast<GuestAddr>(rd_ptr(po)));
        release_type(t);
    }
    compare(r, "MFVIDEOFORMAT conversions");
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
    EXPECT_TRUE(task_live.empty());
}

TEST_P(MfTypesProbeTest, AmMediaTypeConversionsMatchRecording) {
    const Recording r = rec();
    const MfGuid fmts[] = {MfGuid{}, FORMAT_VideoInfo, FORMAT_VideoInfo2, FORMAT_MFVideoFormat, FORMAT_MPEG2Video,
                           FORMAT_WaveFormatEx, FORMAT_MPEGVideo, FORMAT_None, P_FMT};
    {
        const GuestAddr t = rich_video();
        for (const MfGuid& f : fmts) am_round_trip("rich RGB32", t, f);
        release_type(t);
    }
    {
        const GuestAddr t = new_type();
        set_guid(t, MF_MT_MAJOR_TYPE, MFMediaType_Video);
        set_guid(t, MF_MT_SUBTYPE, base_with(fcc("H264")));
        set_pair(t, MF_MT_FRAME_SIZE, 640, 360);
        set_pair(t, MF_MT_FRAME_RATE, 30000, 1001);
        set_u32(t, MF_MT_MPEG2_PROFILE, 66);
        set_u32(t, MF_MT_MPEG2_LEVEL, 30);
        set_u32(t, MF_MT_MPEG2_FLAGS, 4);
        set_blob(t, MF_MT_MPEG_SEQUENCE_HEADER, {0, 0, 0, 1, 0x67, 0x42, 0, 0x1e});
        for (int i = 0; i < 5; ++i) am_round_trip("H264 seq 8", t, fmts[i]);
        release_type(t);
    }
    {
        GuestAddr t = audio_type(&MFAudioFormat_PCM, 48000, 6, 16, 12, 576000);
        set_u32(t, MF_MT_AUDIO_CHANNEL_MASK, 0x3F);
        am_round_trip("PCM 6ch", t, MfGuid{});
        release_type(t);
        t = audio_type(&MFAudioFormat_Float, 48000, 2, 32, 8, 384000);
        am_round_trip("Float 2ch", t, MfGuid{});
        release_type(t);
    }
    {
        const GuestAddr t = new_type();
        set_guid(t, MF_MT_MAJOR_TYPE, P_MAJ);
        set_guid(t, MF_MT_SUBTYPE, P_SUB);
        set_blob(t, MF_MT_USER_DATA, {1, 2, 3, 4, 5});
        set_u32(t, MF_MT_SAMPLE_SIZE, 99);
        am_round_trip("probe major user data", t, MfGuid{});
        am_round_trip("probe major user data", t, P_FMT);
        set_guid(t, MF_MT_AM_FORMAT_TYPE, P_FMT);
        am_round_trip("probe major user data am format", t, MfGuid{});
        release_type(t);
    }
    {
        mfconv::AmMediaType am;
        am.major = MFMediaType_Video;
        am.subtype = MEDIASUBTYPE_RGB32;
        am.fixed_size = 1;
        am.sample_size = 1;
        am.format_type = FORMAT_VideoInfo;
        am.format = base_vih(64, 48, 32, 0).b;
        am_init_from("VideoInfo RGB32 sample 1", am);
        am.subtype = base_with(kFourccYUY2);
        am_init_from("VideoInfo subtype YUY2 bmi RGB", am);
        am.format.resize(10);
        am_init_from("VideoInfo cbFormat 10", am);
        am.format_type = MfGuid{};
        am.format.clear();
        am_init_from("Video GUID_NULL no format", am);
        am.format_type = FORMAT_None;
        am_init_from("Video FORMAT_None", am);
        am.format_type = P_FMT;
        am.format = {6, 5, 4, 3, 2, 1};
        am.temporal = 1;
        am_init_from("Video probe format blob", am);
        am.major = P_MAJ;
        am.subtype = P_SUB;
        am_init_from("probe major probe format", am);
        am.major = MFMediaType_Audio;
        am.subtype = MFAudioFormat_PCM;
        am.format_type = FORMAT_WaveFormatEx;
        am.format = wfx(1, 2, 48000, 192000, 4, 16, 0).b;
        am.temporal = 0;
        am_init_from("Audio WaveFormatEx", am);
        am.subtype = MFAudioFormat_Float;
        am_init_from("Audio subtype float wfx PCM", am);
        const GuestAddr t = new_type();
        row_seh("MFInitMediaTypeFromAMMediaType(NULL am)", h().init_from_am_media_type(marshaler, t, 0));
        release_type(t);
    }
    {
        GuestAddr t = rich_video();
        auto rep = [&](const MfGuid& g, const std::string& name, bool print_free) {
            const GuestAddr ppv = out_ptr();
            const u32 hr_ = get_rep(MfIface::MediaType, t, g, ppv);
            if (hr_ != S_OK_HR) { am_dump(name, hr_, nullptr); return; }
            const GuestAddr am = static_cast<GuestAddr>(rd_ptr(ppv));
            const auto a = read_am(am);
            am_dump(name, hr_, &a);
            const u32 hf = free_rep(MfIface::MediaType, t, g, am);
            if (print_free) put(fmt("FreeRepresentation(FORMAT_VideoInfo) -> %08x", hf));
        };
        rep(FORMAT_VideoInfo, "GetRepresentation(FORMAT_VideoInfo) rich", true);
        rep(FORMAT_VideoInfo2, "GetRepresentation(FORMAT_VideoInfo2) rich", false);
        rep(FORMAT_MPEG2Video, "GetRepresentation(FORMAT_MPEG2Video) rich", false);
        rep(MfGuid{}, "GetRepresentation(GUID_NULL) rich", false);
        release_type(t);
        t = audio_type(&MFAudioFormat_PCM, 48000, 2, 16, 4, 192000);
        rep(AM_MEDIA_TYPE_REPRESENTATION, "GetRepresentation(AM) audio", false);
        release_type(t);
        t = new_type();
        rep(AM_MEDIA_TYPE_REPRESENTATION, "GetRepresentation(AM) empty type", false);
        release_type(t);
    }
    {
        const std::vector<u8> f = vf_init_rgb(64, 48, 22);
        GuestAddr po = out_ptr();
        ASSERT_EQ(h().create_video_media_type(marshaler, put_bytes(f), po), S_OK_HR);
        const GuestAddr v = static_cast<GuestAddr>(rd_ptr(po));
        auto vrep = [&](const MfGuid& g, i32 stride, const std::string& name) {
            const GuestAddr ppv = out_ptr();
            const u32 hr_ = get_rep(MfIface::VideoMediaType, v, g, ppv, 39, stride);
            if (hr_ != S_OK_HR) { am_dump(name, hr_, nullptr); return; }
            const GuestAddr am = static_cast<GuestAddr>(rd_ptr(ppv));
            const auto a = read_am(am);
            am_dump(name, hr_, &a);
            EXPECT_EQ(free_rep(MfIface::VideoMediaType, v, g, am), S_OK_HR);
        };
        for (i32 s : {0, 256, 512, -256, -512}) vrep(AM_MEDIA_TYPE_REPRESENTATION, s, fmt("GetVideoRepresentation(AM, %d)", s));
        vrep(FORMAT_VideoInfo, 0, "GetVideoRepresentation(FORMAT_VideoInfo, 0)");
        vrep(FORMAT_MFVideoFormat, -256, "GetVideoRepresentation(FORMAT_MFVideoFormat, -256)");
        vrep(P_FMT, 0, "GetVideoRepresentation(probe GUID, 0)");
        GuestAddr g = static_cast<GuestAddr>(method(MfIface::VideoMediaType, v, 38));
        put(hex("IMFVideoMediaType GetVideoFormat bytes", read_bytes(g, 176)));
        std::vector<u64> args{put_guid(MF_MT_FRAME_SIZE)};
        push64(args, (u64{32} << 32) | 24);
        EXPECT_EQ(hr(MfIface::VideoMediaType, v, 22, args), S_OK_HR);  // SetUINT64
        g = static_cast<GuestAddr>(method(MfIface::VideoMediaType, v, 38));
        put(fmt("GetVideoFormat after SetUINT64(frame size 32x24): w=%u", rd32(g + 8)));
        EXPECT_EQ(release(MfIface::VideoMediaType, v), 0u);
        po = out_ptr();
        const u32 hn = h().create_video_media_type(marshaler, 0, po);
        row_seh("MFCreateVideoMediaType(NULL format)", hn);
        if (hn == S_OK_HR) (void)release(MfIface::VideoMediaType, static_cast<GuestAddr>(rd_ptr(po)));
        po = out_ptr();
        row_seh("MFCreateVideoMediaTypeFromSubtype(NULL)", h().create_video_media_type_from_subtype(marshaler, 0, po));
        po = out_ptr();
        u32 hs = h().create_video_media_type_from_subtype(marshaler, put_guid(base_with(kFourccNV12)), po);
        GuestAddr sv = static_cast<GuestAddr>(rd_ptr(po));
        g = static_cast<GuestAddr>(method(MfIface::VideoMediaType, sv, 38));
        put(fmt("FromSubtype NV12 GetVideoFormat -> %08x %s", hs, g ? "set" : "null"));
        if (g) put(hex("FromSubtype NV12 GetVideoFormat bytes", read_bytes(g, 176)));
        (void)release(MfIface::VideoMediaType, sv);
        po = out_ptr();
        hs = h().create_video_media_type_from_subtype(marshaler, put_guid(P_SUB), po);
        put(fmt("FromSubtype probe subtype -> %08x", hs));
        sv = static_cast<GuestAddr>(rd_ptr(po));
        dump("FromSubtype probe subtype", sv);
        (void)release(MfIface::VideoMediaType, sv);
    }
    compare(r, "AM_MEDIA_TYPE conversions");
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
    EXPECT_TRUE(task_live.empty());
}

TEST_P(MfTypesProbeTest, FrameRateAndCompareEdgesMatchRecording) {
    const Recording r = rec();
    const u64 table[] = {166833, 333667, 417188, 166667, 333333, 200000, 400000, 416667, 417083, 333666, 166834, 200001, 1001000};
    const i64 deltas[] = {-1000, -100, -50, -20, -10, -5, -2, -1, 0, 1, 2, 5, 10, 20, 50, 100, 1000};
    for (u64 t : table)
        for (i64 d : deltas) rate_row(static_cast<u64>(static_cast<i64>(t) + d));
    for (u64 a : {3ull, 7ull, 9ull, 3333ull, 5000000ull, 30000000ull, 100000000ull, 4294967296ull, 0xFFFFFFFFFFFFFFFFull,
                  10000001ull, 9999999ull, 20000001ull}) {
        rate_row(a);
    }
    {
        const GuestAddr pd = alloc(4);
        row_seh("MFAverageTimePerFrameToFrameRate(NULL num)", h().average_time_to_frame_rate(marshaler, 333667, 0, pd));
    }
    compare(r, "Frame rate edges");
    const GuestAddr full = new_type(), part = new_type();
    auto cmp = [&](const char* n) { put(fmt("%s -> 00000000 %u", n, h().compare_full_to_partial(marshaler, full, part))); };
    set_guid(full, MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    set_guid(full, MF_MT_SUBTYPE, MFAudioFormat_PCM);
    set_u32(full, MF_MT_AUDIO_NUM_CHANNELS, 2);
    set_guid(part, MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    cmp("audio major only");
    set_u32(part, MF_MT_AUDIO_NUM_CHANNELS, 2);
    cmp("audio major + equal channels");
    set_u32(part, MF_MT_AUDIO_NUM_CHANNELS, 3);
    cmp("audio major + other channels");
    st(part).erase(marshaler, MF_MT_AUDIO_NUM_CHANNELS);
    set_u64(part, MF_MT_AUDIO_NUM_CHANNELS, 2);
    cmp("audio channels as UINT64");
    st(part).clear(marshaler);
    cmp("empty partial");
    st(full).clear(marshaler);
    set_guid(part, MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    cmp("empty full");
    release_type(full);
    release_type(part);
    compare(r, "Compare full to partial edges");
}

TEST_P(MfTypesProbeTest, FollowUpsMatchRecording) {
    const Recording r = rec();
    for (u32 i = 1; i <= 12; ++i) {
        const GuestAddr t = audio_type(&MFAudioFormat_PCM, 48000, i, 16, 2 * i, 96000 * i);
        auto [hr_, b] = to_wfx(t, 1);
        u32 mask = 0;
        if (hr_ == S_OK_HR && b.size() >= 40) std::memcpy(&mask, b.data() + 20, 4);
        put(fmt("default mask %u channels -> %08x mask=0x%x", i, hr_, mask));
        release_type(t);
    }
    {
        struct F { const char* n; u32 shift, bits; MfGuid key; };
        const F fields[] = {{"chroma", 8, 4, MF_MT_VIDEO_CHROMA_SITING}, {"range", 12, 3, MF_MT_VIDEO_NOMINAL_RANGE},
                            {"matrix", 15, 3, MF_MT_YUV_MATRIX}, {"lighting", 18, 4, MF_MT_VIDEO_LIGHTING},
                            {"primaries", 22, 5, MF_MT_VIDEO_PRIMARIES}, {"transfer", 27, 5, MF_MT_TRANSFER_FUNCTION}};
        for (const F& f : fields)
            for (u32 val = 1; val < (1u << f.bits); ++val) {
                Bytes v2 = vih_bytes(64, 48, 0, kFourccNV12, 0, true);
                v2.u32_(64, 1u | 0x80u | (val << f.shift));
                const GuestAddr t = new_type();
                const u32 hr_ = h().init_from_video_info_header(marshaler, t, put_bytes(v2.b), 112, 0, true);
                std::string s = fmt("vih2 %s=%u -> %08x", f.n, val, hr_);
                bool found = false;
                for (const auto& it : items(t)) if (it.key == f.key && it.vt == kVtUi4) { s += fmt(" value=%u", it.u32v); found = true; }
                if (!found) s += " absent";
                put(s);
                release_type(t);
            }
        Bytes v2 = vih_bytes(64, 48, 0, kFourccNV12, 0, true);
        auto one = [&](const char* name, u32 ctrl, const MfGuid& key, const char* label) {
            v2.u32_(64, ctrl);
            const GuestAddr t = new_type();
            const u32 hr_ = h().init_from_video_info_header(marshaler, t, put_bytes(v2.b), 112, 0, true);
            put(fmt("%s -> %08x %s=", name, hr_, label) + attr_text(t, key));
            release_type(t);
        };
        one("vih2 colorinfo without AMCONTROL_USED", 0x80u | (2u << 15), MF_MT_YUV_MATRIX, "matrix");
        one("vih2 fields without COLORINFO_PRESENT", 1u | (2u << 15), MF_MT_YUV_MATRIX, "matrix");
        one("vih2 pad 4x3", 1u | 2u, MF_MT_PAD_CONTROL_FLAGS, "pad");
    }
    {
        const MfGuid probe_key = P_SUB;
        auto keyed = [&]() { const GuestAddr t = new_type(); set_u32(t, probe_key, 77); return t; };
        GuestAddr t = keyed();
        (void)init_wfx(t, wfx(1, 2, 48000, 192000, 4, 16, 0), 18);
        put("probe key after MFInitMediaTypeFromWaveFormatEx: " + attr_text(t, probe_key));
        release_type(t);
        t = keyed();
        (void)h().init_from_video_info_header(marshaler, t, put_bytes(base_vih(64, 48, 32, 0).b), 88, 0, false);
        put("probe key after MFInitMediaTypeFromVideoInfoHeader: " + attr_text(t, probe_key));
        release_type(t);
        t = keyed();
        (void)h().init_from_mf_video_format(marshaler, t, put_bytes(vf_init_rgb(64, 48, 22)), 176);
        put("probe key after MFInitMediaTypeFromMFVideoFormat: " + attr_text(t, probe_key));
        release_type(t);
        t = keyed();
        mfconv::AmMediaType am;
        am.major = MFMediaType_Video;
        am.subtype = MEDIASUBTYPE_RGB32;
        const GuestAddr at = write_am(am);
        (void)h().init_from_am_media_type(marshaler, t, at);
        put("probe key after MFInitMediaTypeFromAMMediaType: " + attr_text(t, probe_key));
        release_type(t);
        t = keyed();
        (void)init_wfx(t, wfx(1, 0, 48000, 192000, 4, 16, 0), 16);
        put("probe key after a refused MFInitMediaTypeFromWaveFormatEx: " + attr_text(t, probe_key));
        release_type(t);
    }
    for (u64 a : {333667ull + 29, 333667ull + 30, 333667ull + 31, 333667ull - 30, 333667ull - 31, 100000001ull,
                  150000000ull, 999999999ull, 50000001ull, 99999999ull}) {
        rate_row(a);
    }
    for (u32 sd = 1; sd <= 9; ++sd) put(hex(fmt("MFInitVideoFormat(%u) bytes", sd), vf_init(sd)));
    put(hex("MFInitVideoFormat_RGB(640, 480, 22) bytes", vf_init_rgb(640, 480, 22)));
    {
        const GuestAddr p = alloc(176);
        fill(p, 176, 0xCC);
        put(fmt("MFInitVideoFormat_RGB(0, 0, 22) -> %08x", h().init_video_format_rgb(marshaler, p, 0, 0, 22)));
        put(hex("MFInitVideoFormat_RGB(0, 0, 22) bytes", read_bytes(p, 176)));
        fill(p, 176, 0xCC);
        put(fmt("MFInitVideoFormat_RGB(64, 48, NV12) -> %08x", h().init_video_format_rgb(marshaler, p, 64, 48, kFourccNV12)));
        put(hex("MFInitVideoFormat_RGB(64, 48, NV12) bytes", read_bytes(p, 176)));
    }
    {
        GuestAddr po = out_ptr();
        const u32 hv = h().create_video_media_type(marshaler, 0, po);
        const GuestAddr v = static_cast<GuestAddr>(rd_ptr(po));
        dump("MFCreateVideoMediaType(NULL) type", v);
        const GuestAddr g = static_cast<GuestAddr>(method(MfIface::VideoMediaType, v, 38));
        put(fmt("MFCreateVideoMediaType(NULL) -> %08x GetVideoFormat=%s", hv, g ? "set" : "null"));
        (void)release(MfIface::VideoMediaType, v);
        po = out_ptr();
        const u32 ha = h().create_audio_media_type(marshaler, 0, po);
        const GuestAddr a = static_cast<GuestAddr>(rd_ptr(po));
        const GuestAddr ga = static_cast<GuestAddr>(method(MfIface::AudioMediaType, a, 38));
        put(fmt("MFCreateAudioMediaType(NULL) -> %08x count=%u GetAudioFormat=%s", ha,
                static_cast<u32>(items(a).size()), ga ? "set" : "null"));
        (void)release(MfIface::AudioMediaType, a);
    }
    {
        const GuestAddr t = rich_video();
        row_seh("GetRepresentation(AM, NULL ppv)", get_rep(MfIface::MediaType, t, AM_MEDIA_TYPE_REPRESENTATION, 0));
        release_type(t);
    }
    compare(r, "Follow-ups");
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
    EXPECT_TRUE(task_live.empty());
}

INSTANTIATE_TEST_SUITE_P(, MfTypesProbeTest, ::testing::Bool(), bits_name);



} // namespace
