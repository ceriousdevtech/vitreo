// SPDX-License-Identifier: LGPL-2.1-only
// The source resolver, the file: scheme handler, the built-in byte-stream
// handlers, local and registry handler lookup and the supported lists,
// replayed against tests/oracle_data/ mf_m5_source_probe{64,32}.expected
// (both ABIs).
#include "mf_oracle_replay.hpp"
#include "mf_source_harness.hpp"
#include "winapi/media/mfplat/mft_driver.hpp"
#include "winapi/media/mfsrc/mf_source_exports.hpp"
#include "winapi/media/mfsrc/mf_source_resolver.hpp"
#include "winapi/media/mfreadwrite/mfreadwrite_exports.hpp"

#include <optional>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

constexpr u32 kMediaSource = 1, kByteStream = 2, kContent = 0x10, kKeepAlive = 0x20, kDisableLocal = 0x40;
constexpr u32 kRead = 0x10000, kWrite = 0x20000;

class MfResolverTest : public MfSourceFixture {
protected:
    void SetUp() override {
        MfSourceFixture::SetUp();
        src_exports = create_mfplat_source_exports(mgr);
        for (usize i = 0; i < src_exports.entries.size(); ++i) src_index[src_exports.entries[i].name] = i;
        // The media of the probe directory, in the root (relative URLs) and
        // in C:\dir (absolute URLs), plus the probe's renamed copies.
        std::filesystem::create_directories(root + "/dir");
        for (const std::string& f : mediatest::container_names()) put_file(f, mediatest::container(f).bytes);
        const std::pair<const char*, const char*> copies[] = {
            {"garbage.bin", "garbage.mp4"}, {"av.mp4", "av_as.mp3"}, {"av.mp4", "av_as.wav"}, {"mp3_44s.mp3", "mp3_as.mp4"},
            {"av.mp4", "noext"}, {"av.mp4", "av.m4v"}, {"av.mp4", "av.mov"}, {"av.mp4", "av.3gp"}, {"av.mp4", "av.3g2"},
            {"av.mp4", "av.3gpp"}, {"av.mp4", "av.3gp2"}, {"av.mp4", "av.mp4v"}, {"av.mp4", "av.m4a"},
            {"aac_lc48.aac", "aac.aac"}, {"aac_lc48.aac", "aac.adts"}, {"mp3_44s.mp3", "mp3.mp3"}, {"pcm16.wav", "wav.wav"},
            {"pcm16.wav", "wav.wave"}, {"av.mp4", "a b.mp4"}, {"av.mp4", "AV.MP4"}, {"av.mp4", "av.vprb"},
            {"av.mp4", "av.vprbx"}, {"av.mp4", "av.vitreoprobe"},
        };
        for (auto [from, to] : copies) put_file(to, mediatest::container(from).bytes);
    }
    void put_file(const std::string& name, const std::vector<u8>& bytes) {
        for (const std::string& dir : {root + "/", root + "/dir/"}) {
            FILE* fp = std::fopen((dir + name).c_str(), "wb");
            ASSERT_NE(fp, nullptr) << name;
            std::fwrite(bytes.data(), 1, bytes.size(), fp);
            std::fclose(fp);
        }
    }
    u32 call_src(const std::string& name, const std::vector<u64>& args) {
        auto it = src_index.find(name);
        EXPECT_NE(it, src_index.end()) << name;
        if (it == src_index.end()) return 0xDEADBEEF;
        place_args_on(cpu, args);
        src_exports.entries[it->second].handler(marshaler);
        return static_cast<u32>(cpu.gpr.rax);
    }
    GuestAddr wstr(const std::string& s) {
        std::u16string u;
        for (char c : s) u.push_back(static_cast<char16_t>(static_cast<unsigned char>(c)));
        return put_wstr(u);
    }
    GuestAddr resolver() {
        const GuestAddr po = out_ptr();
        EXPECT_EQ(call_src("MFCreateSourceResolver", {po}), S_OK_HR);
        return static_cast<GuestAddr>(rd_ptr(po));
    }
    static std::string type_name(u32 t) {
        return t == 0 ? "MEDIASOURCE" : t == 1 ? "BYTESTREAM" : t == 2 ? "INVALID" : sfmt("%u", t);
    }
    struct Resolved {
        u32 hr{0};
        u32 type{0xCC};
        GuestAddr obj{0};
    };
    Resolved from_url(GuestAddr r, const std::string& url, u32 flags) {
        const GuestAddr pt = alloc(4), po = out_ptr();
        fill(pt, 4, 0xCC);
        Resolved x;
        x.hr = hr(MfIface::SourceResolver, r, 3, {wstr(url), flags, 0, pt, po});
        x.type = rd32(pt) == 0xCCCCCCCCu ? 204 : rd32(pt);
        x.obj = static_cast<GuestAddr>(rd_ptr(po));
        return x;
    }
    Resolved from_stream(GuestAddr r, GuestAddr bs, const char* url, u32 flags) {
        const GuestAddr pt = alloc(4), po = out_ptr();
        fill(pt, 4, 0xCC);
        Resolved x;
        x.hr = hr(MfIface::SourceResolver, r, 4, {bs, url ? wstr(url) : 0, flags, 0, pt, po});
        x.type = rd32(pt) == 0xCCCCCCCCu ? 204 : rd32(pt);
        x.obj = static_cast<GuestAddr>(rd_ptr(po));
        return x;
    }
    /// "mime: str=..." of a resolved source; shuts it down and releases it.
    std::string finish(const Resolved& x) {
        std::string mime;
        if (x.obj == 0) return mime;
        if (auto src = mgr.table().find_as<MfMediaSourceObject>(x.obj)) {
            GuestAddr pd = 0;
            if (src->create_presentation_descriptor(marshaler, pd) == S_OK_HR) {
                auto p = mgr.table().find_as<MfPresentationDescriptorObject>(pd);
                if (auto it = p->attrs.get(mfsrc::MF_PD_MIME_TYPE)) mime = "str=" + std::string(it->str.begin(), it->str.end());
                (void)mgr.table().release(marshaler, pd);
            }
            (void)src->shutdown(marshaler);
        }
        (void)mgr.runtime().release(marshaler, x.obj);
        return mime;
    }
    static u32 flags_of(const std::string& text) {
        u32 f = 0;
        usize at = 0;
        while (at <= text.size()) {
            const usize bar = text.find('|', at);
            const std::string w = text.substr(at, bar == std::string::npos ? std::string::npos : bar - at);
            if (w == "MEDIASOURCE") f |= kMediaSource;
            else if (w == "BYTESTREAM") f |= kByteStream;
            else if (w == "READ") f |= kRead;
            else if (w == "WRITE") f |= kWrite;
            else if (w == "KEEP_BYTE_STREAM_ALIVE_ON_FAIL") f |= kKeepAlive;
            else if (w == "DISABLE_LOCAL_PLUGINS") f |= kDisableLocal;
            else if (w == "CONTENT_DOES_NOT_HAVE_TO_MATCH") f |= kContent;
            if (bar == std::string::npos) break;
            at = bar + 1;
        }
        return f;
    }
    /// A Vitreo file stream over a file SetUp wrote (any name).
    GuestAddr existing_stream(const std::string& name) {
        const GuestAddr po = out_ptr();
        if (mgr.byte_streams().create_file(marshaler, 1, 0, 0, wstr("C:\\" + name), po) != S_OK_HR) return 0;
        return static_cast<GuestAddr>(rd_ptr(po));
    }
    /// stream_state of the probe: SetCurrentPosition(0) then Read(4).
    u32 read4(GuestAddr bs) {
        (void)mgr.byte_streams().bs_set_position(marshaler, bs, 0);
        u32 got = 0;
        return mgr.byte_streams().bs_read(marshaler, bs, alloc(4), 4, got);
    }
    DllExports src_exports;
    std::unordered_map<std::string, usize> src_index;
};

