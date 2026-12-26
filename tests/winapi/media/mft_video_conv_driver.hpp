// Test helper: drives a video converter MFT (colour converter, video
// processor) exactly as tools/oracle_probe/mf_m5_converter_probe.c does
// (section_identity, video_types, video_stream_pair, one_output,
// drain_outputs, frame_text, write_frame) and prints rows in its grammar so a
// section compares literally with tests/oracle_data/
// mf_m5_converter_probe{64,32}.expected.
//
// Two artefacts of the probe are undone on the recorded side only:
//   - nm()'s rotating buffers alias the dump prefix of later rows ("CC after
//     NV12 out 4 MF_MT_INTERLACE_MODE out 5 count -> ..."): normalize()
//     keeps the converter's prefix and the row's last "in|out N" segment;
//   - rowt(..., GetOutputCurrentType(t, 0, &cur), cur ? "kept" : "cleared")
//     evaluates its arguments right to left under MSVC, so the text is
//     always "cleared" and the HRESULT is the fact: the helpers print the
//     same text.
#pragma once

#include "mft_audio_driver.hpp"

#include "media/codec/pixel_formats.hpp"
#include "winapi/media/mfplat/mf_buffers.hpp"
#include "winapi/media/mfplat/mf_media_type_helpers.hpp"
#include "winapi/media/mfplat/mf_samples.hpp"

#include <cstdarg>
#include <regex>

namespace vitreo::winapi::mftest {

inline MfGuid conv_parse_guid(const std::string& s) {
    MfGuid g{};
    std::string h;
    for (char c : s)
        if (std::isxdigit(static_cast<unsigned char>(c))) h += c;
    if (h.size() != 32) return g;
    g.data1 = static_cast<u32>(std::strtoul(h.substr(0, 8).c_str(), nullptr, 16));
    g.data2 = static_cast<u16>(std::strtoul(h.substr(8, 4).c_str(), nullptr, 16));
    g.data3 = static_cast<u16>(std::strtoul(h.substr(12, 4).c_str(), nullptr, 16));
    for (int i = 0; i < 8; ++i) g.data4[i] = static_cast<u8>(std::strtoul(h.substr(16 + 2 * i, 2).c_str(), nullptr, 16));
    return g;
}

inline void conv_diff_rows(const std::vector<std::string>& got, const std::vector<std::string>& want, const std::string& what = "") {
    EXPECT_EQ(got.size(), want.size()) << what;
    int shown = 0;
    for (usize i = 0; i < std::max(got.size(), want.size()) && shown < 12; ++i) {
        const std::string g = i < got.size() ? got[i] : "<none>", w = i < want.size() ? want[i] : "<none>";
        if (g != w) {
            ADD_FAILURE() << what << " row " << i << "\n  got:  " << g << "\n  want: " << w;
            ++shown;
        }
    }
}

class MftVideoConvFixture : public MftAudioFixture {
protected:
    using Lines = std::vector<std::string>;
    static constexpr u32 W = 176, H = 144;

    Recording conv_rec() { return Recording::load("mf_m5_converter_probe", is64 ? 64 : 32); }
    /// A new converter (IMFTransform).
    virtual GuestAddr make_conv() = 0;
    virtual const char* conv_name() const = 0;

    static std::string fmt(const char* f, ...) __attribute__((format(printf, 1, 2))) {
        char b[2048];
        va_list ap;
        va_start(ap, f);
        std::vsnprintf(b, sizeof b, f, ap);
        va_end(ap);
        return b;
    }
    static void append(Lines& a, const Lines& b) { a.insert(a.end(), b.begin(), b.end()); }

    /// The probe's nm() aliasing undone (see the file comment).
    static std::string normalize(const std::string& l) {
        static const std::regex seg(R"( (?:(?:in|out) \d+ |(?:input|output) available \d+ -> ))");
        std::vector<usize> at;
        for (auto it = std::sregex_iterator(l.begin(), l.end(), seg); it != std::sregex_iterator(); ++it)
            at.push_back(static_cast<usize>(it->position()));
        if (at.size() < 2) return l;
        return l.substr(0, at.front()) + l.substr(at.back());
    }
    static Lines normalized(const Lines& ls) {
        Lines r;
        for (const auto& l : ls) r.push_back(normalize(l));
        return r;
    }

