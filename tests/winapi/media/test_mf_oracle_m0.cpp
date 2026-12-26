// Recording gate: the winoracle Media Foundation behaviour recordings
// (tests/oracle_data/mf_*_probe{64,32}.expected) that the other tests replay
// host-side.
//
// The recordings are Windows' own answers, so this test cannot check their
// values; it checks that each one is complete (both bitnesses, every section
// in the agreed order), bitness-agnostic outside `bits:` lines, and holds
// behaviour only: no pointer-, handle- or dump-like content. When the
// (locally excluded) probe sources are present it also checks that no probe
// can change the oracle machine (power/shutdown APIs, persistent MFT or
// registry registration) or hang its session (unbounded waits), and that
// the run script sends no shutdown, restart or power command to the oracle.
//
// A recording never holds a TIMEOUT row (a cut-short probe or an
// unexplained hang). A sync call that Windows itself never returns is
// recorded as "BLOCKS (...)" and accepted only on the rows listed in
// blocking_rows(), each one investigated (see mf_reader_probe.c and the
// design's section 8a), so a replay cannot mistake a probe fault for the
// contract.
#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <regex>
#include <sstream>
#include <string>
#include <vector>

namespace {

struct ProbeSpec {
    const char* name;
    std::vector<const char*> sections;
};

const std::vector<ProbeSpec>& probes() {
    static const std::vector<ProbeSpec> k = {
        {"mf_core_probe",
         {"Environment", "IMFMediaBuffer", "MFCreateAlignedMemoryBuffer", "IMF2DBuffer strides",
          "IMF2DBuffer2", "MFCreateMediaBufferFromMediaType", "Image size helpers", "MFCopyImage",
          "IMFSample", "IMFTrackedSample", "IMFMediaEvent", "IMFMediaEventQueue", "IMFAsyncResult",
          "Work queues"}},
        {"mf_dxgi_probe",
         {"Environment", "D3D11 device", "IMFDXGIDeviceManager", "IMFDXGIBuffer",
          "IMFVideoSampleAllocatorEx system", "IMFVideoSampleAllocatorEx d3d11",
          "IMFVideoSampleAllocatorCallback"}},
        {"mf_video_mft_probe",
         {"Environment", "Enumeration video", "H264 identity", "H264 types", "H264 state machine",
          "H264 messages", "H264 streaming", "H264 stream change", "H264 drain flush", "H264 d3d11",
          "HEVC identity", "HEVC types", "HEVC state machine", "HEVC messages", "HEVC streaming",
          "HEVC stream change", "HEVC drain flush", "HEVC d3d11", "HEVC main10",
          "Deferred faulting calls"}},
        {"mf_audio_mft_probe",
         {"Environment", "Enumeration audio", "AAC identity", "AAC types", "AAC state machine",
          "AAC messages", "AAC streaming", "AAC drain flush", "MP3 identity", "MP3 types",
          "MP3 state machine", "MP3 messages", "MP3 streaming", "MP3 drain flush"}},
        // The reader rows' owners are M5 tests (MfM5Replay.EveryRecordedRowHasAnOwner).
        {"mf_reader_probe",
         {"Environment", "Reader creation", "Reader streams", "Reader types", "Reader sync read",
          "Reader seek flush", "Reader async", "Reader converters", "Reader custom source"}},
        {"mf_session_probe",
         {"Environment", "Session grabber", "Session controls", "Session shutdown",
          "Session renderers"}},
        // Addendum: the platform-core contracts M0 did not record.
        {"mf_platform_probe",
         {"Environment", "Work queue ids", "MFHeapAlloc", "Attribute blobs", "Buffer addenda",
          "Media type helpers audio", "Media type helpers video", "AM media types",
          "Compare and frame rate", "IMFStreamDescriptor", "IMFMediaTypeHandler",
          "IMFPresentationDescriptor", "IMFByteStream file", "IMFByteStream temp",
          "IMFByteStream on IStream", "IMFByteStream async"}},
        // Transform registration, enumeration, activation, plug-in control.
        {"mf_m2_registry_probe",
         {"Environment", "Registry schema", "Catalogue types", "Enumeration order", "Matching",
          "Enum arguments", "Local registration", "MFTUnregister and MFCreateTransformActivate",
          "Packaged HEVC", "Plugin control", "MFGetMFTMerit", "Activate stores",
          "Deferred faulting calls"}},
        // Decoder behaviour over the in-tree test media.
        {"mf_m3_decoder_probe",
         {"Environment", "Media", "Streaming", "Stream change details", "Queue depth",
          "Change on equal size", "Output subtypes", "Output buffers", "Input buffers",
          "Corrupt input", "Limits", "CodecAPI", "Companions", "D3D manager calls", "MPEG audio",
          "MPEG identity", "MPEG types", "MPEG state machine", "MPEG messages", "MPEG streaming",
          "MPEG drain flush", "AAC more", "MP3 more"}},
        // The DXGI manager, DXGI buffer and allocator rows M0 did not record.
        {"mf_m4_dxgi_probe",
         {"Environment", "D3D11 device", "Manager refs", "Manager lock and device lock", "Manager mode",
          "DXGI buffer more", "DXGI buffer P010", "DXGI buffer storage", "Allocator more", "Allocator notify ex",
          "Format maps", "D3D video"}},
    };
    return k;
}

// The only rows allowed to record a call that never returns.
const std::vector<std::string>& blocking_rows() {
    static const std::vector<std::string> k = {
        "after unsupported time format seek first video: BLOCKS (no return within 10 s)",
        "after unsupported time format seek then seek 0 first video: BLOCKS (no return within 10 s)",
        "decoded: after Flush(FIRST_VIDEO) first video: BLOCKS (no return within 10 s)",
        "decoded: after Flush(ALL_STREAMS) first video: BLOCKS (no return within 10 s)",
    };
    return k;
}

std::string oracle_path(const std::string& file) {
    return std::string(VITREO_ORACLE_PROBE_DIR) + "/" + file;
}

bool read_file(const std::string& path, std::string& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::ostringstream ss;
    ss << in.rdbuf();
    out = ss.str();
    return true;
}

// Splits on "\r\n"; the CRLF test separately proves every line ends that way.
std::vector<std::string> lines_of(const std::string& text) {
    std::vector<std::string> lines;
    std::size_t pos = 0;
    while (pos < text.size()) {
        std::size_t nl = text.find('\n', pos);
        if (nl == std::string::npos) nl = text.size();
        std::size_t end = nl;
        if (end > pos && text[end - 1] == '\r') --end;
        lines.emplace_back(text.substr(pos, end - pos));
        pos = nl + 1;
    }
    return lines;
}

struct Recording {
    std::string file;
    int bits;
    std::string text;
    bool present = false;
};

std::vector<Recording> recordings_of(const ProbeSpec& p) {
    std::vector<Recording> r;
    for (int bits : {64, 32}) {
        Recording rec;
        rec.file = std::string(p.name) + std::to_string(bits) + ".expected";
        rec.bits = bits;
        rec.present = read_file(oracle_path(rec.file), rec.text);
        r.push_back(std::move(rec));
    }
    return r;
}

bool starts_with(const std::string& s, const char* prefix) {
    return s.rfind(prefix, 0) == 0;
}

TEST(MfOracleM0, EveryProbeHasBothBitnessRecordings) {
    for (const auto& p : probes()) {
        for (const auto& rec : recordings_of(p)) {
            EXPECT_TRUE(rec.present) << rec.file << ": missing";
            if (rec.present) EXPECT_FALSE(rec.text.empty()) << rec.file << ": empty";
        }
    }
}

TEST(MfOracleM0, RecordingsUseCrlfOnly) {
    for (const auto& p : probes()) {
        for (const auto& rec : recordings_of(p)) {
            if (!rec.present) continue;
            for (std::size_t i = 0; i < rec.text.size(); ++i) {
                if (rec.text[i] == '\n') {
                    ASSERT_TRUE(i > 0 && rec.text[i - 1] == '\r') << rec.file << ": bare LF at byte " << i;
                }
            }
            ASSERT_GE(rec.text.size(), 2u) << rec.file;
            EXPECT_EQ(rec.text.substr(rec.text.size() - 2), "\r\n") << rec.file << ": no final CRLF";
        }
    }
}

TEST(MfOracleM0, RecordingStartsWithEnvironmentHeader) {
    for (const auto& p : probes()) {
        for (const auto& rec : recordings_of(p)) {
            if (!rec.present) continue;
            auto lines = lines_of(rec.text);
            ASSERT_FALSE(lines.empty()) << rec.file;
            EXPECT_EQ(lines[0], "== Environment") << rec.file;
            bool bits = false, os = false, session = false;
            std::string session_value;
            for (std::size_t i = 1; i < lines.size() && !starts_with(lines[i], "== "); ++i) {
                if (lines[i] == "bits: " + std::to_string(rec.bits)) bits = true;
                if (lines[i] == "os: 10.0.26200") os = true;
                if (starts_with(lines[i], "session: ")) {
                    session_value = lines[i].substr(9);
                    session = session_value == "ssh" || session_value == "interactive";
                }
            }
            EXPECT_TRUE(bits) << rec.file << ": no 'bits: " << rec.bits << "'";
            EXPECT_TRUE(os) << rec.file << ": no 'os: 10.0.26200'";
            EXPECT_TRUE(session) << rec.file << ": no 'session: ssh|interactive'";
            if (std::string(p.name) == "mf_session_probe") {
                EXPECT_EQ(session_value, "interactive") << rec.file;
            }
        }
    }
}

TEST(MfOracleM0, RecordingHasEverySectionInOrder) {
    for (const auto& p : probes()) {
        for (const auto& rec : recordings_of(p)) {
            if (!rec.present) continue;
            std::vector<std::string> got;
            for (const auto& l : lines_of(rec.text)) {
                if (starts_with(l, "== ")) got.push_back(l.substr(3));
            }
            std::vector<std::string> want(p.sections.begin(), p.sections.end());
            EXPECT_EQ(got, want) << rec.file;
        }
    }
}

TEST(MfOracleM0, RowsAreWellFormed) {
    const std::regex row_re("^[^>]+ -> [0-9a-f]{8}( .*)?$");
    const std::regex text_re("^[^ :][^:]*: .*$");
    // mf_m4_dxgi_probe's counts: "<what>=<n>" (one or two, decimal only),
    // and its one summary line after the format-map rows.
    const std::regex count_re("^[^=>:]+=[0-9]+( [^=>:]+=[0-9]+)?$");
    const std::regex summary_re("^[A-Za-z0-9]+ nonzero count [0-9]+\\.\\.[0-9]+ printed above$");
    for (const auto& p : probes()) {
        for (const auto& rec : recordings_of(p)) {
            if (!rec.present) continue;
            for (const auto& l : lines_of(rec.text)) {
                if (starts_with(l, "== ") || starts_with(l, "bits:")) continue;
                if (l.find(" -> ") == std::string::npos && std::regex_match(l, text_re)) continue;
                if (l.find(" -> ") == std::string::npos &&
                    (std::regex_match(l, count_re) || std::regex_match(l, summary_re)))
                    continue;
                EXPECT_TRUE(std::regex_match(l, row_re)) << rec.file << ": malformed row '" << l << "'";
            }
        }
    }
}

TEST(MfOracleM0, RecordingHasNoPointerLikeToken) {
    const std::regex hex_ptr("0x[0-9a-fA-F]{9,}");
    const std::regex bare_hex16("(^|[^0-9a-fA-F])[0-9a-f]{16,}([^0-9a-fA-F]|$)");
    const std::regex decimal("(^|[^0-9A-Za-z_.])([0-9]{13,})([^0-9]|$)");
    const unsigned long long limit = 1ull << 40;
    for (const auto& p : probes()) {
        for (const auto& rec : recordings_of(p)) {
            if (!rec.present) continue;
            for (const auto& l : lines_of(rec.text)) {
                EXPECT_FALSE(std::regex_search(l, hex_ptr)) << rec.file << ": '" << l << "'";
                EXPECT_FALSE(std::regex_search(l, bare_hex16)) << rec.file << ": '" << l << "'";
                std::size_t arrow = l.find(" -> ");
                bool hns = arrow != std::string::npos && arrow >= 5 && l.compare(arrow - 5, 5, "(hns)") == 0;
                if (hns) continue;
                for (std::sregex_iterator it(l.begin(), l.end(), decimal), end; it != end; ++it) {
                    const std::string digits = (*it)[2].str();
                    bool big = digits.size() > 20 || std::stoull(digits) > limit;
                    EXPECT_FALSE(big) << rec.file << ": decimal above 2^40 in '" << l << "'";
                }
            }
        }
    }
}

TEST(MfOracleM0, RecordingHasNoTimeoutAndOnlyListedBlockingRows) {
    for (const auto& p : probes()) {
        for (const auto& rec : recordings_of(p)) {
            if (!rec.present) continue;
            for (const auto& l : lines_of(rec.text)) {
                EXPECT_EQ(l.find("TIMEOUT"), std::string::npos) << rec.file << ": '" << l << "'";
                if (l.find("BLOCKS") == std::string::npos) continue;
                bool listed = std::string(p.name) == "mf_reader_probe";
                if (listed) {
                    listed = false;
                    for (const auto& b : blocking_rows()) listed = listed || l == b;
                }
                EXPECT_TRUE(listed) << rec.file << ": unlisted blocking row '" << l << "'";
            }
        }
    }
}

// An 8-hex-digit token must be a status code, never a 32-bit pointer or
// handle: allowed are 0 and values below 0x10000 (S_FALSE-style), and values
// with the top bit set (failure HRESULTs, NTSTATUS exception codes); anything
// in the 32-bit user address range 0x00010000-0x7fffffff is refused. A
// 10-digit decimal is refused outright (an untouched 0xCCCCCCCC sentinel
// prints as "unchanged", never as its value). On " -> " rows the leading
// 8-digit HRESULT after the arrow is a status by construction and is skipped,
// but the free-form text after it is checked like any other row. GUIDs
// (braced, 8-4-4-4-12) are names, not values.
std::string pointer_check_text(const std::string& line) {
    const auto arrow = line.find(" -> ");
    if (arrow == std::string::npos) return line;
    std::string out = line.substr(0, arrow) + " ";
    std::string rest = line.substr(arrow + 4);
    // Every " -> XXXXXXXX" in the row (some rows carry two results) is an
    // HRESULT; drop it and keep the values that follow.
    static const std::regex hresult(" -> [0-9a-f]{8}(?=[^0-9A-Za-z_]|$)");
    if (rest.size() >= 8 && std::regex_match(rest.substr(0, 8), std::regex("[0-9a-f]{8}"))) rest = rest.substr(8);
    out += std::regex_replace(rest, hresult, " ->");
    return out;
}
// The first pointer-like token in a recorded row, or "" when it has none.
// A hex token (0x prefix, a hex letter, or eight digits with a leading 0, the
// %08x / %p shape) of eight digits is a pointer when it falls in the 32-bit
// user range 0x00010000-0x7fffffff. A decimal token (digits only, no leading
// 0) is a number; one of ten or more digits is a pointer in that same range,
// and the decimal 0xCCCCCCCC sentinel (3435973836 / -858993460) is refused
// wherever it appears: the probes print an untouched out-parameter as
// "unchanged".
std::string pointer_like_token(const std::string& line) {
    static const std::regex guid("\\{[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}\\}");
    static const std::regex token("(^|[^0-9A-Za-z_.])(-?)(0x)?([0-9a-fA-F]+)(?=[^0-9A-Za-z_]|$)");
    static const std::regex letter("[a-fA-F]");
    if (starts_with(line, "== ")) return "";
    const std::string body = std::regex_replace(pointer_check_text(line), guid, "{guid}");
    for (std::sregex_iterator it(body.begin(), body.end(), token), end; it != end; ++it) {
        const std::string t = (*it)[4].str();
        const bool hex = (*it)[3].matched || std::regex_search(t, letter) || (t.size() == 8 && t[0] == '0');
        unsigned long long v = 0;
        if (hex) {
            if (t.size() != 8) continue;
            v = std::stoull(t, nullptr, 16);
        } else {
            if (t.size() > 19) return t;
            v = std::stoull(t, nullptr, 10);
            if (v == 3435973836ull || ((*it)[2].matched && (*it)[2].length() && v == 858993460ull)) return (*it)[2].str() + t;
            if (t.size() < 10) continue;
        }
        if (v >= 0x10000ull && v < 0x80000000ull) return t;
    }
    return "";
}

TEST(MfOracleM0, PointerGateChecksValuesAfterTheHresult) {
    // The leading HRESULT is a status; the values after it are not exempt.
    EXPECT_EQ(pointer_like_token("MFGetWorkQueueMMCSSClass(allocated, NULL) length -> 80004003 3435973836"), "3435973836");
    EXPECT_EQ(pointer_like_token("GetBuffer -> 00000000 ptr=0x01a2b3c4"), "01a2b3c4");
    EXPECT_EQ(pointer_like_token("handle -> 00000000 7ffe0000"), "7ffe0000");
    EXPECT_EQ(pointer_like_token("rate fwd: slowest -> 00000000 0.000 fastest -> 00000000 3.000"), "");
    EXPECT_EQ(pointer_like_token("MFGetWorkQueueMMCSSClass(allocated, NULL) length -> 80004003 unchanged"), "");
    EXPECT_EQ(pointer_like_token("Lock -> c00d36b4"), "");
    EXPECT_EQ(pointer_like_token("event X -> 00000000 hr=c00d36fc"), "");
    EXPECT_EQ(pointer_like_token("type {6e9e3ffa-1c0f-4b1a-a5b4-0102030405ab} 0x12345678"), "12345678");
    EXPECT_EQ(pointer_like_token("no arrow 01000000"), "01000000");
    EXPECT_EQ(pointer_like_token("x -> 00000000 -858993460"), "-858993460");
    EXPECT_EQ(pointer_like_token("x -> 00000000 1129727304"), "1129727304");
    // Ordinary numbers: timestamps, a u32 of all ones, an HRESULT as a value.
    EXPECT_EQ(pointer_like_token("out 31 -> 00000000 status=0 time=10333323 dur=333333"), "");
    EXPECT_EQ(pointer_like_token("GetSampleFlags after 0xFFFFFFFF -> 00000000 4294967295"), "");
    EXPECT_EQ(pointer_like_token("x -> 00000000 status=80004004 hr=c00d36b5"), "");
    EXPECT_EQ(pointer_like_token("x -> 00000000 u32=fourcc:HEVC"), "");
}

TEST(MfOracleM0, TextRowsHaveNo32BitPointerLikeToken) {
    for (const auto& p : probes()) {
        for (const auto& rec : recordings_of(p)) {
            if (!rec.present) continue;
            for (const auto& l : lines_of(rec.text)) {
                EXPECT_EQ(pointer_like_token(l), "") << rec.file << ": pointer-like token in '" << l << "'";
            }
        }
    }
}

TEST(MfOracleM0, RecordingHasNoDumpLine) {
    for (const auto& p : probes()) {
        for (const auto& rec : recordings_of(p)) {
            if (!rec.present) continue;
            for (const auto& l : lines_of(rec.text)) {
                EXPECT_LE(l.size(), 240u) << rec.file << ": '" << l.substr(0, 80) << "...'";
            }
        }
    }
}

TEST(MfOracleM0, BitnessRecordingsAgreeOutsideBitsLines) {
    for (const auto& p : probes()) {
        auto recs = recordings_of(p);
        if (!recs[0].present || !recs[1].present) continue;
        std::vector<std::string> a, b;
        for (const auto& l : lines_of(recs[0].text)) if (!starts_with(l, "bits:")) a.push_back(l);
        for (const auto& l : lines_of(recs[1].text)) if (!starts_with(l, "bits:")) b.push_back(l);
        ASSERT_EQ(a.size(), b.size()) << p.name << ": 64/32 line counts differ";
        for (std::size_t i = 0; i < a.size(); ++i) {
            EXPECT_EQ(a[i], b[i]) << p.name << ": line " << i << " differs between bitnesses";
        }
    }
}

std::vector<std::filesystem::path> probe_sources() {
    std::vector<std::filesystem::path> out;
    const std::filesystem::path dir = std::filesystem::path(VITREO_SOURCE_DIR) / "tools" / "oracle_probe";
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) return out;
    for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
        const std::string n = e.path().filename().string();
        bool probe = starts_with(n, "mf_") && n.size() > 8 && n.compare(n.size() - 8, 8, "_probe.c") == 0;
        bool m0_probe = probe && n != "mf_startup_probe.c";
        if (m0_probe || n == "mf_probe_common.h") out.push_back(e.path());
    }
    return out;
}