// "== Resolver sync": every CreateObjectFromURL(<file>, <flags>) row (HRESULT,
// MF_OBJECT_TYPE, the PD MIME type), the NULL-argument rows, and the
// CreateObjectFromByteStream rows the resolver decides.
TEST_P(MfResolverTest, SyncRowsReplay) {
    const Recording rec = Recording::load("mf_m5_source_probe", is64 ? 64 : 32);
    const auto rows = rec.section("Resolver sync");
    ASSERT_FALSE(rows.empty());
    const GuestAddr r = resolver();
    ASSERT_NE(r, 0u);
    usize checked = 0;
    for (usize i = 0; i < rows.size(); ++i) {
        const std::string& l = rows[i];
        if (l.rfind("CreateObjectFromURL(", 0) != 0 || l.find("NULL") != std::string::npos) continue;
        const usize comma = l.find(", "), close = l.find(") -> ");
        const std::string file = l.substr(20, comma - 20);
        const std::string flags = l.substr(comma + 2, close - comma - 2);
        const Resolved x = from_url(r, file, flags == "0" ? 0 : flags_of(flags));
        const std::string got = sfmt("%08x type=%u", x.hr, x.type);
        EXPECT_EQ(l.substr(close + 5), got) << l;
        const std::string mime = finish(x);
        if (i + 1 < rows.size() && rows[i + 1].rfind("  mime: ", 0) == 0) EXPECT_EQ("  mime: " + mime, rows[i + 1]) << l;
        ++checked;
    }
    EXPECT_EQ(checked, 29u);
    // "CreateObjectFromURL(NULL url / NULL type / NULL out) -> 80004003".
    const GuestAddr pt = alloc(4), po = out_ptr();
    EXPECT_EQ(hr(MfIface::SourceResolver, r, 3, {0, kMediaSource, 0, pt, po}), E_POINTER_HR);
    EXPECT_EQ(hr(MfIface::SourceResolver, r, 3, {wstr("av.mp4"), kMediaSource, 0, 0, po}), E_POINTER_HR);
    EXPECT_EQ(hr(MfIface::SourceResolver, r, 3, {wstr("av.mp4"), kMediaSource, 0, pt, 0}), E_POINTER_HR);
    // Byte streams: the URL's extension decides, MF_BYTESTREAM_CONTENT_TYPE does not.
    struct BsCase {
        const char* file;
        const char* url;
        u32 hr;
    };
    const BsCase cases[] = {
        {"av.mp4", nullptr, 0},            // "(av.mp4 at 100, url=NULL) -> 00000000 type=0"
        {"av.mp4", "x.mp3", 0xC00D36C4u},  // "url=x.mp3) -> c00d36c4 type=204"
        {"av.mp4", "x.wav", 0xC00D36C4u},  // "url=x.wav) -> c00d36c4"
        {"av.mp4", "x.mp4", 0},            // "url=x.mp4) -> 00000000"
        {"av.mp4", "x", 0},                // "url=x) -> 00000000"
        {"mp3_44s.mp3", nullptr, 0}, {"mp3_44s.mp3", "x.mp3", 0}, {"aac_lc48.aac", nullptr, 0}, {"aac_lc48.aac", "x.aac", 0},
        {"pcm16.wav", nullptr, 0},         {"pcm16.wav", "x.wav", 0},
        {"pcm16.wav", "x.mp4", 0xC00D36C4u},  // "(pcm16.wav url=x.mp4) -> c00d36c4"
        {"garbage.bin", nullptr, 0xC00D36C4u}, {"moov_last.mp4", nullptr, 0}, {"frag.mp4", "x.mp4", 0},
    };
    for (const auto& c : cases) {
        const GuestAddr bs = file_stream(c.file);
        const Resolved x = from_stream(r, bs, c.url, kMediaSource);
        EXPECT_EQ(x.hr, c.hr) << c.file << " " << (c.url ? c.url : "NULL");
        EXPECT_EQ(x.type, c.hr == 0 ? 0u : 204u) << c.file;
        auto own = mgr.table().find_as<MfByteStreamObject>(bs);
        // A failed resolution closes the stream ("stream=closed(c00d36b2)").
        if (c.hr != 0) {
            EXPECT_EQ(read4(bs), 0xC00D36B2u) << c.file;
        }
        (void)finish(x);
        (void)mgr.table().release(marshaler, bs);
    }
    // "CreateObjectFromByteStream(av.mp4, CONTENT_TYPE <any>) -> 00000000".
    for (const char* mime : {"video/mp4", "audio/mpeg", "text/plain"}) {
        const GuestAddr bs = file_stream("av.mp4");
        auto own = mgr.table().find_as<MfByteStreamObject>(bs);
        MfAttributeStore::Item it;
        it.key = mfsrc::MF_BYTESTREAM_CONTENT_TYPE;
        it.vt = 31;
        for (const char* p = mime; *p; ++p) it.str.push_back(static_cast<char16_t>(*p));
        own->attrs.set(marshaler, it);
        const Resolved x = from_stream(r, bs, nullptr, kMediaSource);
        EXPECT_EQ(x.hr, S_OK_HR) << mime;
        (void)finish(x);
        (void)mgr.table().release(marshaler, bs);
    }
    {
        // "CreateObjectFromByteStream(BYTESTREAM) -> c00d36b2", "stream after: closed(c00d36b2)";
        // "(0 flags) -> 00000000", "stream after: open".
        GuestAddr bs = file_stream("av.mp4");
        Resolved x = from_stream(r, bs, nullptr, kByteStream);
        EXPECT_EQ(x.hr, 0xC00D36B2u);
        EXPECT_EQ(read4(bs), 0xC00D36B2u);
        (void)mgr.table().release(marshaler, bs);
        bs = file_stream("av.mp4");
        x = from_stream(r, bs, nullptr, 0);
        EXPECT_EQ(x.hr, S_OK_HR);
        EXPECT_EQ(x.type, 0u);
        (void)finish(x);
        (void)mgr.table().release(marshaler, bs);
        // "(NULL type) -> 80004003", "(NULL stream) -> 80004003".
        bs = file_stream("av.mp4");
        EXPECT_EQ(hr(MfIface::SourceResolver, r, 4, {bs, 0, kMediaSource, 0, 0, out_ptr()}), E_POINTER_HR);
        EXPECT_EQ(hr(MfIface::SourceResolver, r, 4, {0, 0, kMediaSource, 0, alloc(4), out_ptr()}), E_POINTER_HR);
        (void)mgr.table().release(marshaler, bs);
        // "garbage byte stream fail KEEP_ALIVE -> c00d36c4 ... stream=closed(c00d36b2)".
        bs = file_stream("garbage.bin");
        x = from_stream(r, bs, nullptr, kMediaSource | kKeepAlive);
        EXPECT_EQ(x.hr, 0xC00D36C4u);
        EXPECT_EQ(read4(bs), 0xC00D36B2u);
        (void)mgr.table().release(marshaler, bs);
    }
    // "CreateObjectFromURL(av.mp4, BYTESTREAM) ... bytestream attrs MF_BYTESTREAM_ORIGIN_NAME str len=6".
    {
        const Resolved x = from_url(r, "av.mp4", kByteStream);
        ASSERT_EQ(x.hr, S_OK_HR);
        EXPECT_EQ(x.type, 1u);
        auto own = mgr.table().find_as<MfByteStreamObject>(x.obj);
        ASSERT_TRUE(own);
        auto name = own->attrs.get(mfsrc::MF_BYTESTREAM_ORIGIN_NAME);
        ASSERT_TRUE(name.has_value());
        EXPECT_EQ(name->str.size(), 6u);
        EXPECT_EQ(own->attrs.count(), 2u);  // "bytestream attrs count -> 00000000 2"
        (void)mgr.runtime().release(marshaler, x.obj);
    }
    (void)mgr.table().release(marshaler, r);
    EXPECT_TRUE(eventually([&] { return mgr.live_object_count() == baseline_objects; })) << mgr.live_object_count();
}