    // ---- names (mf_probe_common.h guid_name, short_sub) ----------------------------------
    struct VName {
        const char* n;
        u32 data1;
    };
    static constexpr u32 fcc(char a, char b, char c, char d) {
        return static_cast<u32>(static_cast<u8>(a)) | (static_cast<u32>(static_cast<u8>(b)) << 8) |
               (static_cast<u32>(static_cast<u8>(c)) << 16) | (static_cast<u32>(static_cast<u8>(d)) << 24);
    }
    /// The subtypes the probe's name table names (the recordings print the
    /// rest as fourcc-XXXX / base-tag-N / {guid}).
    static const std::vector<VName>& vnames() {
        static const std::vector<VName> v = {
            {"L8", 50}, {"L16", 81}, {"D16", 80}, {"IYUV", fcc('I', 'Y', 'U', 'V')}, {"YV12", fcc('Y', 'V', '1', '2')},
            {"NV12", fcc('N', 'V', '1', '2')}, {"NV21", fcc('N', 'V', '2', '1')}, {"420O", fcc('4', '2', '0', 'O')},
            {"P010", fcc('P', '0', '1', '0')}, {"P016", fcc('P', '0', '1', '6')}, {"UYVY", fcc('U', 'Y', 'V', 'Y')},
            {"YUY2", fcc('Y', 'U', 'Y', '2')}, {"Y210", fcc('Y', '2', '1', '0')}, {"Y216", fcc('Y', '2', '1', '6')},
            {"NV11", fcc('N', 'V', '1', '1')}, {"AYUV", fcc('A', 'Y', 'U', 'V')}, {"Y410", fcc('Y', '4', '1', '0')},
            {"ARGB32", 21}, {"RGB32", 22}, {"A2R10G10B10", 31}, {"Y416", fcc('Y', '4', '1', '6')},
            {"A16B16G16R16F", 113}, {"RGB24", 20}, {"I420", fcc('I', '4', '2', '0')}, {"YVYU", fcc('Y', 'V', 'Y', 'U')},
            {"RGB555", 24}, {"RGB565", 23}, {"RGB8", 41}, {"Y41P", fcc('Y', '4', '1', 'P')},
            {"Y41T", fcc('Y', '4', '1', 'T')}, {"Y42T", fcc('Y', '4', '2', 'T')},
        };
        return v;
    }
    static std::string vshort(const MfGuid& g) {
        if (mfguid::is_base(g)) {
            for (const auto& n : vnames())
                if (n.data1 == g.data1) return n.n;
            if (g.data1 < 0x10000) return "base-tag-" + std::to_string(g.data1);
            std::string s;
            for (int i = 0; i < 4; ++i) {
                const char c = static_cast<char>((g.data1 >> (8 * i)) & 0xFF);
                if (c < 0x20 || c >= 0x7F) s.clear();
                s += c;
            }
            if (s.size() == 4) return "fourcc-" + s;
        }
        return fmt("{%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}", g.data1, g.data2, g.data3, g.data4[0], g.data4[1],
                   g.data4[2], g.data4[3], g.data4[4], g.data4[5], g.data4[6], g.data4[7]);
    }
    /// guid_name for an attribute value ("MFVideoFormat_X" or "unnamed").
    static std::string vvalue_name(const MfGuid& g) {
        if (g == mfguid::MFMediaType_Video) return "MFMediaType_Video";
        const std::string s = vshort(g);
        if (s[0] == '{') return "unnamed";
        if (s.rfind("fourcc-", 0) == 0 || s.rfind("base-tag-", 0) == 0) return s;
        return "MFVideoFormat_" + s;
    }
    static MfGuid vsub(const std::string& s) {
        for (const auto& n : vnames())
            if (s == n.n) return mfguid::base_with(n.data1);
        if (s.rfind("fourcc-", 0) == 0) return mfguid::base_with(fcc(s[7], s[8], s[9], s[10]));
        if (s.rfind("base-tag-", 0) == 0) return mfguid::base_with(static_cast<u32>(std::stoul(s.substr(9))));
        return conv_parse_guid(s);
    }
    static std::string vattr_name(const MfGuid& k) {
        static const std::vector<std::pair<MfGuid, const char*>> names = {
            {mfguid::MF_MT_MAJOR_TYPE, "MF_MT_MAJOR_TYPE"}, {mfguid::MF_MT_SUBTYPE, "MF_MT_SUBTYPE"},
            {mfguid::MF_MT_FRAME_SIZE, "MF_MT_FRAME_SIZE"}, {mfguid::MF_MT_FRAME_RATE, "MF_MT_FRAME_RATE"},
            {mfguid::MF_MT_PIXEL_ASPECT_RATIO, "MF_MT_PIXEL_ASPECT_RATIO"}, {mfguid::MF_MT_INTERLACE_MODE, "MF_MT_INTERLACE_MODE"},
            {mfguid::MF_MT_ALL_SAMPLES_INDEPENDENT, "MF_MT_ALL_SAMPLES_INDEPENDENT"},
            {mfguid::MF_MT_FIXED_SIZE_SAMPLES, "MF_MT_FIXED_SIZE_SAMPLES"}, {mfguid::MF_MT_SAMPLE_SIZE, "MF_MT_SAMPLE_SIZE"},
            {mfguid::MF_MT_DEFAULT_STRIDE, "MF_MT_DEFAULT_STRIDE"}, {mfguid::MF_MT_GEOMETRIC_APERTURE, "MF_MT_GEOMETRIC_APERTURE"},
            {mfguid::MF_MT_MINIMUM_DISPLAY_APERTURE, "MF_MT_MINIMUM_DISPLAY_APERTURE"},
            {mfguid::MF_MT_PAN_SCAN_APERTURE, "MF_MT_PAN_SCAN_APERTURE"}, {mfguid::MF_MT_PALETTE, "MF_MT_PALETTE"},
            {mfguid::MF_MT_YUV_MATRIX, "MF_MT_YUV_MATRIX"}, {mfguid::MF_MT_VIDEO_NOMINAL_RANGE, "MF_MT_VIDEO_NOMINAL_RANGE"},
            {mfguid::MF_MT_VIDEO_CHROMA_SITING, "MF_MT_VIDEO_CHROMA_SITING"},
            {mfguid::MF_MT_VIDEO_PRIMARIES, "MF_MT_VIDEO_PRIMARIES"}, {mfguid::MF_MT_TRANSFER_FUNCTION, "MF_MT_TRANSFER_FUNCTION"},
            {mft::MF_MT_VIDEO_ROTATION, "MF_MT_VIDEO_ROTATION"},
        };
        for (const auto& [g, n] : names)
            if (g == k) return n;
        return vshort(k);
    }
    static std::string vvalue_text(const mfconv::Items& items, const MfGuid& key) {
        const auto* it = mfconv::find(items, key);
        if (!it) return "absent(c00d36e6)";
        switch (it->vt) {
            case kVtUi4: return fmt("u32=%u", it->u32v);
            case kVtUi8: return fmt("u64=%u,%u", static_cast<u32>(it->u64v >> 32), static_cast<u32>(it->u64v));
            case kVtClsid: return "guid=" + vvalue_name(it->guid);
            case kVtBlob: return fmt("blob len=%zu", it->blob.size());
            default: return fmt("type=%u", it->vt);
        }
    }
    Lines vdump(const std::string& prefix, const mfconv::Items& items) {
        Lines r{prefix + " count -> 00000000 " + std::to_string(items.size())};
        for (const auto& it : items) r.push_back(prefix + " " + vattr_name(it.key) + " -> 00000000 " + vvalue_text(items, it.key));
        return r;
    }