// Removes C and C++ comments (outside string and character literals), so a
// comment that names a forbidden API to say the probe never calls it does
// not fail the audit; code and string literals are still checked.
std::string strip_c_comments(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    std::size_t i = 0;
    while (i < in.size()) {
        char c = in[i];
        if (c == '"' || c == '\'') {
            const char q = c;
            out += in[i++];
            while (i < in.size() && in[i] != q && in[i] != '\n') {
                if (in[i] == '\\' && i + 1 < in.size()) out += in[i++];
                out += in[i++];
            }
            if (i < in.size()) out += in[i++];
        } else if (c == '/' && i + 1 < in.size() && in[i + 1] == '/') {
            while (i < in.size() && in[i] != '\n') ++i;
        } else if (c == '/' && i + 1 < in.size() && in[i + 1] == '*') {
            std::size_t e = in.find("*/", i + 2);
            i = e == std::string::npos ? in.size() : e + 2;
            out += ' ';
        } else {
            out += in[i++];
        }
    }
    return out;
}

void erase_all(std::string& s, const std::string& what) {
    for (std::size_t p = s.find(what); p != std::string::npos; p = s.find(what, p)) s.erase(p, what.size());
}

TEST(MfOracleM0, M5HkcuProbeRegistrationWasRemoved) {
    for (const char* name : {"mf_m5_source_probe64.expected", "mf_m5_source_probe32.expected"}) {
        std::string text;
        ASSERT_TRUE(read_file(std::string(VITREO_ORACLE_PROBE_DIR) + "/" + name, text)) << name;
        EXPECT_NE(text.find("HKCU probe registration: created"), std::string::npos) << name;
        EXPECT_NE(text.find("HKCU probe registration removed: yes"), std::string::npos) << name;
    }
}