// "== Resolver URLs": every URL form and extension.
TEST_P(MfResolverTest, UrlFormsReplay) {
    const Recording rec = Recording::load("mf_m5_source_probe", is64 ? 64 : 32);
    const auto rows = rec.section("Resolver URLs");
    ASSERT_FALSE(rows.empty());
    const GuestAddr r = resolver();
    usize checked = 0;
    for (usize i = 0; i < rows.size(); ++i) {
        const std::string& l = rows[i];
        if (l.rfind("  ", 0) == 0) continue;
        const usize arrow = l.rfind(" -> ");
        std::string url = l.substr(0, arrow);
        if (url == "(empty)") url.clear();
        const Resolved x = from_url(r, url, kMediaSource);
        std::string want = l.substr(arrow + 4);
        // Network schemes have no handler in Vitreo (decision 11):
        // MF_E_UNSUPPORTED_SCHEME, not the recorded connect failure c00d0035.
        if (url.rfind("http://", 0) == 0) want = "c00d36c3";
        EXPECT_EQ(sfmt("%08x", x.hr), want) << url;
        const std::string mime = finish(x);
        if (i + 1 < rows.size() && rows[i + 1].rfind("  mime: ", 0) == 0) EXPECT_EQ("  mime: " + mime, rows[i + 1]) << url;
        ++checked;
    }
    EXPECT_EQ(checked, 28u);
    (void)mgr.table().release(marshaler, r);
    EXPECT_TRUE(eventually([&] { return mgr.live_object_count() == baseline_objects; })) << mgr.live_object_count();
}

// Decision 11: http / https / rtsp / mms have no Vitreo source.
TEST_P(MfResolverTest, HttpIsUnsupportedScheme) {
    const GuestAddr r = resolver();
    for (const char* u : {"http://127.0.0.1:9/x.mp4", "https://example.invalid/a.mp4", "rtsp://h/x", "mms://h/x", "foo:bar"}) {
        const Resolved x = from_url(r, u, kMediaSource);
        EXPECT_EQ(x.hr, 0xC00D36C3u) << u;
        EXPECT_EQ(x.type, 204u) << u;
    }
    (void)mgr.table().release(marshaler, r);
}

// Review focus 1: a truncated moov is "trunc_moov.mp4 -> c00d36c4" both ways;
// a truncated mdat resolves ("trunc_mdat.mp4 -> 00000000").
TEST_P(MfResolverTest, TruncatedMoovResult) {
    const GuestAddr r = resolver();
    for (u32 f : {kMediaSource, kMediaSource | kContent}) {
        EXPECT_EQ(from_url(r, "trunc_moov.mp4", f).hr, 0xC00D36C4u);
        const Resolved x = from_url(r, "trunc_mdat.mp4", f);
        EXPECT_EQ(x.hr, S_OK_HR);
        EXPECT_EQ(finish(x), "str=video/mp4");
    }
    (void)mgr.table().release(marshaler, r);
    EXPECT_TRUE(eventually([&] { return mgr.live_object_count() == baseline_objects; })) << mgr.live_object_count();
}

// "== Resolver byte streams": a guest stream that is not seekable fails
// c00d36ee after "caps pos len QI(IID_IMFAttributes) close" with no read;
// GetLength failing is E_FAIL (MP3: c00d36c4); 1-byte reads are not looped
// (c00d36c4, MP3 c00d3e84); every failure closes the stream.
TEST_P(MfResolverTest, GuestByteStreamWithoutLength) {
    const GuestAddr r = resolver();
    struct Case {
        const char* file;
        u32 not_seekable, no_length, one_byte;
    };
    const Case cases[] = {{"co64.mp4", 0xC00D36EEu, 0x80004005u, 0xC00D36C4u},
                          {"moov_last.mp4", 0xC00D36EEu, 0x80004005u, 0xC00D36C4u},
                          {"aac_lc48.aac", 0xC00D36EEu, 0x80004005u, 0xC00D36C4u},
                          {"mp3_44s.mp3", 0xC00D36EEu, 0xC00D36C4u, 0xC00D3E84u},
                          {"pcm16.wav", 0xC00D36EEu, 0x80004005u, 0xC00D36C4u}};
    for (const auto& c : cases) {
        const std::string ext = std::string(c.file).substr(std::string(c.file).rfind('.'));
        const std::string url = "x" + ext;
        {
            auto st = make_fake_stream(mediatest::container(c.file).bytes);
            st->seekable = false;
            const Resolved x = from_stream(r, st->cell, url.c_str(), kMediaSource);
            EXPECT_EQ(x.hr, c.not_seekable) << c.file;
            EXPECT_EQ(st->calls(), "caps pos len QI(IID_IMFAttributes) close") << c.file;
            EXPECT_TRUE(st->closed);
        }
        {
            auto st = make_fake_stream(mediatest::container(c.file).bytes);
            st->length_fails = true;
            const Resolved x = from_stream(r, st->cell, url.c_str(), kMediaSource);
            EXPECT_EQ(x.hr, c.no_length) << c.file;
            EXPECT_TRUE(st->closed) << c.file;
        }
        {
            auto st = make_fake_stream(mediatest::container(c.file).bytes);
            st->max_read = 1;
            const Resolved x = from_stream(r, st->cell, url.c_str(), kMediaSource);
            EXPECT_EQ(x.hr, c.one_byte) << c.file;
            EXPECT_TRUE(st->closed) << c.file;
        }
        {
            auto st = make_fake_stream(mediatest::container(c.file).bytes);
            const Resolved x = from_stream(r, st->cell, url.c_str(), kMediaSource);
            EXPECT_EQ(x.hr, S_OK_HR) << c.file;
            (void)finish(x);
            EXPECT_TRUE(eventually([&] { return st->closed; })) << c.file;  // "closed=yes" after the source's Shutdown
        }
    }
    (void)mgr.table().release(marshaler, r);
    EXPECT_TRUE(eventually([&] { return mgr.live_object_count() == baseline_objects; })) << mgr.live_object_count();
}