    // ---- probe frames (layout_of, frame_geometry, write_frame, luma_at, read_bc) ---------
    enum Layout { L_NONE, L_NV12, L_PLANAR420, L_YV12, L_YUY2, L_UYVY, L_YVYU, L_AYUV, L_P010, L_RGB32, L_RGB24, L_RGB565, L_RGB555, L_RGB8, L_Y210, L_Y410, L_Y416, L_L8, L_L16, L_A2R10G10B10 };
    static Layout layout_of(const MfGuid& s) {
        const std::string n = vshort(s);
        if (n == "NV12") return L_NV12;
        if (n == "I420" || n == "IYUV") return L_PLANAR420;
        if (n == "YV12") return L_YV12;
        if (n == "YUY2") return L_YUY2;
        if (n == "UYVY") return L_UYVY;
        if (n == "YVYU") return L_YVYU;
        if (n == "AYUV") return L_AYUV;
        if (n == "P010" || n == "P016") return L_P010;
        if (n == "RGB32" || n == "ARGB32") return L_RGB32;
        if (n == "RGB24") return L_RGB24;
        if (n == "RGB565") return L_RGB565;
        if (n == "RGB555") return L_RGB555;
        if (n == "RGB8") return L_RGB8;
        if (n == "Y210" || n == "Y216") return L_Y210;
        if (n == "Y410") return L_Y410;
        if (n == "Y416") return L_Y416;
        if (n == "L8") return L_L8;
        if (n == "L16") return L_L16;
        if (n == "A2R10G10B10") return L_A2R10G10B10;
        return L_NONE;
    }
    static void frame_geometry(Layout l, u32 w, u32 h, i32& s, u32& n) {
        switch (l) {
            case L_NV12: case L_PLANAR420: case L_YV12: s = static_cast<i32>(w); n = w * h * 3 / 2; break;
            case L_YUY2: case L_UYVY: case L_YVYU: s = static_cast<i32>(w * 2); n = w * 2 * h; break;
            case L_AYUV: case L_RGB32: case L_Y410: case L_A2R10G10B10: s = static_cast<i32>(w * 4); n = w * 4 * h; break;
            case L_P010: s = static_cast<i32>(w * 2); n = w * 2 * h * 3 / 2; break;
            case L_RGB24: s = static_cast<i32>((w * 3 + 3) & ~3u); n = static_cast<u32>(s) * h; break;
            case L_RGB565: case L_RGB555: case L_L16: s = static_cast<i32>((w * 2 + 3) & ~3u); n = static_cast<u32>(s) * h; break;
            case L_RGB8: case L_L8: s = static_cast<i32>((w + 3) & ~3u); n = static_cast<u32>(s) * h; break;
            case L_Y210: s = static_cast<i32>(w * 4); n = w * 4 * h; break;
            case L_Y416: s = static_cast<i32>(w * 8); n = w * 8 * h; break;
            default: s = 0; n = 0; break;
        }
    }
    static void write_frame(Layout l, u8* p, u32 w, u32 h, int index) {
        i32 s;
        u32 n;
        frame_geometry(l, w, h, s, n);
        for (u32 y = 0; y < h; ++y) {
            u8* r = p + static_cast<i64>(y) * s;
            for (u32 x = 0; x < w; ++x) {
                const int bar = y < 16 && x >= 16 && x < 144 ? (((index >> ((x - 16) / 16)) & 1) ? 2 : 1) : 0;
                const u8 yv = static_cast<u8>(bar == 2 ? 235 : bar == 1 ? 16 : 128);
                const u8 rgb = static_cast<u8>(bar == 2 ? 255 : bar == 1 ? 0 : 128);
                switch (l) {
                    case L_NV12: case L_PLANAR420: case L_YV12: case L_L8: r[x] = yv; break;
                    case L_YUY2: case L_YVYU: r[2 * x] = yv; r[2 * x + 1] = 128; break;
                    case L_UYVY: r[2 * x + 1] = yv; r[2 * x] = 128; break;
                    case L_AYUV: r[4 * x] = 128; r[4 * x + 1] = 128; r[4 * x + 2] = yv; r[4 * x + 3] = 255; break;
                    case L_P010: { const u16 v = static_cast<u16>(yv << 8); std::memcpy(r + 2 * x, &v, 2); break; }
                    case L_L16: { const u16 v = static_cast<u16>(rgb << 8); std::memcpy(r + 2 * x, &v, 2); break; }
                    case L_RGB32: r[4 * x] = rgb; r[4 * x + 1] = rgb; r[4 * x + 2] = rgb; r[4 * x + 3] = 255; break;
                    case L_RGB24: r[3 * x] = rgb; r[3 * x + 1] = rgb; r[3 * x + 2] = rgb; break;
                    case L_RGB565: { const u16 v = static_cast<u16>(((rgb >> 3) << 11) | ((rgb >> 2) << 5) | (rgb >> 3)); std::memcpy(r + 2 * x, &v, 2); break; }
                    case L_RGB555: { const u16 v = static_cast<u16>(((rgb >> 3) << 10) | ((rgb >> 3) << 5) | (rgb >> 3)); std::memcpy(r + 2 * x, &v, 2); break; }
                    case L_RGB8: r[x] = static_cast<u8>(bar == 2 ? 1 : bar == 1 ? 0 : 2); break;
                    default: break;
                }
            }
        }
        if (l == L_NV12 || l == L_PLANAR420 || l == L_YV12) std::memset(p + static_cast<u32>(s) * h, 128, w * h / 2);
        if (l == L_P010) {
            const u16 v = 0x8000;
            for (u32 i = 0; i < w * h / 2; ++i) std::memcpy(p + static_cast<u32>(s) * h + 2 * i, &v, 2);
        }
    }
    static int luma_at(Layout l, const u8* r, u32 x) {
        switch (l) {
            case L_NV12: case L_PLANAR420: case L_YV12: case L_L8: return r[x];
            case L_YUY2: case L_YVYU: return r[2 * x];
            case L_UYVY: return r[2 * x + 1];
            case L_AYUV: return r[4 * x + 2];
            case L_P010: case L_L16: return r[2 * x + 1];
            case L_Y210: return r[4 * x + 1];
            case L_Y410: { u32 v; std::memcpy(&v, r + 4 * x, 4); return static_cast<int>((v >> 12) & 0xFF); }
            case L_Y416: return r[8 * x + 3];
            case L_RGB32: return r[4 * x + 1];
            case L_A2R10G10B10: { u32 v; std::memcpy(&v, r + 4 * x, 4); return static_cast<int>((v >> 12) & 0xFF); }
            case L_RGB24: return r[3 * x + 1];
            case L_RGB565: { u16 v; std::memcpy(&v, r + 2 * x, 2); return ((v >> 5) & 63) << 2; }
            case L_RGB555: { u16 v; std::memcpy(&v, r + 2 * x, 2); return ((v >> 5) & 31) << 3; }
            default: return -1;
        }
    }
    static int read_bc(Layout l, const u8* base, i64 pitch, u32 w, bool mirror) {
        int v = 0;
        if (luma_at(l, base, 0) < 0) return -2;
        if (w < 144) return -1;
        for (int i = 0; i < 8; ++i) {
            unsigned sum = 0;
            for (int r = 4; r < 12; ++r)
                for (int c = 0; c < 8; ++c) {
                    u32 x = static_cast<u32>(16 + 16 * i + 4 + c);
                    if (mirror) x = w - 1 - x;
                    sum += static_cast<unsigned>(luma_at(l, base + r * pitch, x));
                }
            sum /= 64;
            if (sum > 160) v |= 1 << i;
            else if (sum >= 96) return -1;
        }
        return v;
    }
    static const char* pixel_class(Layout l, const u8* base, i64 pitch, u32 x, u32 y) {
        const int v = luma_at(l, base + static_cast<i64>(y) * pitch, x);
        if (v < 0) return "n/a";
        if (v < 64) return "border";
        if (v >= 96 && v <= 160) return "picture";
        return "other";
    }