TEST(MfOracleM0, ProbeSourcesCallNoForbiddenApi) {
    auto files = probe_sources();
    if (files.empty()) GTEST_SKIP() << "tools/oracle_probe absent (locally excluded); recordings checked only";
    const char* forbidden[] = {
        "InitiateSystemShutdown", "InitiateShutdown", "AbortSystemShutdown", "NtShutdownSystem",
        "ZwShutdownSystem", "ExitWindowsEx", "SetSuspendState", "SetSystemPowerState",
        "NtSetSystemPowerState", "NtInitiatePowerAction", "LockWorkStation",
        "ExitWindows(", "MFTRegister(", "MFTUnregister(", "RegSetValue", "RegSetKeyValue",
        "RegCreateKey", "RegDeleteKey", "RegDeleteValue", "RegDeleteTree", "RegRenameKey",
        "RegCopyTree", "RegLoadKey", "RegRestoreKey", "RegReplaceKey", "RegSaveKey",
        "SHSetValue", "SHDeleteKey", "SHDeleteValue", "SHRegSetValue", "NtSetValueKey",
        "ZwSetValueKey", "NtCreateKey", "ZwCreateKey", "NtDeleteKey", "ZwDeleteKey",
        "DllRegisterServer", "DllUnregisterServer",
    };
    for (const auto& f : files) {
        std::string raw;
        ASSERT_TRUE(read_file(f.string(), raw)) << f;
        std::string text = strip_c_comments(raw);
        if (f.filename() == "mf_m2_registry_probe.c") {
            // The one reviewed MFTUnregister call: a probe-made CLSID, issued only after a
            // read-only scan finds no Transforms key and no Categories subkey for it, so
            // it deletes nothing (row "MFTUnregister(probe-a never registered)").
            erase_all(text, "MFTUnregister(PROBE_A)");
            erase_all(text, "\"MFTUnregister(probe-a never registered)\"");
        }
        if (f.filename() == "mf_m5_source_probe.c") {
            // The reviewed HKCU registration of "== Handler registry": one
            // .vitreoprobe subkey (and the ByteStreamHandlers parent only when
            // the probe created it) removed before the section ends, which the
            // recorded row "HKCU probe registration removed: yes" proves
            // (MfOracleM0.M5HkcuProbeRegistrationWasRemoved).
            erase_all(text, "RegCreateKeyExW(HKEY_CURRENT_USER, k_probe_parent, 0, NULL, 0, KEY_ALL_ACCESS, NULL, &parent, &disp)");
            erase_all(text, "RegCreateKeyExW(parent, L\".vitreoprobe\", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, &disp)");
            erase_all(text, "RegSetValueExW(k, clsid, 0, REG_SZ, (const BYTE*)desc, sizeof desc)");
            erase_all(text, "RegDeleteKeyW(parent, L\".vitreoprobe\")");
            erase_all(text, "RegDeleteKeyW(HKEY_CURRENT_USER, k_probe_parent)");
        }
        if (f.filename() == "mf_m7_probe.c") {
            // "== M7 inproc servers" records whether each server DLL exports
            // DllRegisterServer (GetProcAddress only; the export is never called).
            erase_all(text, "GetProcAddress(m, \"DllRegisterServer\")");
            erase_all(text, "DllRegisterServer=%d");
        }
        for (const char* api : forbidden) {
            EXPECT_EQ(text.find(api), std::string::npos) << f.filename() << " names " << api;
        }
    }
}