// mf_m5_fix2_probe "== Fix2 resolver hints": what types a byte stream given
// without a URL - a guest stream with and without IMFAttributes, its
// MF_BYTESTREAM_ORIGIN_NAME / MF_BYTESTREAM_CONTENT_TYPE, a file stream with
// its origin removed or replaced, CONTENT_DOES_NOT_HAVE_TO_MATCH, and the
// Source Reader over the same streams. Every row's HRESULT and object type
// (the call lists are Windows' handler internals, not replayed).
TEST_P(MfResolverTest, ByteStreamHintRowsReplay) {
    const Recording rec = Recording::load("mf_m5_fix2_probe", is64 ? 64 : 32);
    const auto rows = rec.section("Fix2 resolver hints");
    const GuestAddr r = resolver();
    const auto str16 = [](const std::string& s) { return std::u16string(s.begin(), s.end()); };
    const auto string_item = [&](const MfGuid& key, const std::string& v) {
        MfAttributeStore::Item it;
        it.key = key;
        it.vt = 31;  // VT_LPWSTR
        it.str = str16(v);
        return it;
    };
    // A guest stream; with @p with_attrs an IMFAttributes holding the hints.
    std::vector<std::shared_ptr<FakeStream>> keep;
    std::vector<GuestAddr> attr_cells;
    const auto guest = [&](const std::string& file, bool seekable, bool with_attrs, const std::string& origin,
                           const std::string& mime) {
        auto st = make_fake_stream(mediatest::container(file == "av_as.mp3" || file == "noext" ? "av.mp4" : file).bytes);
        st->seekable = seekable;
        if (with_attrs) {
            const GuestAddr po = out_ptr();
            EXPECT_EQ(mgr.create_object(marshaler, MfIface::Attributes, po), S_OK_HR);
            st->attrs = static_cast<GuestAddr>(rd_ptr(po));
            auto a = mgr.table().find_as<MfAttributeObject>(st->attrs);
            if (!origin.empty()) a->attrs.set(marshaler, string_item(mfsrc::MF_BYTESTREAM_ORIGIN_NAME, origin));
            if (!mime.empty()) a->attrs.set(marshaler, string_item(mfsrc::MF_BYTESTREAM_CONTENT_TYPE, mime));
            attr_cells.push_back(st->attrs);
        }
        keep.push_back(st);
        return st->cell;
    };
    // A Vitreo file stream (MFCreateFile) with its origin removed ("") or replaced.
    const auto file = [&](const std::string& f, const std::optional<std::string>& origin) {
        const GuestAddr bs = existing_stream(f);
        auto own = mgr.table().find_as<MfByteStreamObject>(bs);
        EXPECT_TRUE(own) << f;
        if (own && origin) {
            if (origin->empty()) own->attrs.erase(marshaler, mfsrc::MF_BYTESTREAM_ORIGIN_NAME);
            else own->attrs.set(marshaler, string_item(mfsrc::MF_BYTESTREAM_ORIGIN_NAME, *origin));
        }
        return bs;
    };
    usize checked = 0;
    for (const std::string& l : rows) {
        const usize arrow = l.find(" -> ");
        if (arrow == std::string::npos) continue;
        const usize sp = l.find(' ');
        const std::string f = l.substr(0, sp), c = l.substr(sp + 1, arrow - sp - 1);
        const std::string result = l.substr(arrow + 4, l.find(" calls=") - arrow - 4);
        const std::string origin_file = f;  // the probe's guest streams answer the file's own name
        GuestAddr bs = 0;
        const char* url = nullptr;
        u32 flags = kMediaSource;
        bool reader = false;
        std::string cs = c;
        const auto take = [&](const std::string& suffix) {
            if (cs.size() >= suffix.size() && cs.compare(cs.size() - suffix.size(), suffix.size(), suffix) == 0) {
                cs.resize(cs.size() - suffix.size());
                return true;
            }
            return false;
        };
        if (take(" CONTENT")) flags |= kContent;
        std::string url_s;
        if (const usize u = cs.find(" url="); u != std::string::npos) {
            url_s = cs.substr(u + 5);
            cs.resize(u);
            if (url_s != "NULL") url = url_s.c_str();
        }
        if (cs == "guest") bs = guest(f, true, false, "", "");
        else if (cs == "attrs(empty)") bs = guest(f, true, true, "", "");
        else if (cs == "attrs(origin=file)") bs = guest(f, true, true, origin_file, "");
        else if (cs.rfind("attrs(origin=", 0) == 0) bs = guest(f, true, true, cs.substr(13, cs.size() - 14), "");
        else if (cs.rfind("attrs(mime=", 0) == 0) bs = guest(f, true, true, "", cs.substr(11, cs.size() - 12));
        else if (cs == "file") bs = file(f, std::nullopt);
        else if (cs == "file origin removed") bs = file(f, std::string());
        else if (cs.rfind("file origin=", 0) == 0) bs = file(f, cs.substr(12));
        else if (cs == "reader guest") reader = true, bs = guest(f, true, false, "", "");
        else if (cs == "reader attrs(empty)") reader = true, bs = guest(f, true, true, "", "");
        else if (cs == "reader attrs(origin=x.mp3)") reader = true, bs = guest(f, true, true, "x.mp3", "");
        else if (cs == "reader file origin removed") reader = true, bs = file(f, std::string());
        else if (cs == "reader non-seekable guest") reader = true, bs = guest(f, false, false, "", "");
        else {
            ADD_FAILURE() << "unparsed row: " << l;
            continue;
        }
        ASSERT_NE(bs, 0u) << l;
        std::string got;
        if (reader) {
            GuestAddr rd = 0;
            const u32 h = mf_source_reader_from_byte_stream(mgr, marshaler, bs, 0, rd);
            got = sfmt("%08x", h);
            if (rd) (void)mgr.runtime().release(marshaler, rd);
        } else {
            const GuestAddr pt = alloc(4), po = out_ptr();
            EXPECT_TRUE(memory.write_u32(pt, 2).is_ok());  // the probe's MF_OBJECT_INVALID
            Resolved x;
            x.hr = hr(MfIface::SourceResolver, r, 4, {bs, url ? wstr(url) : 0, flags, 0, pt, po});
            x.type = rd32(pt);
            x.obj = static_cast<GuestAddr>(rd_ptr(po));
            got = sfmt("%08x type=%s", x.hr, type_name(x.type).c_str());
            (void)finish(x);
        }
        EXPECT_EQ(got, result) << l;
        if (keep.empty() || keep.back()->cell != bs) (void)mgr.table().release(marshaler, bs);
        ++checked;
    }
    EXPECT_EQ(checked, 6u * 23u);
    for (const GuestAddr a : attr_cells) (void)mgr.table().release(marshaler, a);
    (void)mgr.table().release(marshaler, r);
}