    // ---- types and samples (vtype, vsample) ---------------------------------------------------
    GuestAddr vtype(const MfGuid& sub, u32 w, u32 h, u32 fn = 30, u32 fd = 1) {
        mfconv::Items t;
        mfconv::put_guid(t, mfguid::MF_MT_MAJOR_TYPE, mfguid::MFMediaType_Video);
        mfconv::put_guid(t, mfguid::MF_MT_SUBTYPE, sub);
        mfconv::put_pair(t, mfguid::MF_MT_FRAME_SIZE, w, h);
        mfconv::put_pair(t, mfguid::MF_MT_FRAME_RATE, fn, fd);
        mfconv::put_pair(t, mfguid::MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        mfconv::put_u32(t, mfguid::MF_MT_INTERLACE_MODE, 2);  // MFVideoInterlace_Progressive
        mfconv::put_u32(t, mfguid::MF_MT_ALL_SAMPLES_INDEPENDENT, 1);
        i32 stride;
        u32 size;
        frame_geometry(layout_of(sub), w, h, stride, size);
        if (stride) mfconv::put_u32(t, mfguid::MF_MT_DEFAULT_STRIDE, static_cast<u32>(stride));
        if (size) mfconv::put_u32(t, mfguid::MF_MT_SAMPLE_SIZE, size);
        if (vshort(sub) == "RGB8") {
            // Palette: 0 black, 1 white, 2 grey, rest black.
            std::vector<u8> pal(1024, 0);
            pal[4] = pal[5] = pal[6] = 255;
            pal[8] = pal[9] = pal[10] = 128;
            mfconv::put_blob(t, mfguid::MF_MT_PALETTE, pal);
        }
        return new_type(t);
    }
    GuestAddr vsample(const MfGuid& sub, u32 w, u32 h, int index, i64 time, i64 dur) {
        const Layout l = layout_of(sub);
        i32 stride;
        u32 size;
        frame_geometry(l, w, h, stride, size);
        if (!size) return 0;
        std::vector<u8> p(size, 0);
        write_frame(l, p.data(), w, h, index);
        const GuestAddr s = new_sample();
        add_buffer(s, mem_buffer(p.data(), p.size()));
        if (time >= 0) set_time(s, time);
        if (dur >= 0) set_duration(s, dur);
        return s;
    }
    std::optional<mfconv::Items> cur_type(GuestAddr t, bool input) {
        const GuestAddr o = out_ptr();
        if (T(t, input ? kTGetInputCurrentType : kTGetOutputCurrentType, {0, o}) != S_OK_HR) return std::nullopt;
        const GuestAddr mt = static_cast<GuestAddr>(rd_ptr(o));
        if (mt == 0) return std::nullopt;
        auto items = enumerated(mt);
        (void)release(MfIface::MediaType, mt);
        return items;
    }

    // ---- outputs (frame_text, one_output, drain_outputs) ---------------------------------------
    std::string frame_text(GuestAddr t, GuestAddr s) {
        const auto ot = cur_type(t, false);
        if (!ot) return "no-type";
        const MfGuid sub = mfconv::get_guid(*ot, mfguid::MF_MT_SUBTYPE).value_or(MfGuid{});
        const u64 fs = mfconv::get_u64(*ot, mfguid::MF_MT_FRAME_SIZE).value_or(0);
        const u32 w = static_cast<u32>(fs >> 32), h = static_cast<u32>(fs);
        i64 pitch = 0;
        if (auto st = mfconv::get_u32(*ot, mfguid::MF_MT_DEFAULT_STRIDE)) pitch = static_cast<i32>(*st);
        else {
            i32 s2;
            u32 n;
            frame_geometry(layout_of(sub), w, h, s2, n);
            pitch = s2;
        }
        auto so = mgr.table().find_as<MfSampleObject>(s);
        if (!so || so->buffers().empty()) return "no-buffer";
        auto b = mgr.table().find_as<MfBufferObject>(so->buffers()[0]);
        GuestAddr data = 0;
        if (!b || b->lock(marshaler, data) != S_OK_HR) return "no-buffer";
        const auto bytes = read_bytes(data, b->max_length());
        (void)b->unlock(marshaler);
        int bc = -2, mbc = -2;
        const char* corner = "n/a";
        if (w && h && !bytes.empty()) {
            const u8* base = pitch < 0 ? bytes.data() + static_cast<i64>(h - 1) * -pitch : bytes.data();
            const Layout l = layout_of(sub);
            bc = read_bc(l, base, pitch, w, false);
            mbc = read_bc(l, base, pitch, w, true);
            corner = pixel_class(l, base, pitch, 0, h - 1);
        }
        auto t2 = [](int v) { return v >= 0 ? std::to_string(v) : v == -1 ? std::string("amb") : std::string("n/a"); };
        return "bc=" + t2(bc) + " mbc=" + t2(mbc) + " corner=" + corner;
    }
    std::string vattr_names(GuestAddr s) {
        const auto items = mgr.table().find_as<MfSampleObject>(s)->attrs.items();
        if (items.empty()) return "none";
        std::string r;
        for (const auto& it : items) {
            const char* n = it.key == mft::MFSampleExtension_CleanPoint      ? "CleanPoint"
                            : it.key == mft::MFSampleExtension_Discontinuity ? "Discontinuity"
                            : it.key == mft::MFSampleExtension_DecodeTimestamp ? "DecodeTimestamp"
                            : it.key == mft::MFSampleExtension_Interlaced      ? "Interlaced"
                            : it.key == mft::MFSampleExtension_BottomFieldFirst ? "BottomFieldFirst"
                                                                             : "unnamed";
            if (!r.empty()) r += ",";
            r += n;
        }
        return r;
    }
    u32 vone_output(Lines& out, const std::string& prefix, GuestAddr t, u32 buffer_size) {
        const GuestAddr info = alloc(12);
        fill(info, 12, 0);
        (void)T(t, kTGetOutputStreamInfo, {0, info});
        const u32 oflags = rd32(info), cb = rd32(info + 4);
        const bool provides = (oflags & kMftOutputStreamProvidesSamples) != 0;
        GuestAddr s = 0;
        if (!provides) {
            const u32 n = buffer_size ? buffer_size : std::max<u32>(cb, 1024 * 1024);
            s = new_sample();
            add_buffer(s, mem_buffer(nullptr, 0, n));
        }
        const u32 sz = is64 ? 32 : 16;
        const GuestAddr db = alloc(sz);
        fill(db, sz, 0);
        EXPECT_TRUE(marshaler.write_ptr(db + (is64 ? 8 : 4), s).is_ok());
        const GuestAddr st = out_ptr();
        fill(st, 4, 0);
        const u32 h = T(t, kTProcessOutput, {0, 1, db, st});
        const u32 dstatus = rd32(db + (is64 ? 16 : 8));
        const GuestAddr got = static_cast<GuestAddr>(rd_ptr(db + (is64 ? 8 : 4)));
        const GuestAddr ev = static_cast<GuestAddr>(rd_ptr(db + (is64 ? 24 : 12)));
        if (ev) (void)release(MfIface::Collection, ev);
        if (h == S_OK_HR && got) {
            const GuestAddr tm = alloc(8), du = alloc(8), len = alloc(4);
            const u32 th = hr(MfIface::Sample, got, 35, {tm});
            const u32 dh = hr(MfIface::Sample, got, 37, {du});
            (void)hr(MfIface::Sample, got, 45, {len});
            out.push_back(fmt("%s out -> %08x status=0x%x flags=0x%x time=%s dur=%s len=%u attrs=%s %s", prefix.c_str(), h, rd32(st),
                              dstatus, th == S_OK_HR ? std::to_string(static_cast<i64>(rd64(tm))).c_str() : "none",
                              dh == S_OK_HR ? std::to_string(static_cast<i64>(rd64(du))).c_str() : "none", rd32(len),
                              vattr_names(got).c_str(), frame_text(t, got).c_str()));
        } else {
            out.push_back(fmt("%s out -> %08x status=0x%x flags=0x%x", prefix.c_str(), h, rd32(st), dstatus));
        }
        if (provides && got) (void)release(MfIface::Sample, got);
        if (s) (void)release(MfIface::Sample, s);
        return h;
    }
    void vdrain(Lines& out, const std::string& prefix, GuestAddr t) {
        for (int n = 0; n < 64 && vone_output(out, prefix, t, 0) == S_OK_HR; ++n) {}
    }

    // ---- stream info and status (mf_probe_common.h stream_info_rows / status_rows) -----------
    static std::string flags_of(u32 f, const std::vector<std::pair<u32, const char*>>& names) {
        if (!f) return "0";
        std::string r;
        for (const auto& [v, n] : names)
            if ((f & v) == v) {
                if (!r.empty()) r += "|";
                r += n;
                f &= ~v;
            }
        if (f) r += (r.empty() ? "" : "|") + fmt("0x%x", f);
        return r;
    }
    Lines vstream_info_rows(const std::string& prefix, GuestAddr t) {
        static const std::vector<std::pair<u32, const char*>> in_names = {
            {0x1, "MFT_INPUT_STREAM_WHOLE_SAMPLES"}, {0x2, "MFT_INPUT_STREAM_SINGLE_SAMPLE_PER_BUFFER"},
            {0x4, "MFT_INPUT_STREAM_FIXED_SAMPLE_SIZE"}, {0x8, "MFT_INPUT_STREAM_HOLDS_BUFFERS"},
            {0x100, "MFT_INPUT_STREAM_DOES_NOT_ADDREF"}, {0x200, "MFT_INPUT_STREAM_REMOVABLE"},
            {0x400, "MFT_INPUT_STREAM_OPTIONAL"}, {0x800, "MFT_INPUT_STREAM_PROCESSES_IN_PLACE"}};
        static const std::vector<std::pair<u32, const char*>> out_names = {
            {0x1, "MFT_OUTPUT_STREAM_WHOLE_SAMPLES"}, {0x2, "MFT_OUTPUT_STREAM_SINGLE_SAMPLE_PER_BUFFER"},
            {0x4, "MFT_OUTPUT_STREAM_FIXED_SAMPLE_SIZE"}, {0x8, "MFT_OUTPUT_STREAM_DISCARDABLE"},
            {0x10, "MFT_OUTPUT_STREAM_OPTIONAL"}, {0x100, "MFT_OUTPUT_STREAM_PROVIDES_SAMPLES"},
            {0x200, "MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES"}, {0x400, "MFT_OUTPUT_STREAM_LAZY_READ"},
            {0x800, "MFT_OUTPUT_STREAM_REMOVABLE"}};
        Lines r;
        const GuestAddr a = alloc(24);
        fill(a, 24, 0xCC);
        u32 h = T(t, kTGetInputStreamInfo, {0, a});
        if (h == S_OK_HR)
            r.push_back(fmt("%s GetInputStreamInfo -> %08x latency=%lld flags=%s size=%u lookahead=%u align=%u", prefix.c_str(), h,
                            static_cast<long long>(rd64(a)), flags_of(rd32(a + 8), in_names).c_str(), rd32(a + 12), rd32(a + 16),
                            rd32(a + 20)));
        else
            r.push_back(prefix + " GetInputStreamInfo -> " + hex8(h));
        fill(a, 24, 0xCC);
        h = T(t, kTGetOutputStreamInfo, {0, a});
        if (h == S_OK_HR)
            r.push_back(fmt("%s GetOutputStreamInfo -> %08x flags=%s size=%u align=%u", prefix.c_str(), h,
                            flags_of(rd32(a), out_names).c_str(), rd32(a + 4), rd32(a + 8)));
        else
            r.push_back(prefix + " GetOutputStreamInfo -> " + hex8(h));
        return r;
    }
    Lines vstatus_rows(const std::string& prefix, GuestAddr t) {
        Lines r;
        const GuestAddr a = alloc(4);
        fill(a, 4, 0xCC);
        u32 h = T(t, kTGetInputStatus, {0, a});
        r.push_back(prefix + " GetInputStatus -> " + hex8(h) + " " +
                    flags_of(h == S_OK_HR ? rd32(a) : 0, {{0x1, "MFT_INPUT_STATUS_ACCEPT_DATA"}}));
        fill(a, 4, 0xCC);
        h = T(t, kTGetOutputStatus, {a});
        r.push_back(prefix + " GetOutputStatus -> " + hex8(h) + " " +
                    flags_of(h == S_OK_HR ? rd32(a) : 0, {{0x1, "MFT_OUTPUT_STATUS_SAMPLE_READY"}}));
        return r;
    }

    // ---- video_types ---------------------------------------------------------------------------
    Lines list_rows(const std::string& prefix, GuestAddr t, bool output, std::vector<MfGuid>* subs, bool detail) {
        Lines r, d;
        std::string head = prefix + (output ? " output types:" : " input types:");
        u32 i = 0, h = S_OK_HR;
        for (; i < 96; ++i) {
            const GuestAddr o = out_ptr();
            h = T(t, output ? kTGetOutputAvailableType : kTGetInputAvailableType, {0, i, o});
            if (h != S_OK_HR) break;
            const GuestAddr mt = static_cast<GuestAddr>(rd_ptr(o));
            const auto items = enumerated(mt);
            const MfGuid st = mfconv::get_guid(items, mfguid::MF_MT_SUBTYPE).value_or(MfGuid{});
            head += " " + vshort(st);
            if (subs) subs->push_back(st);
            (void)release(MfIface::MediaType, mt);
        }
        r.push_back(head + fmt(" -> %08x count=%u", h, i));
        if (detail) append(r, dump_available(prefix, t, output));
        return r;
    }
    Lines dump_available(const std::string& prefix, GuestAddr t, bool output) {
        Lines r;
        for (u32 i = 0; i < 32; ++i) {
            const GuestAddr o = out_ptr();
            const u32 h = T(t, output ? kTGetOutputAvailableType : kTGetInputAvailableType, {0, i, o});
            if (h != S_OK_HR) {
                r.push_back(prefix + (output ? " output available " : " input available ") + std::to_string(i) + " -> " + hex8(h));
                break;
            }
            const GuestAddr mt = static_cast<GuestAddr>(rd_ptr(o));
            append(r, vdump(prefix + (output ? " out " : " in ") + std::to_string(i), enumerated(mt)));
            (void)release(MfIface::MediaType, mt);
        }
        return r;
    }
    /// video_types up to "== <C> conversions"; @p in_subs / @p out_subs receive the matrix's lists.
    Lines video_types_rows(std::vector<MfGuid>& in_subs, std::vector<MfGuid>& out_subs) {
        const std::string c = conv_name();
        Lines r;
        const GuestAddr t = make_conv();
        append(r, list_rows(c + " unconfigured", t, false, &in_subs, false));
        append(r, dump_available(c + " unconfigured", t, false));
        append(r, list_rows(c + " unconfigured", t, true, &out_subs, false));
        const GuestAddr o = vtype(mft::MFVideoFormat_RGB32, W, H), in = vtype(mft::MFVideoFormat_NV12, W, H);
        r.push_back(c + " SetOutputType(RGB32) before input -> " + hex8(T(t, kTSetOutputType, {0, o, 0})));
        r.push_back(c + " SetInputType(NULL) unconfigured -> " + hex8(T(t, kTSetInputType, {0, 0, 0})));
        r.push_back(c + " SetInputType(NV12) TEST_ONLY -> " + hex8(T(t, kTSetInputType, {0, in, kMftSetTypeTestOnly})));
        r.push_back(c + " GetInputCurrentType after TEST_ONLY -> " + hex8(T(t, kTGetInputCurrentType, {0, out_ptr()})));
        r.push_back(c + " SetInputType(NV12) -> " + hex8(T(t, kTSetInputType, {0, in, 0})));
        r.push_back(c + " GetOutputCurrentType after input -> " + hex8(T(t, kTGetOutputCurrentType, {0, out_ptr()})));
        append(r, list_rows(c + " after NV12", t, true, nullptr, false));
        append(r, dump_available(c + " after NV12", t, true));
        r.push_back(c + " SetOutputType(RGB32) TEST_ONLY -> " + hex8(T(t, kTSetOutputType, {0, o, kMftSetTypeTestOnly})));
        r.push_back(c + " GetOutputCurrentType after TEST_ONLY -> " + hex8(T(t, kTGetOutputCurrentType, {0, out_ptr()})));
        r.push_back(c + " SetOutputType(RGB32) -> " + hex8(T(t, kTSetOutputType, {0, o, 0})));
        append(r, vstream_info_rows(c + " NV12->RGB32", t));
        r.push_back(c + " change input to YUY2 with output set -> " + hex8(T(t, kTSetInputType, {0, vtype(mft::MFVideoFormat_YUY2, W, H), 0})));
        r.push_back(c + " output after input change -> " + hex8(T(t, kTGetOutputCurrentType, {0, out_ptr()})) + " cleared");
        r.push_back(c + " change input to NV12 352x288 with output set -> " +
                    hex8(T(t, kTSetInputType, {0, vtype(mft::MFVideoFormat_NV12, 352, 288), 0})));
        r.push_back(c + " output after size change -> " + hex8(T(t, kTGetOutputCurrentType, {0, out_ptr()})) + " cleared");
        r.push_back(c + " SetInputType(NULL) configured -> " + hex8(T(t, kTSetInputType, {0, 0, 0})));
        r.push_back(c + " output after SetInputType(NULL) -> " + hex8(T(t, kTGetOutputCurrentType, {0, out_ptr()})) + " cleared");
        r.push_back(c + " SetOutputType(NULL) -> " + hex8(T(t, kTSetOutputType, {0, 0, 0})));
        {
            mfconv::Items part;
            mfconv::put_guid(part, mfguid::MF_MT_MAJOR_TYPE, mfguid::MFMediaType_Video);
            mfconv::put_guid(part, mfguid::MF_MT_SUBTYPE, mft::MFVideoFormat_NV12);
            r.push_back(c + " SetInputType(NV12 without frame size) -> " + hex8(T(t, kTSetInputType, {0, new_type(part), 0})));
            mfconv::put_guid(part, mfguid::MF_MT_MAJOR_TYPE, mfguid::MFMediaType_Audio);
            r.push_back(c + " SetInputType(audio major) -> " + hex8(T(t, kTSetInputType, {0, new_type(part), 0})));
        }
        for (const auto& sz : std::vector<std::pair<u32, u32>>{{175, 143}, {1, 1}, {2, 2}, {4096, 2304}, {8192, 8192}, {16384, 16384}}) {
            const u32 h1 = T(t, kTSetInputType, {0, vtype(mft::MFVideoFormat_NV12, sz.first, sz.second), 0});
            const u32 h2 = T(t, kTSetOutputType, {0, vtype(mft::MFVideoFormat_RGB32, sz.first, sz.second), 0});
            r.push_back(fmt("%s size %ux%u NV12 in -> %08x RGB32 out -> %08x", c.c_str(), sz.first, sz.second, h1, h2));
            (void)T(t, kTSetOutputType, {0, 0, 0});
            (void)T(t, kTSetInputType, {0, 0, 0});
        }
        for (const auto& s : std::vector<MfGuid>(in_subs)) {
            const u32 h = T(t, kTSetInputType, {0, vtype(s, W, H), 0});
            r.push_back(fmt("%s SetInputType(%s %ux%u) -> %08x", c.c_str(), vshort(s).c_str(), W, H, h));
            if (h == S_OK_HR) {
                std::vector<MfGuid> subs;
                append(r, list_rows(c + " after " + vshort(s), t, true, &subs, false));
                for (const auto& g : subs)
                    if (std::find(out_subs.begin(), out_subs.end(), g) == out_subs.end()) out_subs.push_back(g);
            }
            (void)T(t, kTSetInputType, {0, 0, 0});
        }
        (void)release(MfIface::Transform, t);
        return r;
    }
    /// "== <C> conversions": every input x every output, same size and (scaled) 352x288.
    Lines conversion_rows(const std::vector<MfGuid>& in_subs, const std::vector<MfGuid>& out_subs, bool with_scaled) {
        const std::string c = conv_name();
        Lines r;
        for (int k = 0; k < (with_scaled ? 2 : 1); ++k) {
            const u32 ow = k ? 352 : W, oh = k ? 288 : H;
            for (const auto& s : in_subs) {
                const GuestAddr x = make_conv();
                const u32 h = T(x, kTSetInputType, {0, vtype(s, W, H), 0});
                std::string row = fmt("%s %s %s-> in=%08x", c.c_str(), k ? "scaled" : "same", vshort(s).c_str(), h);
                for (usize j = 0; j < out_subs.size() && h == S_OK_HR; ++j) {
                    const u32 ho = T(x, kTSetOutputType, {0, vtype(out_subs[j], ow, oh), kMftSetTypeTestOnly});
                    row += " " + vshort(out_subs[j]) + ":" + (ho == S_OK_HR ? std::string("ok") : hex8(ho));
                }
                r.push_back(row);
                (void)release(MfIface::Transform, x);
            }
        }
        return r;
    }

    // ---- video_stream_pair -----------------------------------------------------------------------
    Lines stream_pair_rows(const MfGuid& ins, const MfGuid& outs, u32 ow, u32 oh, bool aperture) {
        Lines r;
        const GuestAddr t = make_conv();
        const GuestAddr in = vtype(ins, W, H), out = vtype(outs, ow, oh);
        const std::string pre = fmt("%s %s->%s %ux%u%s", conv_name(), vshort(ins).c_str(), vshort(outs).c_str(), ow, oh,
                                    aperture ? " aperture" : "");
        if (aperture) {
            std::vector<u8> a(16, 0);
            const i16 x = 16;
            const i32 cx = 160, cy = 144;
            std::memcpy(a.data() + 2, &x, 2);
            std::memcpy(a.data() + 8, &cx, 4);
            std::memcpy(a.data() + 12, &cy, 4);
            mgr.table().find_as<MfAttributeObject>(in)->attrs.set_blob(marshaler, mfguid::MF_MT_MINIMUM_DISPLAY_APERTURE, a);
        }
        r.push_back(pre + " SetInputType -> " + hex8(T(t, kTSetInputType, {0, in, 0})));
        r.push_back(pre + " SetOutputType -> " + hex8(T(t, kTSetOutputType, {0, out, 0})));
        append(r, vstream_info_rows(pre, t));
        if (auto cur = cur_type(t, false)) append(r, vdump(pre + " output current", *cur));
        r.push_back(pre + " BEGIN_STREAMING -> " + hex8(T(t, kTProcessMessage, {kMftMessageNotifyBeginStreaming, 0})));
        r.push_back(pre + " START_OF_STREAM -> " + hex8(T(t, kTProcessMessage, {kMftMessageNotifyStartOfStream, 0})));
        for (int i = 0; i < 10; ++i) {
            const GuestAddr s = vsample(ins, W, H, i + 1, static_cast<i64>(i) * 333333, 333333);
            if (!s) break;
            auto so = mgr.table().find_as<MfSampleObject>(s);
            so->attrs.set_u32(marshaler, mft::MFSampleExtension_CleanPoint, 1);
            if (i == 0) so->attrs.set_u32(marshaler, mft::MFSampleExtension_Discontinuity, 1);
            so->attrs.set_u64(marshaler, mft::MFSampleExtension_DecodeTimestamp, static_cast<u64>(i) * 333333);
            r.push_back(fmt("%s in %d -> %08x", pre.c_str(), i, process_input(t, s)));
            if (i == 2) {
                const GuestAddr s2 = vsample(ins, W, H, 99, 999, 1);
                r.push_back(fmt("%s in %d again before output -> %08x", pre.c_str(), i, process_input(t, s2)));
                (void)release(MfIface::Sample, s2);
            }
            (void)release(MfIface::Sample, s);
            vdrain(r, fmt("%s after in %d", pre.c_str(), i), t);
        }
        GuestAddr s = vsample(ins, W, H, 20, 3333330, 333333);
        r.push_back(pre + " in small-buffer case -> " + hex8(process_input(t, s)));
        (void)release(MfIface::Sample, s);
        (void)vone_output(r, pre + " 16-byte buffer", t, 16);
        vdrain(r, pre + " after small buffer", t);
        s = vsample(ins, W, H, 21, -1, -1);
        r.push_back(pre + " in without time -> " + hex8(process_input(t, s)));
        (void)release(MfIface::Sample, s);
        vdrain(r, pre + " after no-time input", t);
        s = vsample(ins, W, H, 22, 4000000, 333333);
        r.push_back(pre + " in before drain -> " + hex8(process_input(t, s)));
        (void)release(MfIface::Sample, s);
        r.push_back(pre + " COMMAND_DRAIN -> " + hex8(T(t, kTProcessMessage, {kMftMessageCommandDrain, 0})));
        vdrain(r, pre + " drain", t);
        s = vsample(ins, W, H, 23, 4333333, 333333);
        r.push_back(pre + " in after drain -> " + hex8(process_input(t, s)));
        (void)release(MfIface::Sample, s);
        r.push_back(pre + " COMMAND_FLUSH -> " + hex8(T(t, kTProcessMessage, {kMftMessageCommandFlush, 0})));
        vdrain(r, pre + " after flush", t);
        r.push_back(pre + " END_OF_STREAM -> " + hex8(T(t, kTProcessMessage, {kMftMessageNotifyEndOfStream, 0})));
        r.push_back(pre + " END_STREAMING -> " + hex8(T(t, kTProcessMessage, {kMftMessageNotifyEndStreaming, 0})));
        (void)release(MfIface::Transform, t);
        return r;
    }

    // ---- section_identity ------------------------------------------------------------------------
    /// The QI rows of @p want (names from the recording), stream shape,
    /// transform attributes and unconfigured rows.
    Lines identity_rows(const Lines& want) {
        static const std::map<std::string, MfGuid> named = {
            {"IID_IMFTransform", mft::IID_IMFTransform}, {"IID_IMediaObject", mft::IID_IMediaObject},
            {"IID_IPropertyStore", mft::IID_IPropertyStore},
            {"IID_IMFVideoProcessorControl", conv_parse_guid("{a3f675d5-6119-4f7f-a100-1d8b280f0efb}")},
            {"IID_IMFRealTimeClient", mft::IID_IMFRealTimeClient}, {"IID_IMFRealTimeClientEx", mft::IID_IMFRealTimeClientEx},
            {"IID_IMFGetService", mft::IID_IMFGetService}, {"IID_IMFShutdown", mft::IID_IMFShutdown},
            {"IID_IMFQualityAdvise", mft::IID_IMFQualityAdvise}, {"IID_IMFQualityAdvise2", mft::IID_IMFQualityAdvise2},
            {"IID_IMFMediaEventGenerator", mft::IID_IMFMediaEventGenerator}, {"IID_IMFAttributes", mft::IID_IMFAttributes},
            {"IID_ICodecAPI", mft::IID_ICodecAPI}, {"IID_IMFVideoSampleAllocatorNotify", mft::IID_IMFVideoSampleAllocatorNotify},
        };
        const std::string c = conv_name();
        const GuestAddr t = make_conv();
        Lines got;
        for (const auto& w : want) {
            if (w.rfind(c + " QI ", 0) != 0) break;
            const std::string n = w.substr(c.size() + 4, w.find(" -> ") - c.size() - 4);
            const MfGuid iid = n[0] == '{' ? conv_parse_guid(n) : named.at(n);
            auto [h, p] = qi(MfIface::Transform, t, iid);
            if (h == S_OK_HR && p) (void)mgr.table().release(marshaler, p);
            got.push_back(c + " QI " + n + " -> " + hex8(h));
        }
        const GuestAddr a = alloc(32);
        fill(a, 32, 0xCC);
        u32 h = T(t, kTGetStreamLimits, {a, a + 4, a + 8, a + 12});
        got.push_back(fmt("%s GetStreamLimits -> %08x in=%u..%u out=%u..%u", c.c_str(), h, rd32(a), rd32(a + 4), rd32(a + 8), rd32(a + 12)));
        fill(a, 32, 0xCC);
        h = T(t, kTGetStreamCount, {a, a + 4});
        got.push_back(fmt("%s GetStreamCount -> %08x in=%u out=%u", c.c_str(), h, rd32(a), rd32(a + 4)));
        got.push_back(c + " GetStreamIDs -> " + hex8(T(t, kTGetStreamIDs, {4, a, 4, a + 16})));
        got.push_back(c + " AddInputStreams(1) -> " + hex8(T(t, kTAddInputStreams, {1, a})));
        got.push_back(c + " DeleteInputStream(0) -> " + hex8(T(t, kTDeleteInputStream, {0})));
        auto stream_attrs = [&](u32 slot, const char* what) {
            const GuestAddr o = out_ptr();
            const u32 hh = T(t, slot, {0, o});
            u32 n = 0;
            const GuestAddr sa = hh == S_OK_HR ? static_cast<GuestAddr>(rd_ptr(o)) : 0;
            if (sa) {
                n = static_cast<u32>(mgr.table().find_as<MfAttributeObject>(sa)->attrs.items().size());
                (void)release(MfIface::Attributes, sa);
            }
            got.push_back(fmt("%s %s(0) count -> %08x %u", c.c_str(), what, hh, n));
        };
        stream_attrs(kTGetInputStreamAttributes, "GetInputStreamAttributes");
        stream_attrs(kTGetOutputStreamAttributes, "GetOutputStreamAttributes");
        {
            const GuestAddr o = out_ptr();
            const u32 hh = T(t, kTGetAttributes, {o});
            got.push_back(c + " GetAttributes -> " + hex8(hh));
            if (hh == S_OK_HR) append(got, attribute_rows(c, static_cast<GuestAddr>(rd_ptr(o))));
        }
        append(got, vstream_info_rows(c + " unconfigured", t));
        append(got, vstatus_rows(c + " unconfigured", t));
        got.push_back(c + " unconfigured GetInputCurrentType -> " + hex8(T(t, kTGetInputCurrentType, {0, out_ptr()})));
        got.push_back(c + " unconfigured GetOutputCurrentType -> " + hex8(T(t, kTGetOutputCurrentType, {0, out_ptr()})));
        {
            const GuestAddr s = new_sample();
            std::vector<u8> z(4096, 0);
            add_buffer(s, mem_buffer(z.data(), z.size()));
            got.push_back(c + " unconfigured ProcessOutput -> " + hex8(process_output(t, s).first));
            got.push_back(c + " unconfigured ProcessInput -> " + hex8(process_input(t, s)));
            (void)release(MfIface::Sample, s);
        }
        static const std::vector<std::pair<const char*, u32>> messages = {
            {"MFT_MESSAGE_NOTIFY_BEGIN_STREAMING", kMftMessageNotifyBeginStreaming},
            {"MFT_MESSAGE_NOTIFY_END_STREAMING", kMftMessageNotifyEndStreaming},
            {"MFT_MESSAGE_NOTIFY_END_OF_STREAM", kMftMessageNotifyEndOfStream},
            {"MFT_MESSAGE_NOTIFY_START_OF_STREAM", kMftMessageNotifyStartOfStream},
            {"MFT_MESSAGE_NOTIFY_RELEASE_RESOURCES", kMftMessageNotifyReleaseResources},
            {"MFT_MESSAGE_NOTIFY_REACQUIRE_RESOURCES", kMftMessageNotifyReacquireResources},
            {"MFT_MESSAGE_COMMAND_FLUSH", kMftMessageCommandFlush}, {"MFT_MESSAGE_COMMAND_DRAIN", kMftMessageCommandDrain},
            {"MFT_MESSAGE_COMMAND_MARKER", kMftMessageCommandMarker}, {"MFT_MESSAGE_COMMAND_TICK", kMftMessageCommandTick},
            {"MFT_MESSAGE_DROP_SAMPLES", kMftMessageDropSamples},
            {"MFT_MESSAGE_COMMAND_SET_OUTPUT_STREAM_STATE", kMftMessageCommandSetOutputStreamState},
            {"MFT_MESSAGE_COMMAND_FLUSH_OUTPUT_STREAM", kMftMessageCommandFlushOutputStream},
            {"undefined 0x7FFF", 0x7FFF},
        };
        for (const auto& [n, v] : messages)
            got.push_back(c + " unconfigured ProcessMessage(" + n + ", 0) -> " + hex8(T(t, kTProcessMessage, {v, 0})));
        (void)release(MfIface::Transform, t);
        return got;
    }
    /// The converter's IMFAttributes rows (transform_attr_rows and section_identity's keys); empty by default.
    virtual Lines attribute_rows(const std::string&, GuestAddr attrs) {
        (void)release(MfIface::Attributes, attrs);
        return {};
    }
};

}  // namespace vitreo::winapi::mftest