TEST(MfOracleM0, RunScriptSendsNoShutdownRestartOrPowerCommand) {
    const std::filesystem::path script =
        std::filesystem::path(VITREO_SOURCE_DIR) / "tools" / "oracle_probe" / "run_mf_m0_probes.sh";
    std::string text;
    if (!read_file(script.string(), text)) GTEST_SKIP() << "run_mf_m0_probes.sh absent (locally excluded)";
    const std::regex forbidden(
        "(\\bshutdown(\\.exe)?\\s+[/-])|Restart-Computer|Stop-Computer|\\bpowercfg\\b|powrprof|"
        "SetSuspendState|\\blogoff\\b|\\btsdiscon\\b|Suspend-Computer|\\bwinrs\\b.*\\bshutdown\\b|"
        "Win32Shutdown|Win32_OperatingSystem|bcdedit|\\breg(\\.exe)?\\s+(add|delete|import|load|restore|copy)\\b",
        std::regex::icase);
    std::istringstream in(text);
    std::string line;
    int n = 0;
    while (std::getline(in, line)) {
        ++n;
        EXPECT_FALSE(std::regex_search(line, forbidden)) << "run_mf_m0_probes.sh:" << n << ": '" << line << "'";
    }
}

TEST(MfOracleM0, ProbeSourcesHaveNoUnboundedWait) {
    auto files = probe_sources();
    if (files.empty()) GTEST_SKIP() << "tools/oracle_probe absent (locally excluded); recordings checked only";
    const char* forbidden[] = {"INFINITE", "while (1)", "while(1)", "for (;;)", "for(;;)"};
    for (const auto& f : files) {
        std::string text;
        ASSERT_TRUE(read_file(f.string(), text)) << f;
        for (const char* w : forbidden) {
            EXPECT_EQ(text.find(w), std::string::npos) << f.filename() << " contains " << w;
        }
    }
}

}  // namespace