// "== Resolver byte streams": the built-in handlers'
// GetMaxNumberOfBytesRequiredForResolution, through the handler objects.
TEST_P(MfResolverTest, ByteStreamHandlerRowsReplay) {
    const Recording rec = Recording::load("mf_m5_source_probe", is64 ? 64 : 32);
    const auto rows = rec.section("Resolver byte streams");
    usize checked = 0;
    for (usize i = 0; i + 1 < rows.size(); ++i) {
        if (rows[i].rfind("HKLM ByteStreamHandlers .", 0) != 0 || rows[i].find("values=1") == std::string::npos) continue;
        const std::string ext = rows[i].substr(24, rows[i].find(':') - 24);
        const std::string want = rows[i + 1].substr(rows[i + 1].rfind(' ') + 1);
        std::u16string e(ext.begin(), ext.end());
        const auto kind = MfSourceResolution::builtin_kind(e);
        ASSERT_NE(kind, vitreo::media::ContainerKind::Unknown) << ext;
        const GuestAddr h = mgr.table().create(marshaler, std::make_shared<MfByteStreamHandlerObject>(mgr, kind),
                                               MfIface::ByteStreamHandler);
        const GuestAddr q = alloc(8);
        EXPECT_EQ(hr(MfIface::ByteStreamHandler, h, 6, {q}), S_OK_HR);
        EXPECT_EQ(std::to_string(rd64(q)), want) << ext;
        // Begin / End over a byte stream of that container: a media source.
        const char* file = kind == vitreo::media::ContainerKind::IsoBmff ? "av.mp4"
                           : kind == vitreo::media::ContainerKind::Adts  ? "aac_lc48.aac"
                           : kind == vitreo::media::ContainerKind::Wave  ? "pcm16.wav"
                                                                 : "mp3_44s.mp3";
        const GuestAddr bs = file_stream(file);
        std::atomic<GuestAddr> result{0};
        auto cb = std::make_shared<MfHostCallbackObject>([&](Marshaler&, GuestAddr res) {
            mgr.runtime().add_ref(marshaler, res);
            result.store(res);
        });
        const GuestAddr cbc = mgr.table().create(marshaler, cb, MfIface::AsyncCallback);
        const GuestAddr cookie = out_ptr();
        EXPECT_EQ(hr(MfIface::ByteStreamHandler, h, 3, {bs, wstr("file:x" + ext), kMediaSource, 0, cookie, cbc, 0}), S_OK_HR);
        EXPECT_EQ(rd_ptr(cookie), 0u);
        ASSERT_TRUE(eventually([&] { return result.load() != 0; }));
        const GuestAddr pt = alloc(4), po = out_ptr();
        EXPECT_EQ(hr(MfIface::ByteStreamHandler, h, 4, {result.load(), pt, po}), S_OK_HR);
        EXPECT_EQ(rd32(pt), 0u);
        Resolved x;
        x.obj = static_cast<GuestAddr>(rd_ptr(po));
        EXPECT_NE(x.obj, 0u);
        (void)finish(x);
        (void)mgr.runtime().release(marshaler, result.load());
        (void)mgr.table().release(marshaler, cbc);
        (void)mgr.table().release(marshaler, bs);
        (void)mgr.table().release(marshaler, h);
        ++checked;
    }
    EXPECT_EQ(checked, 10u);
    EXPECT_TRUE(eventually([&] { return mgr.live_object_count() == baseline_objects; })) << mgr.live_object_count();
}

INSTANTIATE_TEST_SUITE_P(, MfResolverTest, ::testing::Bool(), bits_name);

// ---------------------------------------------------------------- async

class MfResolverAsync : public MfResolverTest {
protected:
    struct Cb {
        GuestAddr cell{0};
        std::atomic<u32> invoked{0};
        std::atomic<bool> other_thread{false};
        std::atomic<GuestAddr> result{0};
        std::atomic<u32> status{0};
    };
    std::shared_ptr<Cb> make_cb() {
        auto c = std::make_shared<Cb>();
        const auto me = std::this_thread::get_id();
        auto obj = std::make_shared<MfHostCallbackObject>([this, c, me](Marshaler& wm, GuestAddr res) {
            c->other_thread.store(std::this_thread::get_id() != me);
            mgr.runtime().add_ref(wm, res);
            c->status.store(mgr.async().status_of(wm, res));
            c->result.store(res);
            c->invoked.fetch_add(1);
        });
        c->cell = mgr.table().create(marshaler, obj, MfIface::AsyncCallback);
        return c;
    }
    std::string end_text(GuestAddr r, u32 slot, GuestAddr result) {
        const GuestAddr pt = alloc(4), po = out_ptr();
        const u32 h = hr(MfIface::SourceResolver, r, slot, {result, pt, po});
        const GuestAddr obj = static_cast<GuestAddr>(rd_ptr(po));
        if (obj) {
            if (auto src = mgr.table().find_as<MfMediaSourceObject>(obj)) (void)src->shutdown(marshaler);
            (void)mgr.runtime().release(marshaler, obj);
        }
        return sfmt("%08x type=%s", h, type_name(rd32(pt)).c_str());
    }
};

