// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mfplat/mf_media_type_convert.hpp"

#include "winapi/media/mfplat/mf_guids.hpp"
#include "winapi/media/mfplat/mf_image_layout.hpp"

#include <array>
#include <cstring>
#include <numeric>

namespace vitreo::winapi::mfconv {

using namespace mfguid;

namespace {

constexpr u32 S_OK_HR = 0;
constexpr u32 E_INVALIDARG_HR = 0x80070057u;
constexpr u32 MF_E_ATTRIBUTENOTFOUND_HR = 0xC00D36E6u;
constexpr u32 MF_E_INVALIDMEDIATYPE_HR = 0xC00D36B4u;
constexpr u32 MF_E_UNSUPPORTED_FORMAT_HR = 0xC00D3E98u;

// mmreg.h / ksmedia.h
constexpr u16 WAVE_FORMAT_EXTENSIBLE = 0xFFFE;
constexpr u16 WAVE_FORMAT_MPEG_HEAAC = 0x1610;
// wingdi.h
constexpr u32 BI_RGB = 0;
constexpr u32 BI_BITFIELDS = 3;
// dvdmedia.h
constexpr u32 AMINTERLACE_IsInterlaced = 0x1;
constexpr u32 AMINTERLACE_1FieldPerSample = 0x2;
constexpr u32 AMINTERLACE_Field1First = 0x4;
constexpr u32 AMCONTROL_PAD_TO_4x3 = 0x2;
constexpr u32 AMCONTROL_PAD_TO_16x9 = 0x4;
constexpr u32 AMCONTROL_COLORINFO_PRESENT = 0x80;
// mfobjects.h MFVideoInterlaceMode
constexpr u32 MFVideoInterlace_Progressive = 2;
constexpr u32 MFVideoInterlace_FieldInterleavedUpperFirst = 3;
constexpr u32 MFVideoInterlace_FieldInterleavedLowerFirst = 4;
constexpr u32 MFVideoInterlace_FieldSingleUpper = 5;
constexpr u32 MFVideoInterlace_FieldSingleLower = 6;
constexpr u32 MFVideoInterlace_MixedInterlaceOrProgressive = 7;
// mfobjects.h MFVideoFlags
constexpr u64 MFVideoFlag_PAD_TO_Mask = 0x3;
constexpr u64 MFVideoFlag_SrcContentHintMask = 0x1C;
constexpr u64 MFVideoFlag_AnalogProtected = 0x20;
constexpr u64 MFVideoFlag_DigitallyProtected = 0x40;
constexpr u64 MFVideoFlag_PanScanEnabled = 0x20000;
constexpr u64 MFVideoFlag_BottomUpLinearRep = 0x80000;
// mfobjects.h enum _Last values: the DXVA colour fields of a VIDEOINFOHEADER2
// are taken only below them (recorded "vih2 lighting=5 -> absent" ...).
constexpr u32 kChromaLast = 8, kRangeLast = 5, kMatrixLast = 8, kLightingLast = 5, kPrimariesLast = 14,
              kTransferLast = 20;

// ---- byte access ----
u16 rd16(const u8* p) { u16 v; std::memcpy(&v, p, 2); return v; }
u32 rd32(const u8* p) { u32 v; std::memcpy(&v, p, 4); return v; }
i32 rdi32(const u8* p) { i32 v; std::memcpy(&v, p, 4); return v; }
u64 rd64(const u8* p) { u64 v; std::memcpy(&v, p, 8); return v; }
MfGuid rdguid(const u8* p) { MfGuid g; std::memcpy(&g, p, 16); return g; }
void wr16(std::vector<u8>& b, usize at, u16 v) { std::memcpy(b.data() + at, &v, 2); }
void wr32(std::vector<u8>& b, usize at, u32 v) { std::memcpy(b.data() + at, &v, 4); }
void wr64(std::vector<u8>& b, usize at, u64 v) { std::memcpy(b.data() + at, &v, 8); }
void wrguid(std::vector<u8>& b, usize at, const MfGuid& g) { std::memcpy(b.data() + at, &g, 16); }

u64 gcd64(u64 a, u64 b) { return std::gcd(a, b); }

void reduce(u64& n, u64& d) {
    const u64 g = gcd64(n, d);
    if (g > 1) { n /= g; d /= g; }
}

bool is_rgb_subtype(const MfGuid& g) {
    if (!is_base(g)) return false;
    switch (g.data1) {
        case kD3dfmtX8R8G8B8: case kD3dfmtA8R8G8B8: case kD3dfmtR8G8B8: case kD3dfmtR5G6B5:
        case kD3dfmtX1R5G5B5: case kD3dfmtP8: case kD3dfmtA2B10G10R10: return true;
        default: return false;
    }
}

/// Layout of an uncompressed video subtype (nullopt: compressed / unknown).
std::optional<MfFormatLayout> layout_of(const MfGuid& sub) {
    if (!is_base(sub)) return std::nullopt;
    return mf_layout_for_fourcc(sub.data1);
}

/// MFVideoArea blob (mfobjects.h: MFOffset {WORD fract; short value} x2, SIZE).
std::vector<u8> area_blob(i32 x, i32 y, i32 cx, i32 cy) {
    std::vector<u8> b(16, 0);
    wr16(b, 2, static_cast<u16>(x));
    wr16(b, 6, static_cast<u16>(y));
    wr32(b, 8, static_cast<u32>(cx));
    wr32(b, 12, static_cast<u32>(cy));
    return b;
}

bool area_nonempty(const u8* a) { return rd32(a + 8) != 0 || rd32(a + 12) != 0; }

// DirectShow RGB subtypes (uuids.h) <-> MF RGB subtypes (mfapi.h).
struct RgbPair { const MfGuid* mf; const MfGuid* ds; };
const std::array<RgbPair, 7>& rgb_pairs() {
    static const std::array<RgbPair, 7> k{{
        {&MFVideoFormat_RGB32, &MEDIASUBTYPE_RGB32}, {&MFVideoFormat_ARGB32, &MEDIASUBTYPE_ARGB32},
        {&MFVideoFormat_RGB24, &MEDIASUBTYPE_RGB24}, {&MFVideoFormat_RGB565, &MEDIASUBTYPE_RGB565},
        {&MFVideoFormat_RGB555, &MEDIASUBTYPE_RGB555}, {&MFVideoFormat_RGB8, &MEDIASUBTYPE_RGB8},
        {&MFVideoFormat_A2R10G10B10, &MEDIASUBTYPE_A2R10G10B10},
    }};
    return k;
}
MfGuid to_directshow(const MfGuid& g) {
    for (const auto& p : rgb_pairs()) if (*p.mf == g) return *p.ds;
    return g;
}
MfGuid from_directshow(const MfGuid& g) {
    for (const auto& p : rgb_pairs()) if (*p.ds == g) return *p.mf;
    return g;
}

/// Bits per pixel of an uncompressed layout (BITMAPINFOHEADER.biBitCount).
u16 bit_count(const MfFormatLayout& l) {
    using K = MfFormatLayout::Kind;
    return static_cast<u16>(l.kind == K::Packed ? l.bytes_per_sample * 8 : l.bytes_per_sample * 12);
}

u32 interlace_from_am_flags(u32 f) {
    if ((f & AMINTERLACE_IsInterlaced) == 0) return MFVideoInterlace_Progressive;
    const bool first = (f & AMINTERLACE_Field1First) != 0;
    if (f & AMINTERLACE_1FieldPerSample) return first ? MFVideoInterlace_FieldSingleUpper : MFVideoInterlace_FieldSingleLower;
    return first ? MFVideoInterlace_FieldInterleavedUpperFirst : MFVideoInterlace_FieldInterleavedLowerFirst;
}

u32 am_flags_from_interlace(u32 mode) {
    switch (mode) {
        case MFVideoInterlace_FieldInterleavedUpperFirst: return AMINTERLACE_IsInterlaced | AMINTERLACE_Field1First;
        case MFVideoInterlace_FieldInterleavedLowerFirst: return AMINTERLACE_IsInterlaced;
        case MFVideoInterlace_FieldSingleUpper:
            return AMINTERLACE_IsInterlaced | AMINTERLACE_1FieldPerSample | AMINTERLACE_Field1First;
        case MFVideoInterlace_FieldSingleLower: return AMINTERLACE_IsInterlaced | AMINTERLACE_1FieldPerSample;
        case MFVideoInterlace_Progressive: return 0;
        default: return mode == 0 ? 0u : AMINTERLACE_IsInterlaced;
    }
}

struct ColorField { const MfGuid* key; u32 shift; u32 bits; u32 last; };
const std::array<ColorField, 6>& color_fields() {
    // DXVA_ExtendedFormat in dwControlFlags bits 8..31 (dvdmedia.h / dxva.h):
    // chroma 4, nominal range 3, matrix 3, lighting 4, primaries 5, transfer 5.
    static const std::array<ColorField, 6> k{{
        {&MF_MT_VIDEO_CHROMA_SITING, 8, 4, kChromaLast}, {&MF_MT_VIDEO_NOMINAL_RANGE, 12, 3, kRangeLast},
        {&MF_MT_YUV_MATRIX, 15, 3, kMatrixLast}, {&MF_MT_VIDEO_LIGHTING, 18, 4, kLightingLast},
        {&MF_MT_VIDEO_PRIMARIES, 22, 5, kPrimariesLast}, {&MF_MT_TRANSFER_FUNCTION, 27, 5, kTransferLast},
    }};
    return k;
}


} // namespace

// ---------------------------------------------------------------------------
// Items
// ---------------------------------------------------------------------------

const Item* find(const Items& items, const MfGuid& key) {
    for (const auto& it : items) if (it.key == key) return &it;
    return nullptr;
}
std::optional<u32> get_u32(const Items& items, const MfGuid& key) {
    const Item* it = find(items, key);
    if (it == nullptr || it->vt != kVtUi4) return std::nullopt;
    return it->u32v;
}
std::optional<u64> get_u64(const Items& items, const MfGuid& key) {
    const Item* it = find(items, key);
    if (it == nullptr || it->vt != kVtUi8) return std::nullopt;
    return it->u64v;
}
std::optional<MfGuid> get_guid(const Items& items, const MfGuid& key) {
    const Item* it = find(items, key);
    if (it == nullptr || it->vt != kVtClsid) return std::nullopt;
    return it->guid;
}
const std::vector<u8>* get_blob(const Items& items, const MfGuid& key) {
    const Item* it = find(items, key);
    if (it == nullptr || it->vt != kVtBlob) return nullptr;
    return &it->blob;
}
namespace {
Item& slot(Items& items, const MfGuid& key) {
    for (auto& it : items) if (it.key == key) { it = Item{}; it.key = key; return it; }
    items.push_back(Item{});
    items.back().key = key;
    return items.back();
}
} // namespace
void put_u32(Items& items, const MfGuid& key, u32 v) { Item& it = slot(items, key); it.vt = kVtUi4; it.u32v = v; }
void put_u64(Items& items, const MfGuid& key, u64 v) { Item& it = slot(items, key); it.vt = kVtUi8; it.u64v = v; }
void put_pair(Items& items, const MfGuid& key, u32 hi, u32 lo) {
    put_u64(items, key, (static_cast<u64>(hi) << 32) | lo);
}
void put_guid(Items& items, const MfGuid& key, const MfGuid& v) { Item& it = slot(items, key); it.vt = kVtClsid; it.guid = v; }
void put_blob(Items& items, const MfGuid& key, std::vector<u8> v) {
    Item& it = slot(items, key);
    it.vt = kVtBlob;
    it.blob = std::move(v);
}

// ---------------------------------------------------------------------------
// Audio
// ---------------------------------------------------------------------------

u32 default_channel_mask(u32 channels) {
    // Recorded (mf_m1_types_probe "default mask N channels"): the
    // KSAUDIO_SPEAKER_* layouts of ksmedia.h for 1..8, none above.
    switch (channels) {
        case 1: return 0x4;     // KSAUDIO_SPEAKER_MONO
        case 2: return 0x3;     // KSAUDIO_SPEAKER_STEREO
        case 3: return 0x7;     // FL | FR | FC
        case 4: return 0x33;    // KSAUDIO_SPEAKER_QUAD
        case 5: return 0x37;    // FL | FR | FC | BL | BR
        case 6: return 0x3F;    // KSAUDIO_SPEAKER_5POINT1
        case 7: return 0x13F;   // 5.1 + BC
        case 8: return 0x63F;   // KSAUDIO_SPEAKER_7POINT1_SURROUND
        default: return 0;
    }
}

u32 items_from_wave_format(const u8* w, u32 cb, Items& out) {
    // Recorded: cb 16 / 17 and cbSize past cb -> E_INVALIDARG; EXTENSIBLE
    // needs cbSize >= 22 and cb >= 40.
    if (cb < kWaveFormatExSize) return E_INVALIDARG_HR;
    const u16 tag = rd16(w);
    const u16 ch = rd16(w + 2);
    const u32 rate = rd32(w + 4);
    const u32 avg = rd32(w + 8);
    const u16 block = rd16(w + 12);
    const u16 bits = rd16(w + 14);
    const u16 cb_size = rd16(w + 16);
    if (static_cast<u32>(kWaveFormatExSize) + cb_size > cb) return E_INVALIDARG_HR;
    const bool ext = tag == WAVE_FORMAT_EXTENSIBLE;
    if (ext && (cb_size < kWaveFormatExtensibleSize - kWaveFormatExSize || cb < kWaveFormatExtensibleSize)) {
        return E_INVALIDARG_HR;
    }
    Items it;
    const MfGuid sub = ext ? rdguid(w + 24) : base_with(tag);
    put_guid(it, MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    put_guid(it, MF_MT_SUBTYPE, sub);
    if (ch) put_u32(it, MF_MT_AUDIO_NUM_CHANNELS, ch);
    if (rate) put_u32(it, MF_MT_AUDIO_SAMPLES_PER_SECOND, rate);
    if (avg) put_u32(it, MF_MT_AUDIO_AVG_BYTES_PER_SECOND, avg);
    if (block) put_u32(it, MF_MT_AUDIO_BLOCK_ALIGNMENT, block);
    if (bits) put_u32(it, MF_MT_AUDIO_BITS_PER_SAMPLE, bits);
    if (ext) {
        const u16 valid = rd16(w + 18);
        const u32 mask = rd32(w + 20);
        if (mask) put_u32(it, MF_MT_AUDIO_CHANNEL_MASK, mask);
        // Recorded: valid bits equal to the container size are not stored.
        if (valid && valid != bits) put_u32(it, MF_MT_AUDIO_VALID_BITS_PER_SAMPLE, valid);
    } else {
        put_u32(it, MF_MT_AUDIO_PREFER_WAVEFORMATEX, 1);
    }
    // Recorded: only PCM and IEEE float samples are independent.
    if (sub == MFAudioFormat_PCM || sub == MFAudioFormat_Float) put_u32(it, MF_MT_ALL_SAMPLES_INDEPENDENT, 1);
    const u32 head = ext ? kWaveFormatExtensibleSize : kWaveFormatExSize;
    const u32 end = kWaveFormatExSize + cb_size;
    if (end > head) put_blob(it, MF_MT_USER_DATA, std::vector<u8>(w + head, w + end));
    // HEAACWAVEINFO (mmreg.h): wPayloadType, wAudioProfileLevelIndication.
    if (!ext && tag == WAVE_FORMAT_MPEG_HEAAC && cb_size >= 12) {
        put_u32(it, MF_MT_AAC_PAYLOAD_TYPE, rd16(w + 18));
        put_u32(it, MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, rd16(w + 20));
    }
    out = std::move(it);
    return S_OK_HR;
}

u32 wave_format_from_items(const Items& in, u32 flags, std::vector<u8>& out) {
    const auto major = get_guid(in, MF_MT_MAJOR_TYPE);
    const auto sub = get_guid(in, MF_MT_SUBTYPE);
    if (!major || !sub) return MF_E_ATTRIBUTENOTFOUND_HR;  // recorded "no major" / "no subtype"
    if (*major != MFMediaType_Audio) return E_INVALIDARG_HR; // recorded "video type"
    const u32 ch = get_u32(in, MF_MT_AUDIO_NUM_CHANNELS).value_or(0);
    const u32 rate = get_u32(in, MF_MT_AUDIO_SAMPLES_PER_SECOND).value_or(0);
    const u32 avg = get_u32(in, MF_MT_AUDIO_AVG_BYTES_PER_SECOND).value_or(0);
    const u32 block = get_u32(in, MF_MT_AUDIO_BLOCK_ALIGNMENT).value_or(0);
    const u32 bits = get_u32(in, MF_MT_AUDIO_BITS_PER_SAMPLE).value_or(0);
    const auto valid = get_u32(in, MF_MT_AUDIO_VALID_BITS_PER_SAMPLE);
    const bool prefer = get_u32(in, MF_MT_AUDIO_PREFER_WAVEFORMATEX).value_or(0) != 0;
    const std::vector<u8>* user = get_blob(in, MF_MT_USER_DATA);
    const usize user_n = user ? user->size() : 0;
    // Recorded: MFWaveFormatExConvertFlag_ForceExtensible (bit 0) forces it;
    // otherwise a subtype outside the WAVE_FORMAT range, more than two
    // channels, more than 16 bits or valid bits short of the container need
    // the extensible form, unless the type prefers a plain WAVEFORMATEX.
    const bool need_ext = (flags & 1u) != 0 || !is_base(*sub) ||
                          (!prefer && (ch > 2 || bits > 16 || (valid && *valid != bits)));
    const usize head = need_ext ? kWaveFormatExtensibleSize : kWaveFormatExSize;
    std::vector<u8> b(head + user_n, 0);
    wr16(b, 0, need_ext ? WAVE_FORMAT_EXTENSIBLE : static_cast<u16>(sub->data1));
    wr16(b, 2, static_cast<u16>(ch));
    wr32(b, 4, rate);
    wr32(b, 8, avg);
    wr16(b, 12, static_cast<u16>(block));
    // Recorded ("ADPCM ... back flags=1": 4 bits -> 8): the extensible
    // container size is whole bytes; the true size moves to Samples.
    wr16(b, 14, static_cast<u16>(need_ext ? (bits + 7) / 8 * 8 : bits));
    wr16(b, 16, static_cast<u16>(head - kWaveFormatExSize + user_n));
    if (need_ext) {
        wr16(b, 18, static_cast<u16>(valid ? *valid : bits));
        wr32(b, 20, get_u32(in, MF_MT_AUDIO_CHANNEL_MASK).value_or(default_channel_mask(ch)));
        wrguid(b, 24, *sub);
    }
    if (user_n) std::memcpy(b.data() + head, user->data(), user_n);
    out = std::move(b);
    return S_OK_HR;
}

// ---------------------------------------------------------------------------
// Frame rates
// ---------------------------------------------------------------------------

namespace {
struct RateEntry { u64 duration; u32 num, den; };
// Learn MFFrameRateToAverageTimePerFrame's table of common rates; the
// tolerance of the inverse (+-30) is measured (mf_m1_types_probe
// "Frame rate edges", bisected for every entry).
constexpr std::array<RateEntry, 8> kRates{{
    {166833, 60000, 1001}, {333667, 30000, 1001}, {417188, 24000, 1001}, {166667, 60, 1},
    {333333, 30, 1}, {200000, 50, 1}, {400000, 25, 1}, {416667, 24, 1}}};
} // namespace

void average_time_to_frame_rate(u64 avg, u32& n, u32& d) {
    if (avg == 0) { n = 0; d = 0; return; }  // recorded "(0) -> 0/0"
    for (const RateEntry& e : kRates) {
        const u64 diff = avg > e.duration ? avg - e.duration : e.duration - avg;
        if (diff <= 30) { n = e.num; d = e.den; return; }
    }
    // Recorded: slower than one frame in 10 s is reported as 1/10.
    if (avg > 100000000ull) { n = 1; d = 10; return; }
    u64 num = 10000000ull, den = avg;
    reduce(num, den);
    n = static_cast<u32>(num);
    d = static_cast<u32>(den);
}

u64 frame_rate_to_average_time(u32 numerator, u32 denominator) {
    // Learn table for common rates; the rest measured (s7_mf_probe): a rate
    // within +-0.01 of a table rate returns its duration, otherwise
    // round-half-up(10^7 * den / num); zero num or den gives 0.
    if (numerator == 0 || denominator == 0) return 0;
    struct Entry { double rate; u64 duration; };
    static constexpr std::array<Entry, 8> kTable{{
        {59.94, 166833}, {29.97, 333667}, {23.976, 417188}, {60.0, 166667},
        {30.0, 333333}, {50.0, 200000}, {25.0, 400000}, {24.0, 416667}}};
    const double rate = static_cast<double>(numerator) / static_cast<double>(denominator);
    for (const Entry& e : kTable) {
        if (rate >= e.rate - 0.01 && rate <= e.rate + 0.01) return e.duration;
    }
    return (10000000ull * denominator + numerator / 2) / numerator;
}

// ---------------------------------------------------------------------------
// VIDEOINFOHEADER family
// ---------------------------------------------------------------------------

namespace {

/// The common VIDEOINFOHEADER / VIDEOINFOHEADER2 rules on @p p (the header,
/// @p bmi_at its BITMAPINFOHEADER).
u32 video_header_items(const u8* p, u32 cb, u32 bmi_at, u32 header_size, const MfGuid* subtype, bool v2,
                       Items& it) {
    const i32 src_l = rdi32(p), src_t = rdi32(p + 4), src_r = rdi32(p + 8), src_b = rdi32(p + 12);
    const u32 bitrate = rd32(p + 32);
    const u32 error_rate = rd32(p + 36);
    const u64 avg_time = rd64(p + 40);
    const u8* bmi = p + bmi_at;
    const i32 w = rdi32(bmi + 4);
    const i32 h = rdi32(bmi + 8);
    const u16 bit_cnt = rd16(bmi + 14);
    const u32 comp = rd32(bmi + 16);
    const u32 size_image = rd32(bmi + 20);
    const u32 clr_used = rd32(bmi + 32);
    MfGuid sub{};
    if (subtype != nullptr) {
        sub = *subtype;
    } else if (comp == BI_RGB) {
        switch (bit_cnt) {
            case 32: sub = MFVideoFormat_RGB32; break;
            case 24: sub = MFVideoFormat_RGB24; break;
            case 16: sub = MFVideoFormat_RGB555; break;  // recorded "RGB 16 BI_RGB" -> RGB555
            case 8: sub = MFVideoFormat_RGB8; break;
            default: return E_INVALIDARG_HR;
        }
    } else if (comp == BI_BITFIELDS) {
        return E_INVALIDARG_HR;  // recorded: no colour masks in a VIDEOINFOHEADER
    } else {
        sub = base_with(comp);
    }
    const u32 abs_h = static_cast<u32>(h < 0 ? -static_cast<i64>(h) : h);
    put_guid(it, MF_MT_MAJOR_TYPE, MFMediaType_Video);
    put_guid(it, MF_MT_SUBTYPE, sub);
    put_pair(it, MF_MT_FRAME_SIZE, static_cast<u32>(w), abs_h);
    if (bitrate) put_u32(it, MF_MT_AVG_BITRATE, bitrate);
    if (error_rate) put_u32(it, MF_MT_AVG_BIT_ERROR_RATE, error_rate);
    if (avg_time != 0) {
        u32 n = 0, d = 0;
        average_time_to_frame_rate(avg_time, n, d);
        put_pair(it, MF_MT_FRAME_RATE, n, d);
    }
    const auto layout = layout_of(sub);
    if (layout) {
        i32 stride = 0;
        (void)mf_get_stride_for_bitmap_info_header(sub.data1, static_cast<u32>(w), &stride);
        const i32 abs_stride = stride < 0 ? -stride : stride;
        // Recorded: RGB DIBs are bottom-up unless biHeight is negative;
        // YUV strides are positive whatever the sign of biHeight.
        const bool bottom_up = layout->stride_negative && h > 0;
        put_u32(it, MF_MT_DEFAULT_STRIDE, static_cast<u32>(bottom_up ? -abs_stride : abs_stride));
        put_u32(it, MF_MT_FIXED_SIZE_SAMPLES, 1);
        put_u32(it, MF_MT_ALL_SAMPLES_INDEPENDENT, 1);
        u32 img = 0;
        (void)mf_calculate_image_size(true, sub.data1, static_cast<u32>(w), abs_h, &img);
        put_u32(it, MF_MT_SAMPLE_SIZE, size_image != 0 ? size_image : img);
    } else if (size_image != 0) {
        put_u32(it, MF_MT_SAMPLE_SIZE, size_image);
    }
    // Recorded: a palette follows the header for <= 8 bits with biClrUsed
    // entries; a cbFormat without room for it is MF_E_INVALIDMEDIATYPE.
    if (clr_used != 0 && bit_cnt <= 8) {
        const u64 need = static_cast<u64>(header_size) + static_cast<u64>(clr_used) * 4;
        if (need > cb) return MF_E_INVALIDMEDIATYPE_HR;
        put_blob(it, MF_MT_PALETTE, std::vector<u8>(p + header_size, p + need));
    }
    // Recorded: rcSource becomes the pan-scan and minimum display apertures
    // when it is set and differs from {0, 0, biWidth, biHeight}.
    const bool src_set = src_r > src_l && src_b > src_t;
    if (src_set && !(src_l == 0 && src_t == 0 && src_r == w && src_b == h)) {
        put_u32(it, MF_MT_PAN_SCAN_ENABLED, 1);
        put_blob(it, MF_MT_PAN_SCAN_APERTURE, area_blob(src_l, src_t, src_r - src_l, src_b - src_t));
        put_blob(it, MF_MT_MINIMUM_DISPLAY_APERTURE, area_blob(src_l, src_t, src_r - src_l, src_b - src_t));
    }
    if (!v2) {
        put_pair(it, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        put_u32(it, MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        return S_OK_HR;
    }
    const u32 ilace = rd32(p + 48);
    const u32 ax = rd32(p + 56), ay = rd32(p + 60);
    const u32 ctrl = rd32(p + 64);
    put_u32(it, MF_MT_INTERLACE_MODE, interlace_from_am_flags(ilace));
    if (ax != 0 && ay != 0) {
        u64 n = static_cast<u64>(ax) * abs_h, d = static_cast<u64>(ay) * static_cast<u32>(w);
        reduce(n, d);
        put_pair(it, MF_MT_PIXEL_ASPECT_RATIO, static_cast<u32>(n), static_cast<u32>(d));
    }
    if (ctrl & AMCONTROL_COLORINFO_PRESENT) {
        for (const ColorField& f : color_fields()) {
            const u32 v = (ctrl >> f.shift) & ((1u << f.bits) - 1);
            if (v != 0 && v < f.last) put_u32(it, *f.key, v);
        }
    }
    if (ctrl & AMCONTROL_PAD_TO_4x3) put_u32(it, MF_MT_PAD_CONTROL_FLAGS, 1);
    else if (ctrl & AMCONTROL_PAD_TO_16x9) put_u32(it, MF_MT_PAD_CONTROL_FLAGS, 2);
    return S_OK_HR;
}

} // namespace

u32 items_from_video_info(const u8* vih, u32 cb, const MfGuid* subtype, bool v2, Items& out) {
    const u32 size = v2 ? kVideoInfoHeader2Size : kVideoInfoHeaderSize;
    if (vih == nullptr || cb < size) return E_INVALIDARG_HR;  // recorded "cb short" / "cb 0"
    Items it;
    if (const u32 hr = video_header_items(vih, cb, v2 ? 72 : 48, size, subtype, v2, it); hr != S_OK_HR) return hr;
    out = std::move(it);
    return S_OK_HR;
}

u32 items_from_bitmap_info(const u8* bmih, u32 cb, const BitmapTypeArgs& a, Items& out) {
    // mf_m7_more_probe "BmihEx cb 40 biSize 44 -> 80070057", mf_m7_probe
    // "BitMapInfoHeaderEx short size -> 80070057" (cb 20).
    if (bmih == nullptr || cb < 40 || cb < rd32(bmih)) return E_INVALIDARG_HR;
    // "BmihEx interlace unknown / 99 -> 80070057", "interlace mixed -> set":
    // MFVideoInterlace_Progressive .. MFVideoInterlace_MixedInterlaceOrProgressive.
    if (a.interlace < MFVideoInterlace_Progressive || a.interlace > MFVideoInterlace_MixedInterlaceOrProgressive)
        return E_INVALIDARG_HR;
    // The header behind a zeroed VIDEOINFOHEADER prefix: the same subtype,
    // stride, image size, palette and FourCC rules (recorded rows agree:
    // "RGB8 4 colours cb 40 -> c00d36b4", "FourCC ZZZZ count 7",
    // "biSizeImage 5000", "RGB32 176x-144 stride 704").
    std::vector<u8> vih(48 + static_cast<usize>(cb), 0);
    std::memcpy(vih.data() + 48, bmih, cb);
    Items it;
    if (const u32 hr = video_header_items(vih.data(), static_cast<u32>(vih.size()), 48, kVideoInfoHeaderSize, nullptr,
                                          false, it);
        hr != S_OK_HR)
        return hr;
    std::erase_if(it, [](const Item& i) { return i.key == MF_MT_PIXEL_ASPECT_RATIO || i.key == MF_MT_INTERLACE_MODE; });
    // "par 0/0 count 10" (no PAR), "fps 0/1" and "fps 0/0" (no FRAME_RATE).
    if (a.par_x != 0 && a.par_y != 0) put_pair(it, MF_MT_PIXEL_ASPECT_RATIO, a.par_x, a.par_y);
    put_u32(it, MF_MT_INTERLACE_MODE, a.interlace);
    if (a.fps_n != 0 && a.fps_d != 0) put_pair(it, MF_MT_FRAME_RATE, a.fps_n, a.fps_d);
    if (a.max_bitrate != 0) put_u32(it, MF_MT_AVG_BITRATE, a.max_bitrate);  // "max bitrate 1000000"
    put_u32(it, kMfMtBitmapBitCount, rd16(bmih + 14));
    // "flags PAD_TO_* / SrcContentHint16x9 / *Protected / PanScanEnabled":
    // the MFVIDEOFORMAT mapping; the other flags add nothing.
    put_video_flags(it, a.flags);
    out = std::move(it);
    return S_OK_HR;
}

u32 validate_format_block(const MfGuid& format, const u8* b, u32 cb) {
    // mf_m7_probe / mf_m7_more_probe "MFValidateMediaTypeSize(...)" and
    // "validate ..." rows.
    if (format == MfGuid{}) return S_OK_HR;  // "GUID_NULL NULL 0 -> 00000000"
    const bool known = format == FORMAT_VideoInfo || format == FORMAT_VideoInfo2 || format == FORMAT_MPEGVideo ||
                       format == FORMAT_MPEG2Video || format == FORMAT_WaveFormatEx || format == FORMAT_MFVideoFormat;
    if (!known) return MF_E_UNSUPPORTED_FORMAT_HR;  // "other GUID cb 4 / NULL 0 -> c00d3e98"
    if (b == nullptr) return MF_E_INVALIDMEDIATYPE_HR;
    // A BITMAPINFOHEADER at @p at: biSize >= 40 ("biSize 39"), inside the
    // block, then its colour table (biClrUsed entries, or 2^bits up to 8
    // bits) or the three BI_BITFIELDS masks.
    auto bmi_fits = [&](u32 at, bool tables) {
        const u32 bi_size = rd32(b + at + 0);
        if (bi_size < 40) return false;
        u64 need = static_cast<u64>(at) + bi_size;
        if (tables) {
            const u16 bits = rd16(b + at + 14);
            const u32 comp = rd32(b + at + 16);
            const u32 used = rd32(b + at + 32);
            u64 colours = used;
            if (colours == 0 && bits >= 1 && bits <= 8) colours = u64{1} << bits;
            need += colours * 4;
            if (comp == BI_BITFIELDS && bi_size == 40) need += 12;
        }
        return need <= cb;
    };
    if (format == FORMAT_VideoInfo || format == FORMAT_VideoInfo2) {
        const bool v2 = format == FORMAT_VideoInfo2;
        if (cb < (v2 ? kVideoInfoHeader2Size : kVideoInfoHeaderSize)) return MF_E_INVALIDMEDIATYPE_HR;
        return bmi_fits(v2 ? 72 : 48, true) ? S_OK_HR : MF_E_INVALIDMEDIATYPE_HR;
    }
    if (format == FORMAT_MPEGVideo || format == FORMAT_MPEG2Video) {
        // "MPEG1 seq 0 cb 96 -> 0", "seq 8 cb 100 -> c00d36b4, cb 104 -> 0";
        // MPEG2 the same from dwSequenceHeader at 132.
        const bool mpeg2 = format == FORMAT_MPEG2Video;
        const u32 seq_at = mpeg2 ? kMpeg2SequenceOffset : kMpeg1SequenceOffset;
        if (cb < seq_at) return MF_E_INVALIDMEDIATYPE_HR;
        const u32 seq_n = rd32(b + (mpeg2 ? kVideoInfoHeader2Size : kVideoInfoHeaderSize) + 4);
        if (static_cast<u64>(seq_at) + seq_n > cb) return MF_E_INVALIDMEDIATYPE_HR;
        return bmi_fits(mpeg2 ? 72 : 48, false) ? S_OK_HR : MF_E_INVALIDMEDIATYPE_HR;
    }
    if (format == FORMAT_WaveFormatEx) {
        // "WFX 17 / PCM cb 16 -> c00d36b4", "cbSize 4 cb 18 -> c00d36b4, cb 22 -> 0".
        if (cb < kWaveFormatExSize) return MF_E_INVALIDMEDIATYPE_HR;
        return kWaveFormatExSize + u32{rd16(b + 16)} <= cb ? S_OK_HR : MF_E_INVALIDMEDIATYPE_HR;
    }
    // MFVIDEOFORMAT: dwSize from FIELD_OFFSET(surfaceInfo.Palette) (172) up
    // to cb, room for PaletteEntries ("dwSize 172 cb 172 -> 0", "dwSize 200
    // cb 176", "4 palette dwSize 176 -> c00d36b4, 188 -> 0").
    constexpr u32 kPaletteAt = 172;
    if (cb < kPaletteAt) return MF_E_INVALIDMEDIATYPE_HR;
    const u32 dw_size = rd32(b);
    const u64 need = kPaletteAt + static_cast<u64>(rd32(b + 164)) * 4;
    return dw_size >= need && dw_size <= cb ? S_OK_HR : MF_E_INVALIDMEDIATYPE_HR;
}

u32 items_from_mpeg_video_info(const u8* p, u32 cb, const MfGuid* subtype, bool mpeg2, Items& out) {
    const u32 seq_at = mpeg2 ? kMpeg2SequenceOffset : kMpeg1SequenceOffset;
    if (p == nullptr || cb < seq_at) return E_INVALIDARG_HR;
    if (subtype == nullptr) return E_INVALIDARG_HR;  // recorded "NULL subtype -> 80070057"
    const u32 hdr = mpeg2 ? kVideoInfoHeader2Size : kVideoInfoHeaderSize;
    const u32 start_tc = rd32(p + hdr);
    const u32 seq_n = rd32(p + hdr + 4);
    if (static_cast<u64>(seq_at) + seq_n > cb) return E_INVALIDARG_HR;  // recorded "one short"
    Items it;
    if (const u32 hr = video_header_items(p, cb, mpeg2 ? 72 : 48, seq_at + seq_n, subtype, mpeg2, it);
        hr != S_OK_HR) {
        return hr;
    }
    if (start_tc) put_u32(it, MF_MT_MPEG_START_TIME_CODE, start_tc);
    if (mpeg2) {
        const u32 profile = rd32(p + hdr + 8), level = rd32(p + hdr + 12), flags = rd32(p + hdr + 16);
        if (profile) put_u32(it, MF_MT_MPEG2_PROFILE, profile);
        if (level) put_u32(it, MF_MT_MPEG2_LEVEL, level);
        if (flags) put_u32(it, MF_MT_MPEG2_FLAGS, flags);
    }
    if (seq_n) put_blob(it, MF_MT_MPEG_SEQUENCE_HEADER, std::vector<u8>(p + seq_at, p + seq_at + seq_n));
    out = std::move(it);
    return S_OK_HR;
}

// ---------------------------------------------------------------------------
// MFVIDEOFORMAT
// ---------------------------------------------------------------------------
//
// mfobjects.h layout: dwSize 0, videoInfo 8 {dwWidth 8, dwHeight 12,
// PixelAspectRatio 16, SourceChromaSubsampling 24, InterlaceMode 28,
// TransferFunction 32, ColorPrimaries 36, TransferMatrix 40, SourceLighting
// 44, FramesPerSecond 48, NominalRange 56, GeometricAperture 60,
// MinimumDisplayAperture 76, PanScanAperture 92, VideoFlags 112},
// guidFormat 120, compressedInfo 136 {AvgBitrate, AvgBitErrorRate,
// MaxKeyFrameSpacing}, surfaceInfo 160 {Format, PaletteEntries, Palette[]}.

void put_video_flags(Items& it, u64 flags) {
    if (flags & MFVideoFlag_PanScanEnabled) put_u32(it, MF_MT_PAN_SCAN_ENABLED, 1);
    if (const u64 pad = flags & MFVideoFlag_PAD_TO_Mask; pad) put_u32(it, MF_MT_PAD_CONTROL_FLAGS, static_cast<u32>(pad));
    if (const u64 hint = (flags & MFVideoFlag_SrcContentHintMask) >> 2; hint) {
        put_u32(it, MF_MT_SOURCE_CONTENT_HINT, static_cast<u32>(hint));
    }
    if (const u64 drm = (flags & (MFVideoFlag_AnalogProtected | MFVideoFlag_DigitallyProtected)) >> 5; drm) {
        put_u32(it, MF_MT_DRM_FLAGS, static_cast<u32>(drm));
    }
}

u32 items_from_mf_video_format(const u8* f, u32 cb, Items& out) {
    if (f == nullptr || cb < kMfVideoFormatSize) return E_INVALIDARG_HR;   // recorded "cb short"
    const u32 dw_size = rd32(f);
    if (dw_size < kMfVideoFormatSize || dw_size > cb) return E_INVALIDARG_HR;  // recorded "dwSize 100"
    const u32 w = rd32(f + 8), h = rd32(f + 12);
    const u32 par_n = rd32(f + 16), par_d = rd32(f + 20);
    const u32 fps_n = rd32(f + 48), fps_d = rd32(f + 52);
    const u64 flags = rd64(f + 112);
    const MfGuid sub = rdguid(f + 120);
    const u64 bitrate = rd64(f + 136), error_rate = rd64(f + 144);
    const u32 keyframe = rd32(f + 152);
    const u32 palette_n = rd32(f + 164);
    Items it;
    put_guid(it, MF_MT_MAJOR_TYPE, MFMediaType_Video);
    put_guid(it, MF_MT_SUBTYPE, sub);
    if (w != 0 || h != 0) put_pair(it, MF_MT_FRAME_SIZE, w, h);
    if (par_n != 0 && par_d != 0) put_pair(it, MF_MT_PIXEL_ASPECT_RATIO, par_n, par_d);
    if (fps_n != 0 && fps_d != 0) put_pair(it, MF_MT_FRAME_RATE, fps_n, fps_d);
    const std::pair<const MfGuid*, u32> enums[] = {
        {&MF_MT_VIDEO_CHROMA_SITING, 24}, {&MF_MT_INTERLACE_MODE, 28}, {&MF_MT_TRANSFER_FUNCTION, 32},
        {&MF_MT_VIDEO_PRIMARIES, 36}, {&MF_MT_YUV_MATRIX, 40}, {&MF_MT_VIDEO_LIGHTING, 44},
        {&MF_MT_VIDEO_NOMINAL_RANGE, 56}};
    for (const auto& [key, at] : enums) {
        if (const u32 v = rd32(f + at); v != 0) put_u32(it, *key, v);
    }
    if (area_nonempty(f + 60)) put_blob(it, MF_MT_GEOMETRIC_APERTURE, std::vector<u8>(f + 60, f + 76));
    if (area_nonempty(f + 76)) put_blob(it, MF_MT_MINIMUM_DISPLAY_APERTURE, std::vector<u8>(f + 76, f + 92));
    if (area_nonempty(f + 92)) put_blob(it, MF_MT_PAN_SCAN_APERTURE, std::vector<u8>(f + 92, f + 108));
    put_video_flags(it, flags);
    if (bitrate) put_u32(it, MF_MT_AVG_BITRATE, static_cast<u32>(bitrate));
    if (error_rate) put_u32(it, MF_MT_AVG_BIT_ERROR_RATE, static_cast<u32>(error_rate));
    if (keyframe) put_u32(it, MF_MT_MAX_KEYFRAME_SPACING, keyframe);
    if (const auto layout = layout_of(sub)) {
        put_u32(it, MF_MT_FIXED_SIZE_SAMPLES, 1);
        put_u32(it, MF_MT_ALL_SAMPLES_INDEPENDENT, 1);
        if (w != 0 || h != 0) {
            i32 stride = 0;
            (void)mf_get_stride_for_bitmap_info_header(sub.data1, w, &stride);
            const i32 abs_stride = stride < 0 ? -stride : stride;
            // MFVideoFlag_BottomUpLinearRep marks a bottom-up surface (Learn).
            const bool bottom_up = (flags & MFVideoFlag_BottomUpLinearRep) != 0;
            put_u32(it, MF_MT_DEFAULT_STRIDE, static_cast<u32>(bottom_up ? -abs_stride : abs_stride));
            u32 img = 0;
            (void)mf_calculate_image_size(true, sub.data1, w, h, &img);
            put_u32(it, MF_MT_SAMPLE_SIZE, img);
        }
    }
    if (palette_n != 0) {
        const u64 need = 168ull + static_cast<u64>(palette_n) * 4;
        if (need > dw_size) return E_INVALIDARG_HR;
        put_blob(it, MF_MT_PALETTE, std::vector<u8>(f + 168, f + need));
    }
    out = std::move(it);
    return S_OK_HR;
}

void mf_video_format_from_items(const Items& in, std::vector<u8>& out) {
    const std::vector<u8>* palette = get_blob(in, MF_MT_PALETTE);
    const u32 entries = palette ? static_cast<u32>(palette->size() / 4) : 0u;
    // Recorded: a palette of n entries grows the block by (n - 1) entries.
    const u32 size = kMfVideoFormatSize + (entries > 1 ? (entries - 1) * 4 : 0u);
    std::vector<u8> b(size, 0);
    wr32(b, 0, size);
    const u64 frame = get_u64(in, MF_MT_FRAME_SIZE).value_or(0);
    wr32(b, 8, static_cast<u32>(frame >> 32));
    wr32(b, 12, static_cast<u32>(frame));
    // Recorded: a missing pixel aspect ratio is 1:1; a missing frame rate 0/0.
    const u64 par = get_u64(in, MF_MT_PIXEL_ASPECT_RATIO).value_or((1ull << 32) | 1);
    wr32(b, 16, static_cast<u32>(par >> 32));
    wr32(b, 20, static_cast<u32>(par));
    wr32(b, 24, get_u32(in, MF_MT_VIDEO_CHROMA_SITING).value_or(0));
    wr32(b, 28, get_u32(in, MF_MT_INTERLACE_MODE).value_or(0));
    wr32(b, 32, get_u32(in, MF_MT_TRANSFER_FUNCTION).value_or(0));
    wr32(b, 36, get_u32(in, MF_MT_VIDEO_PRIMARIES).value_or(0));
    wr32(b, 40, get_u32(in, MF_MT_YUV_MATRIX).value_or(0));
    wr32(b, 44, get_u32(in, MF_MT_VIDEO_LIGHTING).value_or(0));
    const u64 fps = get_u64(in, MF_MT_FRAME_RATE).value_or(0);
    wr32(b, 48, static_cast<u32>(fps >> 32));
    wr32(b, 52, static_cast<u32>(fps));
    wr32(b, 56, get_u32(in, MF_MT_VIDEO_NOMINAL_RANGE).value_or(0));
    const std::pair<const MfGuid*, usize> areas[] = {
        {&MF_MT_GEOMETRIC_APERTURE, 60}, {&MF_MT_MINIMUM_DISPLAY_APERTURE, 76}, {&MF_MT_PAN_SCAN_APERTURE, 92}};
    for (const auto& [key, at] : areas) {
        if (const std::vector<u8>* a = get_blob(in, *key); a && a->size() >= 16) std::memcpy(b.data() + at, a->data(), 16);
    }
    u64 flags = 0;
    if (const auto stride = get_u32(in, MF_MT_DEFAULT_STRIDE); stride && static_cast<i32>(*stride) < 0) {
        flags |= MFVideoFlag_BottomUpLinearRep;
    }
    if (get_u32(in, MF_MT_PAN_SCAN_ENABLED).value_or(0) != 0) flags |= MFVideoFlag_PanScanEnabled;
    flags |= get_u32(in, MF_MT_PAD_CONTROL_FLAGS).value_or(0) & MFVideoFlag_PAD_TO_Mask;
    flags |= (static_cast<u64>(get_u32(in, MF_MT_SOURCE_CONTENT_HINT).value_or(0)) << 2) & MFVideoFlag_SrcContentHintMask;
    flags |= (static_cast<u64>(get_u32(in, MF_MT_DRM_FLAGS).value_or(0)) << 5) &
             (MFVideoFlag_AnalogProtected | MFVideoFlag_DigitallyProtected);
    wr64(b, 112, flags);
    const MfGuid sub = get_guid(in, MF_MT_SUBTYPE).value_or(MfGuid{});
    wrguid(b, 120, sub);
    wr64(b, 136, get_u32(in, MF_MT_AVG_BITRATE).value_or(0));
    wr64(b, 144, get_u32(in, MF_MT_AVG_BIT_ERROR_RATE).value_or(0));
    wr32(b, 152, get_u32(in, MF_MT_MAX_KEYFRAME_SPACING).value_or(0));
    wr32(b, 160, is_base(sub) ? sub.data1 : 0u);
    wr32(b, 164, entries);
    if (entries) std::memcpy(b.data() + 168, palette->data(), entries * 4u);
    out = std::move(b);
}

namespace {
struct Standard {
    u32 w, h, par_n, par_d, chroma, interlace, transfer, primaries, matrix, lighting, fps_n, fps_d, range;
    i16 geo_x, geo_y;
    u32 geo_cx, geo_cy;
    u32 disp_cx, disp_cy;
    u32 fourcc;
};
// MFStandardVideoFormat 1..9 (mfobjects.h): NTSC, PAL, DVD_NTSC, DVD_PAL,
// DV_PAL, DV_NTSC, ATSC_SD480i, ATSC_HD1080i, ATSC_HD720p; each field as
// recorded (mf_m1_types_probe "MFInitVideoFormat(n) bytes").
constexpr u32 kNv12 = 0x3231564Eu, kY411 = 0x31313459u;
constexpr std::array<Standard, 9> kStandards{{
    {720, 480, 10, 11, 5, 4, 5, 5, 2, 3, 30000, 1001, 2, 8, 0, 704, 480, 704, 480, kNv12},
    {720, 576, 12, 11, 5, 3, 5, 7, 2, 3, 25, 1, 2, 8, 0, 704, 576, 720, 576, kNv12},
    {720, 480, 10, 11, 5, 4, 5, 5, 2, 3, 30000, 1001, 2, 8, 0, 704, 480, 704, 480, kNv12},
    {720, 576, 12, 11, 5, 3, 5, 7, 2, 3, 25, 1, 2, 8, 0, 704, 576, 720, 576, kNv12},
    {720, 576, 12, 11, 6, 3, 5, 7, 2, 3, 25, 1, 2, 8, 0, 704, 576, 720, 576, kNv12},
    {720, 480, 10, 11, 7, 4, 5, 5, 2, 3, 30000, 1001, 2, 8, 0, 704, 480, 704, 480, kY411},
    {720, 480, 10, 11, 5, 4, 5, 5, 2, 3, 30000, 1001, 2, 8, 0, 704, 480, 704, 480, kNv12},
    {1920, 1080, 1, 1, 5, 4, 5, 2, 1, 3, 30000, 1001, 2, 16, 9, 1888, 1062, 1920, 1080, kNv12},
    {1280, 720, 1, 1, 5, 2, 5, 2, 1, 3, 60000, 1001, 2, 16, 9, 1248, 702, 1280, 720, kNv12},
}};
} // namespace

u32 init_video_format(u32 standard, std::vector<u8>& out) {
    if (standard < 1 || standard > kStandards.size()) return E_INVALIDARG_HR;  // recorded (0), (99)
    const Standard& s = kStandards[standard - 1];
    std::vector<u8> b(kMfVideoFormatSize, 0);
    wr32(b, 0, kMfVideoFormatSize);
    wr32(b, 8, s.w); wr32(b, 12, s.h);
    wr32(b, 16, s.par_n); wr32(b, 20, s.par_d);
    wr32(b, 24, s.chroma); wr32(b, 28, s.interlace); wr32(b, 32, s.transfer); wr32(b, 36, s.primaries);
    wr32(b, 40, s.matrix); wr32(b, 44, s.lighting); wr32(b, 48, s.fps_n); wr32(b, 52, s.fps_d);
    wr32(b, 56, s.range);
    const auto geo = area_blob(s.geo_x, s.geo_y, static_cast<i32>(s.geo_cx), static_cast<i32>(s.geo_cy));
    std::memcpy(b.data() + 60, geo.data(), 16);
    // Recorded: the minimum display aperture shares the geometric offset
    // when it is the 704-wide picture, and is the whole frame otherwise.
    const bool disp_offset = s.disp_cx == s.geo_cx;
    const auto disp = area_blob(disp_offset ? s.geo_x : 0, disp_offset ? s.geo_y : 0, static_cast<i32>(s.disp_cx),
                                static_cast<i32>(s.disp_cy));
    std::memcpy(b.data() + 76, disp.data(), 16);
    wrguid(b, 120, base_with(s.fourcc));
    wr32(b, 160, s.fourcc);
    out = std::move(b);
    return S_OK_HR;
}

u32 init_video_format_rgb(u32 w, u32 h, u32 d3dfmt, std::vector<u8>& out) {
    std::vector<u8> b(kMfVideoFormatSize, 0);
    const bool rgb = is_rgb_subtype(base_with(d3dfmt)) && d3dfmt != kD3dfmtP8 && d3dfmt != kD3dfmtA2B10G10R10;
    wr32(b, 0, kMfVideoFormatSize);
    wr32(b, 8, w); wr32(b, 12, h);
    wr32(b, 16, 1); wr32(b, 20, 1);
    wr32(b, 28, MFVideoInterlace_Progressive);
    // Recorded: sRGB transfer (7) for the RGB D3DFMTs, linear (1) otherwise.
    wr32(b, 32, rgb ? 7u : 1u);
    wr32(b, 36, 2);   // MFVideoPrimaries_BT709
    wr32(b, 44, 2);   // MFVideoLighting_office
    wr32(b, 48, 60); wr32(b, 52, 1);
    wr32(b, 56, 1);   // MFNominalRange_0_255
    const auto area = area_blob(0, 0, static_cast<i32>(w), static_cast<i32>(h));
    std::memcpy(b.data() + 60, area.data(), 16);
    std::memcpy(b.data() + 76, area.data(), 16);
    wrguid(b, 120, base_with(d3dfmt));
    wr32(b, 160, d3dfmt);
    out = std::move(b);
    return S_OK_HR;
}

// ---------------------------------------------------------------------------
// AM_MEDIA_TYPE
// ---------------------------------------------------------------------------

namespace {

bool needs_video_info2(const Items& in) {
    if (const auto m = get_u32(in, MF_MT_INTERLACE_MODE); m && *m != MFVideoInterlace_Progressive) return true;
    if (const auto p = get_u64(in, MF_MT_PIXEL_ASPECT_RATIO); p && *p != ((1ull << 32) | 1)) return true;
    for (const ColorField& f : color_fields()) if (get_u32(in, *f.key)) return true;
    return get_u32(in, MF_MT_PAD_CONTROL_FLAGS).has_value();
}

/// The VIDEOINFOHEADER part shared by every VIDEOINFOHEADER-family block.
void build_video_header(const Items& in, const MfGuid& sub, i32 stride_override, bool v2, bool mpeg1,
                        std::vector<u8>& b, u32& sample_size) {
    const u64 frame = get_u64(in, MF_MT_FRAME_SIZE).value_or(0);
    const u32 w = static_cast<u32>(frame >> 32), h = static_cast<u32>(frame);
    const auto layout = layout_of(sub);
    const usize bmi = v2 ? 72 : 48;
    if (!mpeg1) {
        // Recorded: an MPEG1VIDEOINFO header carries only the bitmap fields.
        wr32(b, 32, get_u32(in, MF_MT_AVG_BITRATE).value_or(0));
        wr32(b, 36, get_u32(in, MF_MT_AVG_BIT_ERROR_RATE).value_or(0));
        if (const auto fps = get_u64(in, MF_MT_FRAME_RATE)) {
            wr64(b, 40, frame_rate_to_average_time(static_cast<u32>(*fps >> 32), static_cast<u32>(*fps)));
        }
        wr32(b, bmi, 40);  // biSize
    }
    u32 width = w;
    i32 height = static_cast<i32>(h);
    u32 size_image = 0;
    if (layout) {
        i32 stride = stride_override;
        if (stride == 0) stride = static_cast<i32>(get_u32(in, MF_MT_DEFAULT_STRIDE).value_or(0));
        const i32 abs_stride = stride < 0 ? -stride : stride;
        if (abs_stride != 0) width = static_cast<u32>(abs_stride) / layout->bytes_per_sample;
        // Recorded: an RGB DIB with a positive (top-down) stride gets a
        // negative biHeight; bottom-up and YUV keep it positive.
        if (layout->stride_negative && stride > 0) height = -height;
        (void)mf_calculate_image_size(true, sub.data1, width, h, &size_image);
        if (width != w) {
            // Recorded ("GetVideoRepresentation(AM, 512)"): a padded stride
            // widens the bitmap; rcSource / rcTarget then name the picture.
            for (usize at : {usize{0}, usize{16}}) {
                wr32(b, at + 8, w);
                wr32(b, at + 12, h);
            }
        }
        wr16(b, bmi + 14, bit_count(*layout));
        wr32(b, bmi + 16, is_rgb_subtype(sub) ? BI_RGB : sub.data1);
        sample_size = size_image;
    } else {
        wr32(b, bmi + 16, is_base(sub) ? sub.data1 : 0u);
        size_image = get_u32(in, MF_MT_SAMPLE_SIZE).value_or(0);
    }
    wr32(b, bmi + 4, width);
    wr32(b, bmi + 8, static_cast<u32>(height));
    wr16(b, bmi + 12, 1);  // biPlanes
    wr32(b, bmi + 20, layout ? size_image : 0u);
    if (!v2) return;
    wr32(b, 48, am_flags_from_interlace(get_u32(in, MF_MT_INTERLACE_MODE).value_or(MFVideoInterlace_Progressive)));
    if (const auto par = get_u64(in, MF_MT_PIXEL_ASPECT_RATIO)) {
        u64 n = static_cast<u64>(w) * static_cast<u32>(*par >> 32), d = static_cast<u64>(h) * static_cast<u32>(*par);
        if (n != 0 && d != 0) {
            reduce(n, d);
            wr32(b, 56, static_cast<u32>(n));
            wr32(b, 60, static_cast<u32>(d));
        }
    }
    u32 ctrl = 0;
    bool colour = false;
    for (const ColorField& f : color_fields()) {
        if (const auto v = get_u32(in, *f.key)) {
            colour = true;
            ctrl |= (*v & ((1u << f.bits) - 1)) << f.shift;
        }
    }
    if (colour) ctrl |= AMCONTROL_COLORINFO_PRESENT;
    if (const auto pad = get_u32(in, MF_MT_PAD_CONTROL_FLAGS)) {
        if (*pad == 1) ctrl |= AMCONTROL_PAD_TO_4x3;
        else if (*pad == 2) ctrl |= AMCONTROL_PAD_TO_16x9;
    }
    wr32(b, 64, ctrl);
}

} // namespace

u32 am_from_items(const Items& in, const MfGuid& request, i32 stride, AmMediaType& out) {
    const auto major = get_guid(in, MF_MT_MAJOR_TYPE);
    if (!major) return MF_E_ATTRIBUTENOTFOUND_HR;  // recorded "GetRepresentation(AM) empty type"
    const MfGuid sub = get_guid(in, MF_MT_SUBTYPE).value_or(MfGuid{});
    const bool video = *major == MFMediaType_Video;
    const bool audio = *major == MFMediaType_Audio;
    MfGuid fmt = request;
    if (fmt == MfGuid{}) {
        if (const auto t = get_guid(in, MF_MT_AM_FORMAT_TYPE)) fmt = *t;
        else if (audio) fmt = FORMAT_WaveFormatEx;
        else if (video) {
            fmt = get_blob(in, MF_MT_MPEG_SEQUENCE_HEADER) ? FORMAT_MPEG2Video
                  : needs_video_info2(in)                  ? FORMAT_VideoInfo2
                                                           : FORMAT_VideoInfo;
        }
    }
    AmMediaType am;
    am.major = *major;
    am.subtype = sub;
    am.fixed_size = get_u32(in, MF_MT_FIXED_SIZE_SAMPLES).value_or(0) != 0 ? 1u : 0u;
    // Recorded: audio and video without MF_MT_ALL_SAMPLES_INDEPENDENT are
    // temporally compressed; other major types are not ("probe major").
    am.temporal = (video || audio) && get_u32(in, MF_MT_ALL_SAMPLES_INDEPENDENT).value_or(0) == 0 ? 1u : 0u;
    am.sample_size = get_u32(in, MF_MT_SAMPLE_SIZE).value_or(0);
    const bool vih = fmt == FORMAT_VideoInfo, vih2 = fmt == FORMAT_VideoInfo2, mpeg2 = fmt == FORMAT_MPEG2Video,
               mpeg1 = fmt == FORMAT_MPEGVideo;
    if (fmt == FORMAT_WaveFormatEx) {
        if (!audio) return E_INVALIDARG_HR;  // recorded "video ... FORMAT_WaveFormatEx"
        if (const u32 hr = wave_format_from_items(in, 0, am.format); hr != S_OK_HR) return hr;
        am.format_type = fmt;
    } else if (vih || vih2 || mpeg2 || mpeg1) {
        if (!video) return E_INVALIDARG_HR;  // recorded "audio PCM FORMAT_VideoInfo"
        const std::vector<u8>* seq = get_blob(in, MF_MT_MPEG_SEQUENCE_HEADER);
        const u32 seq_n = (mpeg1 || mpeg2) && seq ? static_cast<u32>(seq->size()) : 0u;
        const u32 base = vih ? kVideoInfoHeaderSize : vih2 ? kVideoInfoHeader2Size
                         : mpeg2 ? kMpeg2VideoInfoSize : kMpeg1VideoInfoSize;
        am.format.assign(base + seq_n, 0);
        u32 sample = 0;
        build_video_header(in, sub, stride, vih2 || mpeg2, mpeg1, am.format, sample);
        if (layout_of(sub)) {
            // Recorded: an uncompressed subtype in a VIDEOINFOHEADER-family
            // block is fixed-size, independent and sized from the surface.
            am.fixed_size = 1;
            am.temporal = 0;
            am.sample_size = sample;
        }
        if (mpeg1 || mpeg2) {
            const usize hdr = mpeg2 ? kVideoInfoHeader2Size : kVideoInfoHeaderSize;
            wr32(am.format, hdr, get_u32(in, MF_MT_MPEG_START_TIME_CODE).value_or(0));
            wr32(am.format, hdr + 4, seq_n);
            if (mpeg2) {
                wr32(am.format, hdr + 8, get_u32(in, MF_MT_MPEG2_PROFILE).value_or(0));
                wr32(am.format, hdr + 12, get_u32(in, MF_MT_MPEG2_LEVEL).value_or(0));
                wr32(am.format, hdr + 16, get_u32(in, MF_MT_MPEG2_FLAGS).value_or(0));
            }
            if (seq_n) std::memcpy(am.format.data() + (mpeg2 ? kMpeg2SequenceOffset : kMpeg1SequenceOffset), seq->data(), seq_n);
        }
        am.subtype = to_directshow(sub);
        am.format_type = fmt;
    } else if (fmt == FORMAT_MFVideoFormat) {
        // Recorded: any type converts; the AM major type is video. A
        // GetVideoRepresentation stride sets the bottom-up flag by its sign
        // ("GetVideoRepresentation(FORMAT_MFVideoFormat, -256)").
        mf_video_format_from_items(in, am.format);
        if (stride != 0) {
            u64 flags = rd64(am.format.data() + 112);
            flags = stride < 0 ? (flags | MFVideoFlag_BottomUpLinearRep) : (flags & ~MFVideoFlag_BottomUpLinearRep);
            wr64(am.format, 112, flags);
        }
        am.major = MFMediaType_Video;
        am.format_type = fmt;
    } else if (const auto t = get_guid(in, MF_MT_AM_FORMAT_TYPE); t && *t == fmt) {
        // Recorded: an opaque format type the type itself names carries the
        // user data as its format block.
        if (const std::vector<u8>* u = get_blob(in, MF_MT_USER_DATA)) am.format = *u;
        am.format_type = fmt;
    } else {
        am.format_type = MfGuid{};  // recorded: other requests give GUID_NULL, no block
    }
    out = std::move(am);
    return S_OK_HR;
}

u32 items_from_am(const AmMediaType& am, Items& out) {
    Items it;
    const u8* f = am.format.empty() ? nullptr : am.format.data();
    const u32 cb = static_cast<u32>(am.format.size());
    const MfGuid& t = am.format_type;
    Items fmt;
    u32 hr = S_OK_HR;
    const MfGuid sub = from_directshow(am.subtype);
    if (t == FORMAT_WaveFormatEx) {
        hr = items_from_wave_format(f, f ? cb : 0, fmt);
    } else if (t == FORMAT_VideoInfo || t == FORMAT_VideoInfo2) {
        hr = items_from_video_info(f, cb, &sub, t == FORMAT_VideoInfo2, fmt);
    } else if (t == FORMAT_MPEG2Video || t == FORMAT_MPEGVideo) {
        hr = items_from_mpeg_video_info(f, cb, &sub, t == FORMAT_MPEG2Video, fmt);
    } else if (t == FORMAT_MFVideoFormat) {
        hr = items_from_mf_video_format(f, cb, fmt);
    } else if (cb != 0) {
        put_blob(fmt, MF_MT_USER_DATA, am.format);
    }
    if (hr != S_OK_HR) return hr;
    put_guid(it, MF_MT_MAJOR_TYPE, am.major);
    put_guid(it, MF_MT_SUBTYPE, sub);
    if (am.fixed_size) put_u32(it, MF_MT_FIXED_SIZE_SAMPLES, 1);
    if (!am.temporal) put_u32(it, MF_MT_ALL_SAMPLES_INDEPENDENT, 1);
    if (am.sample_size) put_u32(it, MF_MT_SAMPLE_SIZE, am.sample_size);
    put_guid(it, MF_MT_AM_FORMAT_TYPE, t);
    // The format block's attributes win (recorded: the WAVEFORMATEX subtype
    // over the AM subtype, the bitmap's image size over lSampleSize).
    for (auto& item : fmt) {
        if (item.key == MF_MT_MAJOR_TYPE) continue;
        bool replaced = false;
        for (auto& existing : it) {
            if (existing.key == item.key) { existing = item; replaced = true; break; }
        }
        if (!replaced) it.push_back(item);
    }
    out = std::move(it);
    return S_OK_HR;
}

// ---------------------------------------------------------------------------
// Comparison
// ---------------------------------------------------------------------------

bool compare_full_to_partial(const Items& full, const Items& partial) {
    // Recorded (mf_platform_probe / mf_m1_types_probe "Compare ..."): the
    // partial type needs a major type equal to the full type's, and every
    // partial attribute must be in the full type with the same type and value.
    const Item* pm = find(partial, MF_MT_MAJOR_TYPE);
    const Item* fm = find(full, MF_MT_MAJOR_TYPE);
    if (pm == nullptr || fm == nullptr || !MfAttributeStore::items_equal(*pm, *fm)) return false;
    for (const Item& p : partial) {
        const Item* f = find(full, p.key);
        if (f == nullptr || !MfAttributeStore::items_equal(*f, p)) return false;
    }
    return true;
}

} // namespace vitreo::winapi::mfconv