// "== Resolver async" (the rows Vitreo reproduces; the unknown-cookie fault
// is E_INVALIDARG).
TEST_P(MfResolverAsync, AsyncAndCancelRowsReplay) {
    const GuestAddr r = resolver();
    {
        // "BeginURL plain -> 00000000 cookie=set"; "URL plain: callback=yes
        // thread=different status=00000000 End -> 00000000 type=MEDIASOURCE
        // state=same End twice -> 00000000".
        auto cb = make_cb();
        const GuestAddr cookie = out_ptr(), state = make_fake();
        ASSERT_EQ(hr(MfIface::SourceResolver, r, 5, {wstr("av.mp4"), kMediaSource, 0, cookie, cb->cell, state}), S_OK_HR);
        EXPECT_NE(rd_ptr(cookie), 0u);
        ASSERT_TRUE(eventually([&] { return cb->invoked.load() == 1; }));
        EXPECT_TRUE(cb->other_thread.load());
        EXPECT_EQ(cb->status.load(), S_OK_HR);
        const GuestAddr ps = out_ptr();
        EXPECT_EQ(hr(MfIface::AsyncResult, cb->result.load(), 3, {ps}), S_OK_HR);  // GetState
        EXPECT_EQ(rd_ptr(ps), state);
        (void)mgr.runtime().release(marshaler, state);
        EXPECT_EQ(end_text(r, 6, cb->result.load()), "00000000 type=MEDIASOURCE");
        EXPECT_EQ(end_text(r, 6, cb->result.load()), "00000000 type=MEDIASOURCE");  // End twice
        (void)mgr.runtime().release(marshaler, static_cast<GuestAddr>(rd_ptr(cookie)));
        // "CancelURL after completion -> 00000000".
        (void)mgr.runtime().release(marshaler, cb->result.load());
        (void)mgr.table().release(marshaler, cb->cell);
    }
    {
        // "BeginURL cookie NULL -> 00000000 cookie=null" then success.
        auto cb = make_cb();
        ASSERT_EQ(hr(MfIface::SourceResolver, r, 5, {wstr("av.mp4"), kMediaSource, 0, 0, cb->cell, 0}), S_OK_HR);
        ASSERT_TRUE(eventually([&] { return cb->invoked.load() == 1; }));
        EXPECT_EQ(end_text(r, 6, cb->result.load()), "00000000 type=MEDIASOURCE");
        (void)mgr.runtime().release(marshaler, cb->result.load());
        (void)mgr.table().release(marshaler, cb->cell);
    }
    {
        // "CancelURL at once -> 00000000"; "URL cancel at once: callback=yes ...
        // status=80004004 End -> 80004004 type=INVALID".
        auto cb = make_cb();
        const GuestAddr cookie = out_ptr();
        ASSERT_EQ(hr(MfIface::SourceResolver, r, 5, {wstr("av.mp4"), kMediaSource, 0, cookie, cb->cell, 0}), S_OK_HR);
        EXPECT_EQ(hr(MfIface::SourceResolver, r, 9, {static_cast<GuestAddr>(rd_ptr(cookie))}), S_OK_HR);
        ASSERT_TRUE(eventually([&] { return cb->invoked.load() == 1; }));
        EXPECT_EQ(cb->status.load(), 0x80004004u);
        EXPECT_EQ(end_text(r, 6, cb->result.load()), "80004004 type=INVALID");
        // Cancel after completion: S_OK, nothing changes.
        EXPECT_EQ(hr(MfIface::SourceResolver, r, 9, {static_cast<GuestAddr>(rd_ptr(cookie))}), S_OK_HR);
        (void)mgr.runtime().release(marshaler, static_cast<GuestAddr>(rd_ptr(cookie)));
        (void)mgr.runtime().release(marshaler, cb->result.load());
        (void)mgr.table().release(marshaler, cb->cell);
    }
    {
        // "EndURL with a foreign result -> 80004002 type=INVALID".
        const GuestAddr foreign = mgr.async().new_result(marshaler, 0, 0, 0);
        EXPECT_EQ(end_text(r, 6, foreign), "80004002 type=INVALID");
        EXPECT_EQ(end_text(r, 8, foreign), "80004002 type=INVALID");
        (void)mgr.runtime().release(marshaler, foreign);
        // "BeginURL NULL callback -> 80004003 cookie=null".
        const GuestAddr cookie = out_ptr();
        EXPECT_EQ(hr(MfIface::SourceResolver, r, 5, {wstr("av.mp4"), kMediaSource, 0, cookie, 0, 0}), E_POINTER_HR);
        EXPECT_EQ(rd_ptr(cookie), 0u);
    }
    {
        // "URL garbage.mp4: ... status=c00d36c4 End -> c00d36c4 type=INVALID End twice -> c00d36c4".
        auto cb = make_cb();
        ASSERT_EQ(hr(MfIface::SourceResolver, r, 5, {wstr("garbage.mp4"), kMediaSource, 0, 0, cb->cell, 0}), S_OK_HR);
        ASSERT_TRUE(eventually([&] { return cb->invoked.load() == 1; }));
        EXPECT_EQ(cb->status.load(), 0xC00D36C4u);
        EXPECT_EQ(end_text(r, 6, cb->result.load()), "c00d36c4 type=INVALID");
        EXPECT_EQ(end_text(r, 6, cb->result.load()), "c00d36c4 type=INVALID");
        (void)mgr.runtime().release(marshaler, cb->result.load());
        (void)mgr.table().release(marshaler, cb->cell);
    }
    for (const char* file : {"av.mp4", "garbage.mp4"}) {
        // "BeginByteStream plain -> 00000000 cookie=null"; "ByteStream
        // garbage.mp4: ... status=c00d36c4".
        auto cb = make_cb();
        const GuestAddr cookie = out_ptr(), bs = existing_stream(file);
        ASSERT_EQ(hr(MfIface::SourceResolver, r, 7, {bs, 0, kMediaSource, 0, cookie, cb->cell, 0}), S_OK_HR);
        EXPECT_EQ(rd_ptr(cookie), 0u);
        ASSERT_TRUE(eventually([&] { return cb->invoked.load() == 1; }));
        EXPECT_TRUE(cb->other_thread.load());
        const bool ok = std::string(file) == "av.mp4";
        EXPECT_EQ(cb->status.load(), ok ? S_OK_HR : 0xC00D36C4u);
        EXPECT_EQ(end_text(r, 8, cb->result.load()), ok ? "00000000 type=MEDIASOURCE" : "c00d36c4 type=INVALID");
        EXPECT_EQ(end_text(r, 8, cb->result.load()), ok ? "00000000 type=MEDIASOURCE" : "c00d36c4 type=INVALID");
        (void)mgr.runtime().release(marshaler, cb->result.load());
        (void)mgr.table().release(marshaler, cb->cell);
        (void)mgr.table().release(marshaler, bs);
    }
    // "BeginByteStream NULL callback -> 80004003", "CancelObjectCreation(NULL) -> 80004003".
    EXPECT_EQ(hr(MfIface::SourceResolver, r, 7, {file_stream("av.mp4"), 0, kMediaSource, 0, 0, 0, 0}), E_POINTER_HR);
    EXPECT_EQ(hr(MfIface::SourceResolver, r, 9, {0}), E_POINTER_HR);
    // Windows faults on an unknown cookie (recorded "exception c0000005"):
    // Vitreo refuses it (deviation).
    EXPECT_EQ(hr(MfIface::SourceResolver, r, 9, {make_fake()}), E_INVALIDARG_HR);
    (void)mgr.table().release(marshaler, r);
}

INSTANTIATE_TEST_SUITE_P(, MfResolverAsync, ::testing::Bool(), bits_name);

// ---------------------------------------------------------------- handlers

class MfHandlersTest : public MfResolverTest {
protected:
    std::mutex log_mu;
    std::vector<std::string> log;
    void note(std::string s) {
        std::lock_guard<std::mutex> lock(log_mu);
        log.push_back(std::move(s));
    }
    std::string calls() {
        std::lock_guard<std::mutex> lock(log_mu);
        std::string s;
        for (const auto& l : log) s += (s.empty() ? "" : " ") + l;
        log.clear();
        return s.empty() ? "none" : s;
    }
    std::string wtext(GuestAddr p) {
        std::string s;
        for (GuestAddr at = p; p && s.size() < 512; at += 2) {
            const u16 c = memory.read_u16(at).value();
            if (!c) break;
            s.push_back(static_cast<char>(c));
        }
        return s;
    }
    static std::string iid_text(const MfGuid& g) {
        if (g == mfsrc::kIidIMFByteStreamHandler) return "IID_IMFByteStreamHandler";
        if (g == mfsrc::kIidIMFSchemeHandler) return "IID_IMFSchemeHandler";
        if (g == mfsrc::kIidIMFAttributes) return "IID_IMFAttributes";
        return "{unnamed}";
    }
    /// The probe's refusing handler (MF_E_UNSUPPORTED_SCHEME /
    /// MF_E_UNSUPPORTED_BYTESTREAM_TYPE through its callback).
    GuestAddr make_handler(bool scheme) {
        const GuestAddr h = make_fake();
        FakeGuestObject& f = fake(h);
        f.slots[0] = [this, h](Marshaler& m, const u64* a, usize) -> u32 {
            const MfGuid iid = m.read_struct<MfGuid>(static_cast<GuestAddr>(a[1])).value();
            const bool ok = iid == kIID_IUnknown || iid == mfsrc::kIidIMFByteStreamHandler || iid == mfsrc::kIidIMFSchemeHandler;
            if (!ok) note("hQI(" + iid_text(iid) + ")");
            (void)m.write_ptr(static_cast<GuestAddr>(a[2]), ok ? h : 0);
            if (ok) ++fakes.at(h).refs;
            return ok ? S_OK_HR : E_NOINTERFACE_HR;
        };
        f.slots[3] = [this, scheme](Marshaler& m, const u64* a, usize) -> u32 {
            const u32 k = scheme ? 0 : 1;
            const std::string url = wtext(static_cast<GuestAddr>(a[1 + k]));
            const u32 flags = static_cast<u32>(a[2 + k]);
            const bool props = a[3 + k] != 0;
            const GuestAddr cb = static_cast<GuestAddr>(a[5 + k]), st = static_cast<GuestAddr>(a[6 + k]);
            note(scheme ? sfmt("sBegin(%s,%x,props=%s)", url.c_str(), flags, props ? "set" : "null")
                        : sfmt("hBegin(bs,%s,%x,props=%s)", url.c_str(), flags, props ? "set" : "null"));
            const GuestAddr res = mgr.async().new_result(m, 0, cb, st);
            (void)mgr.async().set_status(m, res, scheme ? 0xC00D36C3u : 0xC00D36C4u);
            const u64 inv[2] = {cb, res};
            (void)mgr.runtime().call(m, cb, 4, inv, 2);
            (void)mgr.runtime().release(m, res);
            return S_OK_HR;
        };
        f.slots[4] = [this, scheme](Marshaler& m, const u64* a, usize) -> u32 {
            note(scheme ? "sEnd" : "hEnd");
            return mgr.async().status_of(m, static_cast<GuestAddr>(a[1]));
        };
        return h;
    }
    /// The probe's activate: ActivateObject hands out a new refusing handler.
    GuestAddr make_activate(bool scheme) {
        const GuestAddr act = make_fake();
        FakeGuestObject& f = fake(act);
        f.slots[33] = [this, scheme](Marshaler& m, const u64* a, usize) -> u32 {
            const MfGuid iid = m.read_struct<MfGuid>(static_cast<GuestAddr>(a[1])).value();
            note("aActivate(" + iid_text(iid) + ")");
            (void)m.write_ptr(static_cast<GuestAddr>(a[2]), make_handler(scheme));
            return S_OK_HR;
        };
        f.slots[34] = [this](Marshaler&, const u64*, usize) -> u32 { note("aShutdown"); return S_OK_HR; };
        f.slots[35] = [this](Marshaler&, const u64*, usize) -> u32 { note("aDetach"); return S_OK_HR; };
        return act;
    }
    std::string resolve_logged(GuestAddr r, const std::string& url, u32 flags) {
        (void)calls();
        const Resolved x = from_url(r, url, flags);
        const std::string t = x.hr == 0 ? type_name(x.type) : "INVALID";
        (void)finish(x);
        return sfmt("%08x type=%s calls: ", x.hr, t.c_str()) + calls();
    }
    /// A recorded "<name> -> <hr> type=<t> calls=N: <list>" row as Vitreo
    /// prints it: without the call count and the undocumented handler QI.
    static std::string want(const Recording& rec, const std::string& name) {
        for (const auto& l : rec.section("Local handlers")) {
            if (l.rfind(name + " -> ", 0) != 0) continue;
            std::string rest = l.substr(name.size() + 4);
            const usize c = rest.find(" calls=");
            const usize colon = rest.find(": ", c);
            std::string list = rest.substr(colon + 2);
            for (usize at; (at = list.find(" hQI({unnamed})")) != std::string::npos;) list.erase(at, 15);
            return rest.substr(0, c) + " calls: " + list;
        }
        return "<missing " + name + ">";
    }
};

// "== Local handlers": registration rules, the order the resolver asks
// local handlers in, the URL each gets, DISABLE_LOCAL_PLUGINS, content
// matching after a refusal, the supported lists and the drop at MFShutdown.
TEST_P(MfHandlersTest, LocalRegistrationRowsReplay) {
    const Recording rec = Recording::load("mf_m5_source_probe", is64 ? 64 : 32);
    ASSERT_EQ(mgr.startup(0x00020070u), S_OK_HR);
    const GuestAddr bsa = make_activate(false), sca = make_activate(true);
    auto reg_bs = [&](const char* ext, const char* mime, GuestAddr act) {
        return call_src("MFRegisterLocalByteStreamHandler", {ext ? wstr(ext) : 0, mime ? wstr(mime) : 0, act});
    };
    auto reg_sc = [&](const char* s, GuestAddr act) { return call_src("MFRegisterLocalSchemeHandler", {s ? wstr(s) : 0, act}); };
    EXPECT_EQ(reg_bs(nullptr, nullptr, bsa), E_INVALIDARG_HR);
    EXPECT_EQ(reg_bs(".vprb", nullptr, 0), E_INVALIDARG_HR);
    EXPECT_EQ(reg_bs(nullptr, nullptr, 0), E_INVALIDARG_HR);
    EXPECT_EQ(reg_sc(nullptr, sca), E_INVALIDARG_HR);
    EXPECT_EQ(reg_sc("vitreoprobe:", 0), E_INVALIDARG_HR);
    (void)calls();
    EXPECT_EQ(reg_bs("vprbx", nullptr, bsa), S_OK_HR);
    EXPECT_EQ(reg_bs(nullptr, "video/x-vitreo-probe", bsa), S_OK_HR);
    EXPECT_EQ(reg_bs(".vprb", nullptr, bsa), S_OK_HR);
    EXPECT_EQ(reg_bs(".vprb", nullptr, bsa), S_OK_HR);
    EXPECT_EQ(reg_sc("vitreoprobe:", sca), S_OK_HR);
    EXPECT_EQ(reg_sc("vprbnocolon", sca), S_OK_HR);
    EXPECT_EQ(calls(), "aShutdown");  // "registration calls into the activates calls=1: aShutdown"
    // "activate refs after registration: bytestream=3 scheme=2".
    EXPECT_EQ(fake_refs(bsa) - 1, 3u);
    EXPECT_EQ(fake_refs(sca) - 1, 2u);
    const GuestAddr r = resolver();
    const std::pair<const char*, std::pair<const char*, u32>> rows[] = {
        {"resolve vitreoprobe:x", {"vitreoprobe:x", kMediaSource}},
        {"resolve vprbnocolon:x", {"vprbnocolon:x", kMediaSource}},
        {"resolve av.vprb (local .vprb handler refuses)", {"av.vprb", kMediaSource}},
        {"resolve av.vprbx (registered without the dot)", {"av.vprbx", kMediaSource}},
        {"resolve av.vprb DISABLE_LOCAL_PLUGINS", {"av.vprb", kMediaSource | kDisableLocal}},
        {"resolve av.vprb CONTENT_DOES_NOT_HAVE_TO_MATCH", {"av.vprb", kMediaSource | kContent}},
    };
    for (const auto& [name, c] : rows) EXPECT_EQ(resolve_logged(r, c.first, c.second), want(rec, name)) << name;
    const GuestAddr mp4 = make_activate(false);
    EXPECT_EQ(reg_bs(".mp4", nullptr, mp4), S_OK_HR);
    EXPECT_EQ(resolve_logged(r, "av.mp4", kMediaSource), want(rec, "resolve av.mp4 with a refusing local .mp4 handler"));
    EXPECT_EQ(resolve_logged(r, "av.mp4", kMediaSource | kDisableLocal), want(rec, "resolve av.mp4 DISABLE_LOCAL_PLUGINS"));
    for (const char* url : {"x.mp4", static_cast<const char*>(nullptr)}) {
        (void)calls();
        const GuestAddr bs = file_stream("av.mp4");
        const Resolved x = from_stream(r, bs, url, kMediaSource);
        const std::string got = sfmt("%08x type=%s calls: ", x.hr, type_name(x.type).c_str()) + calls();
        (void)finish(x);
        (void)mgr.table().release(marshaler, bs);
        EXPECT_EQ(got, want(rec, url ? "byte stream url=x.mp4 with the local .mp4 handler"
                                     : "byte stream url=NULL with the local .mp4 handler"));
    }
    EXPECT_EQ(reg_sc("file:", sca), S_OK_HR);
    EXPECT_EQ(resolve_logged(r, "av.mp4", kMediaSource), want(rec, "resolve av.mp4 with a refusing local file: handler"));
    EXPECT_EQ(resolve_logged(r, "file:av.mp4", kMediaSource),
              want(rec, "resolve file:///av.mp4 form with a refusing local file: handler"));
    // "MFGetSupportedSchemes after local registration: vitreoprobe:=yes", "... video/x-vitreo-probe=yes".
    const auto schemes = mf_supported_schemes(mgr), mimes = mf_supported_mime_types(mgr);
    EXPECT_NE(std::find(schemes.begin(), schemes.end(), u"vitreoprobe:"), schemes.end());
    EXPECT_NE(std::find(mimes.begin(), mimes.end(), u"video/x-vitreo-probe"), mimes.end());
    // "MFShutdown -> 00000000", "MFStartup again", then the locals are gone.
    EXPECT_EQ(mgr.shutdown(marshaler), S_OK_HR);
    ASSERT_EQ(mgr.startup(0x00020070u), S_OK_HR);
    EXPECT_EQ(resolve_logged(r, "vitreoprobe:x", kMediaSource), want(rec, "after restart resolve vitreoprobe:x"));
    EXPECT_EQ(resolve_logged(r, "av.mp4", kMediaSource), want(rec, "after restart resolve av.mp4"));
    EXPECT_EQ(fake_refs(bsa) - 1, 0u);  // "activate refs after restart: bytestream=0 scheme=0"
    EXPECT_EQ(fake_refs(sca) - 1, 0u);
    (void)mgr.table().release(marshaler, r);
    (void)mgr.shutdown(marshaler);
}

// "== Handler registry": an HKCU ByteStreamHandlers\<ext> value is CoCreated
// as IMFByteStreamHandler and asked with "file:<name>", flags 1, a property
// store ("cfCreate(IID_IMFByteStreamHandler,outer=null) hQI(IID_IMFAttributes)
// ... hBegin(bs,file:av.vitreoprobe,1,props=set) hEnd").
TEST_P(MfHandlersTest, RegistryHandlerIsCoCreated) {
    using namespace vitreo::capsule;
    const MfGuid clsid = mf_guid(0x5B9D2E71, 0x0C84, 0x4A3F, 0xA6, 0x12, 0x7E, 0x45, 0xD9, 0x03, 0xBB, 0x6C);
    auto h = fixture_registry.open_key(HKEY_CURRENT_USER,
                                       L"SOFTWARE\\Microsoft\\Windows Media Foundation\\ByteStreamHandlers\\.vitreoprobe", true,
                                       RegView::Native64);
    ASSERT_TRUE(h.is_ok());
    ASSERT_TRUE(fixture_registry.set_value(h.value(), L"{5B9D2E71-0C84-4A3F-A612-7E45D903BB6C}", RegValue{RegType::Sz, std::wstring(L"p")})
                    .is_ok());
    fixture_registry.close_key(h.value());
    mgr.services().co_create_instance = [this, clsid](Marshaler& m, const MfGuid& c, const MfGuid& iid, GuestAddr out) -> u32 {
        note("cfCreate(" + iid_text(iid) + ",outer=null)");
        if (!(c == clsid)) return 0x80040154u;
        (void)m.write_ptr(out, make_handler(false));
        return S_OK_HR;
    };
    const Recording rec = Recording::load("mf_m5_source_probe", is64 ? 64 : 32);
    auto want_row = [&](const std::string& name) {
        for (const auto& l : rec.section("Handler registry")) {
            if (l.rfind(name + " -> ", 0) != 0) continue;
            std::string rest = l.substr(name.size() + 4);
            const usize c = rest.find(" calls=");
            std::string list = rest.substr(rest.find(": ", c) + 2);
            for (usize at; (at = list.find(" hQI({unnamed})")) != std::string::npos;) list.erase(at, 15);
            return rest.substr(0, c) + " calls: " + list;
        }
        return std::string("<missing>");
    };
    const GuestAddr r = resolver();
    EXPECT_EQ(resolve_logged(r, "av.vitreoprobe", kMediaSource), want_row("resolve av.vitreoprobe (HKCU probe handler)"));
    (void)calls();
    const GuestAddr bs = file_stream("av.mp4");
    const Resolved x = from_stream(r, bs, "x.vitreoprobe", kMediaSource);
    EXPECT_EQ(sfmt("%08x type=%s calls: ", x.hr, x.hr ? "INVALID" : type_name(x.type).c_str()) + calls(),
              want_row("byte stream url=x.vitreoprobe (HKCU probe handler)"));
    (void)mgr.table().release(marshaler, bs);
    (void)mgr.table().release(marshaler, r);
}

// "== Supported lists": VT_VECTOR | VT_LPWSTR (vt=4127); every name of the
// built-in containers the recording lists is present, the ones it does not
// list are absent; NULL is E_POINTER. Windows' network schemes and the ASF
// family are not listed by Vitreo.
TEST_P(MfHandlersTest, SupportedListsReplay) {
    const Recording rec = Recording::load("mf_m5_source_probe", is64 ? 64 : 32);
    const GuestAddr pv = alloc(24, 8);
    for (const char* fn : {"MFGetSupportedSchemes", "MFGetSupportedMimeTypes"}) {
        fill(pv, 24, 0);
        ASSERT_EQ(call_src(fn, {pv}), S_OK_HR);
        EXPECT_EQ(memory.read_u16(pv).value(), 4127u);
        const u32 n = rd32(pv + 8);
        const GuestAddr arr = static_cast<GuestAddr>(rd_ptr(pv + 8 + ptr_size()));
        std::set<std::string> got;
        for (u32 i = 0; i < n; ++i) got.insert(wtext(static_cast<GuestAddr>(rd_ptr(arr + i * ptr_size()))));
        const bool schemes = std::string(fn) == "MFGetSupportedSchemes";
        for (const auto& l : rec.section("Supported lists")) {
            const std::string pre = schemes ? "scheme " : "mime ";
            if (l.rfind(pre, 0) != 0) continue;
            const std::string name = l.substr(pre.size(), l.rfind(':') - pre.size());
            const bool listed = l.substr(l.rfind(' ') + 1) == "listed";
            const bool network = schemes && name != "file:";
            const bool asf_or_l16 = name.find("ms-") != std::string::npos || name == "audio/L16";
            EXPECT_EQ(got.count(name) != 0, listed && !network && !asf_or_l16) << name;
        }
        EXPECT_EQ(call_src(fn, {0}), E_POINTER_HR);  // "MFGetSupportedSchemes(NULL) -> 80004003"
    }
}

// "== Class factories": CLSID_MFSourceResolver is not a registered class
// ("CoCreateInstance(CLSID_MFSourceResolver, IMFSourceResolver) -> 80040154"):
// no factory is served for it.
TEST_P(MfHandlersTest, ClassFactoryRows) {
    const MfGuid clsid_resolver = mfsrc::kClsidMFSourceResolver;
    const GuestAddr po = out_ptr();
    EXPECT_EQ(mf_source_class_factory(mgr, marshaler, clsid_resolver, mfsrc::kIidIClassFactory, po), 0x80040111u);
    EXPECT_EQ(rd_ptr(po), 0u);
    EXPECT_EQ(mf_source_class_factory(mgr, marshaler, clsid_resolver, mfsrc::kIidIClassFactory, 0), E_POINTER_HR);
    // MFCreateSourceResolver(NULL) -> 80004003 ("== Resolver sync").
    EXPECT_EQ(call_src("MFCreateSourceResolver", {0}), E_POINTER_HR);
}

INSTANTIATE_TEST_SUITE_P(, MfHandlersTest, ::testing::Bool(), bits_name);

}  // namespace
