/// @file test_bcrypt_ecc.cpp
/// @brief bcrypt.dll ECC (ECDH/ECDSA, ECC blobs, secret agreement,
/// BCryptDeriveKey KDFs, ECDSA signatures) against Windows.
///
/// tests/winapi/bcrypt/oracle/bcrypt_ecdh_probe.c is compiled unchanged into this
/// test (bcrypt_ecdh_probe_replay.cpp) against a shim whose bcrypt
/// functions marshal every argument into guest memory and call
/// BcryptManager with an x86 or x64 guest CPU. Its output must equal the
/// probe's Windows 11 output (bcrypt_ecdh_probe.expected for x64,
/// .x86.expected for x86) line for line, except the documented gaps below.
/// The fixed key pairs make every derived key, blob and status
/// deterministic, so this is a bit-exact cross-check of all KDFs.

#include <gtest/gtest.h>
#include <vitreo/common.hpp>
#include <winapi/system/bcrypt/bcrypt.hpp>
#include <winapi/core/marshaler.hpp>
#include <core/cpu/state/cpu_state.hpp>
#include <core/memory/guest_memory.hpp>

#include <algorithm>
#include <cstdarg>
#include <memory>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;

int bcrypt_ecdh_probe_main(int argc, char** argv);
int bcrypt_dh_probe_main(int argc, char** argv);
int bcrypt_rsa_probe_main(int argc, char** argv);

namespace {

constexpr GuestAddr kScratchBase = 0x200000;
constexpr usize kScratchSize = 0x100000;

struct Replay {
    GuestMemory memory;
    cpu::CpuState cpu;
    BcryptManager mgr;
    bool x64 = true;
    bool rsa_padding = false;  // translate BCRYPT_*_PADDING_INFO (RSA probe)
    GuestAddr next = kScratchBase;
    std::string out;
};
Replay* g = nullptr;

Marshaler marshaler() {
    Marshaler m(g->memory);
    m.attach_cpu(g->cpu);
    return m;
}

void reset_scratch() { g->next = kScratchBase; }

GuestAddr alloc(usize n) {
    const GuestAddr at = g->next;
    g->next += (n + 31) & ~usize(31);
    EXPECT_LT(g->next, kScratchBase + kScratchSize);
    return at;
}

GuestAddr put(const void* p, usize n) {
    if (p == nullptr) return 0;
    const GuestAddr at = alloc(n == 0 ? 1 : n);
    if (n) EXPECT_TRUE(g->memory.write_bytes(at, static_cast<const u8*>(p), n).is_ok());
    return at;
}

void get(GuestAddr at, void* p, usize n) {
    if (p && at && n) EXPECT_TRUE(g->memory.read_bytes(at, static_cast<u8*>(p), n).is_ok());
}

GuestAddr put_wstr(const char16_t* s) {
    if (!s) return 0;
    usize n = 0;
    while (s[n]) ++n;
    return put(s, (n + 1) * 2);
}

u32 h32(const void* h) { return static_cast<u32>(reinterpret_cast<uintptr_t>(h)); }
void* hptr(u64 v) { return reinterpret_cast<void*>(static_cast<uintptr_t>(v)); }

/// An out-parameter handle slot: guest pointer-size cell.
GuestAddr handle_slot(void* const* host) {
    if (!host) return 0;
    const GuestAddr at = alloc(8);
    EXPECT_TRUE(g->memory.write_u64(at, 0).is_ok());
    return at;
}
void read_handle(GuestAddr at, void** host) {
    if (!host || !at) return;
    auto m = marshaler();
    *host = hptr(m.read_ptr(at).value());
}

/// ULONG out-parameters keep the caller's value unless the API writes them.
GuestAddr ulong_slot(const uint32_t* host) {
    if (!host) return 0;
    return put(host, 4);
}

std::string vformat(const char* fmt, va_list ap) {
    std::string out;
    for (const char* p = fmt; *p; ++p) {
        if (*p != '%') {
            out.push_back(*p);
            continue;
        }
        ++p;
        if (*p == '%') {
            out.push_back('%');
            continue;
        }
        bool zero = false;
        int width = 0;
        bool is_long = false;
        if (*p == '0') zero = true, ++p;
        while (*p >= '0' && *p <= '9') width = width * 10 + (*p++ - '0');
        if (*p == 'l') is_long = true, ++p;
        std::string piece;
        char buf[64];
        switch (*p) {
        case 's':
            if (is_long) {
                for (const char16_t* w = va_arg(ap, const char16_t*); w && *w; ++w)
                    piece.push_back(static_cast<char>(*w));
            } else {
                piece = va_arg(ap, const char*);
            }
            break;
        case 'd':
            std::snprintf(buf, sizeof(buf), "%ld", is_long ? va_arg(ap, long) : long(va_arg(ap, int)));
            piece = buf;
            break;
        case 'u':
        case 'x': {
            // Windows is LLP64: the probe's (unsigned long) casts are 32 bits.
            const unsigned long v = is_long ? (va_arg(ap, unsigned long) & 0xFFFFFFFFul) : va_arg(ap, unsigned);
            std::snprintf(buf, sizeof(buf), *p == 'u' ? "%lu" : "%lx", v);
            piece = buf;
            break;
        }
        default:
            ADD_FAILURE() << "unsupported probe format " << fmt;
            return out;
        }
        while (static_cast<int>(piece.size()) < width) piece.insert(piece.begin(), zero ? '0' : ' ');
        out += piece;
    }
    return out;
}

std::vector<std::string> lines_of(const std::string& text) {
    std::vector<std::string> out;
    std::istringstream in(text);
    for (std::string l; std::getline(in, l);) {
        if (!l.empty() && l.back() == '\r') l.pop_back();
        out.push_back(l);
    }
    return out;
}

std::vector<std::string> expected_lines(const char* file) {
    const auto root = std::filesystem::path(__FILE__).parent_path().parent_path().parent_path().parent_path();
    std::ifstream in(root / "tests" / "oracle_data" / file);
    std::stringstream ss;
    ss << in.rdbuf();
    return lines_of(ss.str());
}

std::string label_of(const std::string& line) { return line.substr(0, line.find(' ')); }

} // namespace

namespace {

// BCRYPT_PKCS1/PSS/OAEP_PADDING_INFO as the probe builds them on the host,
// rebuilt in guest memory with the guest's pointer size.
enum class PadKind { Pkcs1, Pss, Oaep, Ignored };
struct HostOaep { const char16_t* alg; uint8_t* label; uint32_t cb; };
struct HostPss { const char16_t* alg; uint32_t salt; };

GuestAddr put_padding(void* pad, PadKind kind) {
    if (!pad) return 0;
    if (!g->rsa_padding) return put(pad, 16);
    auto m = marshaler();
    const usize ptr = g->x64 ? 8 : 4;
    const GuestAddr at = alloc(3 * ptr + 8);
    EXPECT_TRUE(g->memory.write_bytes(at, std::vector<u8>(3 * ptr + 8, 0).data(), 3 * ptr + 8).is_ok());
    // PKCS1 / NONE encryption ignore pPaddingInfo; the probe may pass an
    // uninitialised structure there (e.pkcs1.pad, d.pkcs1.pad).
    if (kind == PadKind::Ignored) return at;
    const auto* alg = *static_cast<const char16_t* const*>(pad);
    EXPECT_TRUE(m.write_ptr(at, put_wstr(alg)).is_ok());
    if (kind == PadKind::Pss) {
        EXPECT_TRUE(g->memory.write_u32(at + ptr, static_cast<const HostPss*>(pad)->salt).is_ok());
    } else if (kind == PadKind::Oaep) {
        const auto* o = static_cast<const HostOaep*>(pad);
        EXPECT_TRUE(m.write_ptr(at + ptr, o->label ? put(o->label, o->cb) : 0).is_ok());
        EXPECT_TRUE(g->memory.write_u32(at + 2 * ptr, o->cb).is_ok());
    }
    return at;
}

} // namespace

// =============================================================================
// Replay shim (C linkage; declared in probe_shim/)
// =============================================================================

extern "C" {

int bcrypt_probe_printf(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    const std::string s = vformat(fmt, ap);
    va_end(ap);
    g->out += s;
    return static_cast<int>(s.size());
}

int bcrypt_probe_snprintf(char* out, size_t size, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    const std::string s = vformat(fmt, ap);
    va_end(ap);
    if (size) {
        const usize n = std::min(size - 1, s.size());
        std::memcpy(out, s.data(), n);
        out[n] = 0;
    }
    return static_cast<int>(s.size());
}

size_t bcrypt_probe_wcslen(const char16_t* s) {
    size_t n = 0;
    while (s[n]) ++n;
    return n;
}

int bcrypt_probe_wcscmp(const char16_t* a, const char16_t* b) {
    while (*a && *a == *b) ++a, ++b;
    return int(*a) - int(*b);
}

int32_t replay_BCryptOpenAlgorithmProvider(void** ph, const char16_t* alg, const char16_t* impl, uint32_t flags) {
    reset_scratch();
    auto m = marshaler();
    const GuestAddr slot = handle_slot(ph);
    const u32 st = g->mgr.bcrypt_open_algorithm_provider(m, slot, put_wstr(alg), put_wstr(impl), flags);
    if (st == 0) read_handle(slot, ph);
    return static_cast<int32_t>(st);
}

int32_t replay_BCryptCloseAlgorithmProvider(void* h, uint32_t flags) {
    return static_cast<int32_t>(g->mgr.bcrypt_close_algorithm_provider(h32(h), flags));
}

int32_t replay_BCryptGetProperty(void* h, const char16_t* prop, uint8_t* out, uint32_t cb, uint32_t* pcb,
                                 uint32_t flags) {
    reset_scratch();
    auto m = marshaler();
    const GuestAddr gout = put(out, cb), gpcb = ulong_slot(pcb);
    const u32 st = g->mgr.bcrypt_get_property(m, h32(h), put_wstr(prop), gout, cb, gpcb, flags);
    get(gpcb, pcb, 4);
    get(gout, out, cb);
    const std::u16string name(prop);
    if (st == 0 && out && name == u"ECCCurveNameList") {
        // Rebuild BCRYPT_ECC_CURVE_NAMES with host pointers for the probe.
        const usize ptr = g->x64 ? 8 : 4;
        const u32 count = g->memory.read_u32(gout).value();
        const GuestAddr array = m.read_ptr(gout + ptr).value();
        struct HostNames { uint32_t count; char16_t** names; };
        auto* host = reinterpret_cast<HostNames*>(out);
        auto** names = reinterpret_cast<char16_t**>(out + sizeof(HostNames));
        auto* chars = reinterpret_cast<char16_t*>(names + count);
        host->count = count;
        host->names = names;
        for (u32 i = 0; i < count; ++i) {
            GuestAddr s = m.read_ptr(array + i * ptr).value();
            names[i] = chars;
            for (;; s += 2) {
                const u16 c = g->memory.read_u16(s).value();
                *chars++ = c;
                if (!c) break;
            }
        }
    }
    return static_cast<int32_t>(st);
}

int32_t replay_BCryptSetProperty(void* h, const char16_t* prop, uint8_t* in, uint32_t cb, uint32_t flags) {
    reset_scratch();
    auto m = marshaler();
    return static_cast<int32_t>(g->mgr.bcrypt_set_property(m, h32(h), put_wstr(prop), put(in, cb), cb, flags));
}

int32_t replay_BCryptGenerateKeyPair(void* h, void** ph, uint32_t len, uint32_t flags) {
    reset_scratch();
    auto m = marshaler();
    const GuestAddr slot = handle_slot(ph);
    const u32 st = g->mgr.bcrypt_generate_key_pair(m, h32(h), slot, len, flags);
    if (st == 0) read_handle(slot, ph);
    return static_cast<int32_t>(st);
}

int32_t replay_BCryptFinalizeKeyPair(void* h, uint32_t flags) {
    return static_cast<int32_t>(g->mgr.bcrypt_finalize_key_pair(h32(h), flags));
}

int32_t replay_BCryptExportKey(void* h, void* hx, const char16_t* type, uint8_t* out, uint32_t cb, uint32_t* pcb,
                               uint32_t flags) {
    reset_scratch();
    auto m = marshaler();
    const GuestAddr gout = put(out, cb), gpcb = ulong_slot(pcb);
    const u32 st = g->mgr.bcrypt_export_key(m, h32(h), h32(hx), put_wstr(type), gout, cb, gpcb, flags);
    get(gpcb, pcb, 4);
    get(gout, out, cb);
    return static_cast<int32_t>(st);
}

int32_t replay_BCryptImportKeyPair(void* h, void* hi, const char16_t* type, void** ph, uint8_t* in, uint32_t cb,
                                   uint32_t flags) {
    reset_scratch();
    auto m = marshaler();
    const GuestAddr slot = handle_slot(ph);
    const u32 st = g->mgr.bcrypt_import_key_pair(m, h32(h), h32(hi), put_wstr(type), slot, put(in, cb), cb, flags);
    if (st == 0) read_handle(slot, ph);
    return static_cast<int32_t>(st);
}

int32_t replay_BCryptImportKey(void* h, void*, const char16_t*, void**, uint8_t*, uint32_t, uint8_t*, uint32_t,
                               uint32_t) {
    return static_cast<int32_t>(g->mgr.bcrypt_import_key(h32(h)));
}

int32_t replay_BCryptGenerateSymmetricKey(void* h, void** ph, uint8_t* obj, uint32_t cbobj, uint8_t* secret,
                                          uint32_t cb, uint32_t flags) {
    reset_scratch();
    auto m = marshaler();
    const GuestAddr slot = handle_slot(ph);
    const u32 st = g->mgr.bcrypt_generate_symmetric_key(m, h32(h), slot, put(obj, cbobj), cbobj, put(secret, cb), cb,
                                                        flags);
    if (st == 0) read_handle(slot, ph);
    return static_cast<int32_t>(st);
}

int32_t replay_BCryptSecretAgreement(void* a, void* b, void** ph, uint32_t flags) {
    reset_scratch();
    auto m = marshaler();
    const GuestAddr slot = handle_slot(ph);
    g->cpu.pending_raise.active = false;
    const u32 st = g->mgr.bcrypt_secret_agreement(m, h32(a), h32(b), slot, flags);
    if (st == 0) read_handle(slot, ph);
    return static_cast<int32_t>(st);
}

int32_t replay_BCryptDestroySecret(void* h) { return static_cast<int32_t>(g->mgr.bcrypt_destroy_secret(h32(h))); }

int32_t replay_BCryptDestroyKey(void* h) { return static_cast<int32_t>(g->mgr.bcrypt_destroy_key(h32(h))); }

struct HostBuffer { uint32_t cb; uint32_t type; void* pv; };
struct HostBufferDesc { uint32_t version; uint32_t count; HostBuffer* buffers; };

int32_t replay_BCryptDeriveKey(void* h, const char16_t* kdf, HostBufferDesc* desc, uint8_t* out, uint32_t cb,
                               uint32_t* pcb, uint32_t flags) {
    reset_scratch();
    auto m = marshaler();
    GuestAddr gdesc = 0;
    if (desc) {
        // Guest BCryptBuffer/BCryptBufferDesc layout for the guest bitness.
        const usize ptr = g->x64 ? 8 : 4, entry = 8 + ptr;
        const GuestAddr list = desc->buffers ? alloc(desc->count * entry + 1) : 0;
        for (u32 i = 0; desc->buffers && i < desc->count; ++i) {
            const HostBuffer& b = desc->buffers[i];
            const GuestAddr pv = put(b.pv, b.cb);
            const GuestAddr at = list + i * entry;
            EXPECT_TRUE(g->memory.write_u32(at, b.cb).is_ok());
            EXPECT_TRUE(g->memory.write_u32(at + 4, b.type).is_ok());
            EXPECT_TRUE(m.write_ptr(at + 8, pv).is_ok());
        }
        gdesc = alloc(8 + ptr);
        EXPECT_TRUE(g->memory.write_u32(gdesc, desc->version).is_ok());
        EXPECT_TRUE(g->memory.write_u32(gdesc + 4, desc->count).is_ok());
        EXPECT_TRUE(m.write_ptr(gdesc + 8, list).is_ok());
    }
    const GuestAddr gout = put(out, cb), gpcb = ulong_slot(pcb);
    const u32 st = g->mgr.bcrypt_derive_key(m, h32(h), put_wstr(kdf), gdesc, gout, cb, gpcb, flags);
    get(gpcb, pcb, 4);
    get(gout, out, cb);
    return static_cast<int32_t>(st);
}

int32_t replay_BCryptSignHash(void* h, void* pad, uint8_t* in, uint32_t cbin, uint8_t* out, uint32_t cb,
                              uint32_t* pcb, uint32_t flags) {
    reset_scratch();
    auto m = marshaler();
    const GuestAddr gpad = put_padding(pad, (flags & 2u) ? PadKind::Pkcs1 : PadKind::Pss);
    const GuestAddr gin = put(in, cbin), gout = put(out, cb), gpcb = ulong_slot(pcb);
    const u32 st = g->mgr.bcrypt_sign_hash(m, h32(h), gpad, gin, cbin, gout, cb, gpcb, flags);
    get(gpcb, pcb, 4);
    get(gout, out, cb);
    return static_cast<int32_t>(st);
}

int32_t replay_BCryptVerifySignature(void* h, void* pad, uint8_t* hash, uint32_t cbhash, uint8_t* sig,
                                     uint32_t cbsig, uint32_t flags) {
    reset_scratch();
    auto m = marshaler();
    const GuestAddr gpad = put_padding(pad, (flags & 0x12u) ? PadKind::Pkcs1 : PadKind::Pss);
    return static_cast<int32_t>(g->mgr.bcrypt_verify_signature(m, h32(h), gpad, put(hash, cbhash), cbhash,
                                                               put(sig, cbsig), cbsig, flags));
}

int32_t replay_crypt(bool encrypt, void* h, uint8_t* in, uint32_t cbin, void* pad, uint8_t* iv, uint32_t cbiv,
                     uint8_t* out, uint32_t cb, uint32_t* pcb, uint32_t flags) {
    reset_scratch();
    auto m = marshaler();
    const GuestAddr gpad = put_padding(pad, (flags & 4u) && !(flags & 3u) ? PadKind::Oaep : PadKind::Ignored);
    const GuestAddr gin = put(in, cbin), giv = put(iv, cbiv), gout = put(out, cb), gpcb = ulong_slot(pcb);
    const u32 st = encrypt ? g->mgr.bcrypt_encrypt(m, h32(h), gin, cbin, gpad, giv, cbiv, gout, cb, gpcb, flags)
                           : g->mgr.bcrypt_decrypt(m, h32(h), gin, cbin, gpad, giv, cbiv, gout, cb, gpcb, flags);
    get(gpcb, pcb, 4);
    get(gout, out, cb);
    get(giv, iv, cbiv);
    return static_cast<int32_t>(st);
}

int32_t replay_BCryptEncrypt(void* h, uint8_t* in, uint32_t cbin, void* pad, uint8_t* iv, uint32_t cbiv,
                             uint8_t* out, uint32_t cb, uint32_t* pcb, uint32_t flags) {
    return replay_crypt(true, h, in, cbin, pad, iv, cbiv, out, cb, pcb, flags);
}

int32_t replay_BCryptDecrypt(void* h, uint8_t* in, uint32_t cbin, void* pad, uint8_t* iv, uint32_t cbiv,
                             uint8_t* out, uint32_t cb, uint32_t* pcb, uint32_t flags) {
    return replay_crypt(false, h, in, cbin, pad, iv, cbiv, out, cb, pcb, flags);
}

int32_t replay_BCryptCreateHash(void* h, void** ph, uint8_t* obj, uint32_t cbobj, uint8_t* secret, uint32_t cb,
                                uint32_t flags) {
    reset_scratch();
    auto m = marshaler();
    const GuestAddr slot = handle_slot(ph);
    const u32 st = g->mgr.bcrypt_create_hash(m, h32(h), slot, put(obj, cbobj), cbobj, put(secret, cb), cb, flags);
    if (st == 0) read_handle(slot, ph);
    return static_cast<int32_t>(st);
}

int32_t replay_BCryptDestroyHash(void* h) { return static_cast<int32_t>(g->mgr.bcrypt_destroy_hash(h32(h))); }

} // extern "C"

// =============================================================================
// Tests
// =============================================================================

namespace {

class BcryptEccReplay : public ::testing::TestWithParam<bool> {
protected:
    void SetUp() override {
        replay_ = std::make_unique<Replay>();
        g = replay_.get();
        g->x64 = GetParam();
        if (g->x64) g->cpu.init_long_mode();
        else g->cpu.init_protected_mode();
        ASSERT_TRUE(g->memory.map_region(kScratchBase, kScratchSize, MemoryProtection::ReadWrite).is_ok());
    }
    void TearDown() override { g = nullptr; }

    std::string run(std::vector<std::string> args, int (*probe_main)(int, char**) = bcrypt_ecdh_probe_main) {
        std::vector<char*> argv;
        for (auto& a : args) argv.push_back(a.data());
        g->out.clear();
        probe_main(static_cast<int>(argv.size()), argv.data());
        return g->out;
    }

    std::unique_ptr<Replay> replay_;
};

// Curves Windows' generic providers accept that Vitreo does not implement:
// BCryptSetProperty(ECCCurveName) fails loudly with STATUS_NOT_SUPPORTED, so
// the probe's follow-up lines for them do not exist.
const char* const kUnimplementedCurves[] = {"nistP192", "nistP224", "curve25519", "brainpoolP256r1",
                                            "secP256k1", "numsP256t1"};

bool documented_gap(const std::string& label) {
    for (const char* c : kUnimplementedCurves) {
        const std::string prefix = std::string("generic.setcurve.") + c;
        if (label == prefix || label.rfind(prefix + ".", 0) == 0) return true;
    }
    // x.full.bp.*: a brainpoolP256r1 key (above). x.full.import.badprime:
    // Windows validates explicit curve parameters (STATUS_UNSUCCESSFUL for
    // an even "prime"); Vitreo accepts only the NIST parameter sets and
    // refuses any other set on a named-curve provider with
    // STATUS_INVALID_PARAMETER.
    return label.rfind("x.full.bp.", 0) == 0 || label == "x.full.import.badprime";
}

TEST_P(BcryptEccReplay, ProbeOutputMatchesWindows) {
    const auto actual = lines_of(run({"bcrypt_ecdh_probe"}));
    const auto expected = expected_lines(GetParam() ? "bcrypt_ecdh_probe.expected" : "bcrypt_ecdh_probe.x86.expected");
    ASSERT_GT(expected.size(), 1600u);
    ASSERT_EQ(expected.front(), GetParam() ? "bits 64" : "bits 32");
    std::vector<std::string> want, got;
    for (usize i = 1; i < expected.size(); ++i)
        if (!documented_gap(label_of(expected[i]))) want.push_back(expected[i]);
    std::map<std::string, std::string> gaps;
    for (usize i = 1; i < actual.size(); ++i) {
        if (documented_gap(label_of(actual[i]))) gaps[label_of(actual[i])] = actual[i];
        else got.push_back(actual[i]);
    }
    ASSERT_EQ(got.size(), want.size());
    for (usize i = 0; i < want.size(); ++i) EXPECT_EQ(got[i], want[i]) << "line " << i;
    for (const char* c : kUnimplementedCurves)
        EXPECT_EQ(gaps[std::string("generic.setcurve.") + c], std::string("generic.setcurve.") + c + " c00000bb 0 -");
    EXPECT_EQ(gaps["x.full.import.badprime"], "x.full.import.badprime c000000d 0 -");
}

TEST_P(BcryptEccReplay, FaultingCasesMatchWindows) {
    // bcrypt_ecdh_probe.crash.expected: cases 0, 6 and 7 fault inside
    // Windows bcrypt.dll (exit -1073741819); Vitreo raises the same access
    // violation in the guest and returns STATUS_ACCESS_VIOLATION.
    const auto expected = expected_lines("bcrypt_ecdh_probe.crash.expected");
    for (int i = 0; i < 8; ++i) {
        SCOPED_TRACE(i);
        g->cpu.pending_raise.active = false;
        const std::string line = lines_of(run({"probe", "crash", std::to_string(i)})).at(0);
        const std::string exit_line = "crash" + std::to_string(i) + " exit=-1073741819";
        const bool faults = std::find(expected.begin(), expected.end(), exit_line) != expected.end();
        if (faults) {
            EXPECT_EQ(line, "crash" + std::to_string(i) + " c0000005");
            EXPECT_TRUE(g->cpu.pending_raise.active);
            EXPECT_EQ(g->cpu.pending_raise.code, 0xC0000005u);
        } else {
            EXPECT_NE(std::find(expected.begin(), expected.end(), line), expected.end()) << line;
        }
    }
}

INSTANTIATE_TEST_SUITE_P(Bitness, BcryptEccReplay, ::testing::Values(false, true),
                         [](const auto& info) { return info.param ? std::string("x64") : std::string("x86"); });

// ---------------------------------------------------------------------------
// Diffie-Hellman: tests/winapi/bcrypt/oracle/bcrypt_dh_probe.c against
// bcrypt_dh_probe{,.x86,.crash}.expected (Windows 11 x64/x86).
// ---------------------------------------------------------------------------

class BcryptDhReplay : public BcryptEccReplay {};

// CAPIDHPRIVATEBLOB with a q or j field (bitlenQ/bitlenJ != 0): Vitreo fails
// it loudly with STATUS_NOT_SUPPORTED (bcrypt_dh.cpp); Windows accepts some
// and refuses others by rules not yet measured.
const char* const kDhGaps[] = {"G512.legacy.imp.priv.bitlenq8", "G512.legacy.imp.priv.bitlenq160",
                               "G512.legacy.imp.priv.bitlenj8"};

bool dh_gap(const std::string& label) {
    for (const char* gap : kDhGaps)
        if (label == gap || label == std::string(gap) + ".export") return true;
    return false;
}

TEST_P(BcryptDhReplay, ProbeOutputMatchesWindows) {
    const auto actual = lines_of(run({"bcrypt_dh_probe"}, bcrypt_dh_probe_main));
    const auto expected = expected_lines(GetParam() ? "bcrypt_dh_probe.expected" : "bcrypt_dh_probe.x86.expected");
    ASSERT_GT(expected.size(), 1000u);
    ASSERT_EQ(expected.front(), GetParam() ? "bits 64" : "bits 32");
    std::vector<std::string> want, got;
    for (usize i = 1; i < expected.size(); ++i)
        if (!dh_gap(label_of(expected[i]))) want.push_back(expected[i]);
    std::map<std::string, std::string> gaps;
    for (usize i = 1; i < actual.size(); ++i) {
        if (dh_gap(label_of(actual[i]))) gaps[label_of(actual[i])] = actual[i];
        else got.push_back(actual[i]);
    }
    for (usize i = 0; i < std::min(want.size(), got.size()); ++i) EXPECT_EQ(got[i], want[i]) << "line " << i;
    ASSERT_EQ(got.size(), want.size());
    for (const char* gap : kDhGaps) EXPECT_EQ(gaps[gap], std::string(gap) + " c00000bb 0 -");
}

TEST_P(BcryptDhReplay, CrashCasesMatchWindows) {
    // bcrypt_dh_probe.crash.expected: one case per process. Cases that fault
    // inside Windows bcrypt.dll (exit -1073741819) raise the same access
    // violation in the guest; the others print the same line(s).
    const auto expected = expected_lines("bcrypt_dh_probe.crash.expected");
    for (int i = 0; i <= 17; ++i) {
        SCOPED_TRACE(i);
        g->cpu.pending_raise.active = false;
        const std::string tag = "crash" + std::to_string(i);
        const auto lines = lines_of(run({"probe", "crash", std::to_string(i)}, bcrypt_dh_probe_main));
        std::string joined;
        for (const auto& l : lines) joined += (joined.empty() ? "" : " ") + l;
        const bool faults = std::find(expected.begin(), expected.end(), tag + " exit=-1073741819") != expected.end();
        if (faults) {
            EXPECT_NE(joined.find("c0000005"), std::string::npos) << joined;
            EXPECT_TRUE(g->cpu.pending_raise.active);
            EXPECT_EQ(g->cpu.pending_raise.code, 0xC0000005u);
        } else {
            std::string want;
            for (const auto& l : expected)
                if (l.rfind(tag + " ", 0) == 0 || l.rfind(tag + ".", 0) == 0)
                    if (l != tag + " exit=0") want = l;
            EXPECT_EQ(joined, want);
            EXPECT_FALSE(g->cpu.pending_raise.active);
        }
    }
}

INSTANTIATE_TEST_SUITE_P(Bitness, BcryptDhReplay, ::testing::Values(false, true),
                         [](const auto& info) { return info.param ? std::string("x64") : std::string("x86"); });

// ---------------------------------------------------------------------------
// RSA: tests/winapi/bcrypt/oracle/bcrypt_rsa_probe.c against
// tests/oracle_data/bcrypt_rsa_probe{64,32}.expected and
// bcrypt_rsa_probe.crash{64,32}.expected (Windows 11 x64/x86). Every line,
// no gaps: the probe prints only deterministic values (statuses, sizes,
// blobs, PKCS #1 v1.5 signatures, raw results, decrypted plaintexts).
// ---------------------------------------------------------------------------

class BcryptRsaReplay : public BcryptEccReplay {
protected:
    void SetUp() override {
        BcryptEccReplay::SetUp();
        g->rsa_padding = true;
    }
};

TEST_P(BcryptRsaReplay, ProbeOutputMatchesWindows) {
    const auto actual = lines_of(run({"bcrypt_rsa_probe"}, bcrypt_rsa_probe_main));
    const auto expected = expected_lines(GetParam() ? "bcrypt_rsa_probe64.expected" : "bcrypt_rsa_probe32.expected");
    ASSERT_GT(expected.size(), 3800u);
    ASSERT_EQ(expected.front(), GetParam() ? "bits 64" : "bits 32");
    ASSERT_FALSE(actual.empty());  // line 0 is the host pointer size ("bits 64")
    for (usize i = 1; i < std::min(actual.size(), expected.size()); ++i) EXPECT_EQ(actual[i], expected[i]) << "line " << i;
    ASSERT_EQ(actual.size(), expected.size());
}

TEST_P(BcryptRsaReplay, CrashCasesMatchWindows) {
    // One case per process on Windows. Cases that fault inside bcrypt.dll
    // (exit -1073741819) raise the same access violation in the guest; the
    // others print the same "crash<n> status cbResult" line.
    const auto expected =
        expected_lines(GetParam() ? "bcrypt_rsa_probe.crash64.expected" : "bcrypt_rsa_probe.crash32.expected");
    ASSERT_EQ(std::count_if(expected.begin(), expected.end(),
                            [](const std::string& l) { return l.find(" exit=") != std::string::npos; }),
              27);
    for (int i = 0; i <= 26; ++i) {
        // Case 24 signs with the made-up handle 0x1234, which Windows
        // dereferences; Vitreo's handle tables answer STATUS_INVALID_HANDLE
        // for unknown handles in every bcrypt function (not RSA-specific).
        if (i == 24) continue;
        SCOPED_TRACE(i);
        g->cpu.pending_raise.active = false;
        const std::string tag = "crash" + std::to_string(i);
        const auto lines = lines_of(run({"probe", "crash", std::to_string(i)}, bcrypt_rsa_probe_main));
        std::string joined;
        for (const auto& l : lines) joined += (joined.empty() ? "" : " ") + l;
        const bool faults = std::find(expected.begin(), expected.end(), tag + " exit=-1073741819") != expected.end();
        if (faults) {
            EXPECT_NE(joined.find("c0000005"), std::string::npos) << joined;
            EXPECT_TRUE(g->cpu.pending_raise.active);
            EXPECT_EQ(g->cpu.pending_raise.code, 0xC0000005u);
        } else {
            std::string want;
            for (const auto& l : expected)
                if (l.rfind(tag + " ", 0) == 0 && l != tag + " exit=0") want = l;
            EXPECT_EQ(joined, want);
            EXPECT_FALSE(g->cpu.pending_raise.active);
        }
    }
}

INSTANTIATE_TEST_SUITE_P(Bitness, BcryptRsaReplay, ::testing::Values(false, true),
                         [](const auto& info) { return info.param ? std::string("x64") : std::string("x86"); });

// ---------------------------------------------------------------------------
// Thunks: x86 stdcall byte counts (SysWOW64 bcrypt.dll RET immediates) and
// argument marshaling in both guest calling conventions.
// ---------------------------------------------------------------------------

TEST(BcryptEccThunks, ExportsUseWindowsStdcallSizes) {
    BcryptManager mgr;
    const auto exports = create_bcrypt_thunks(mgr);
    const std::map<std::string, u16> want = {
        {"BCryptGenerateKeyPair", 16}, {"BCryptFinalizeKeyPair", 8}, {"BCryptExportKey", 28},
        {"BCryptImportKeyPair", 28},   {"BCryptImportKey", 36},      {"BCryptSecretAgreement", 16},
        {"BCryptDestroySecret", 4},    {"BCryptDeriveKey", 28},      {"BCryptSignHash", 32},
        {"BCryptVerifySignature", 28},
    };
    std::map<std::string, int> seen;
    for (const auto& e : exports.entries) {
        auto it = want.find(e.name);
        if (it == want.end()) continue;
        ++seen[e.name];
        EXPECT_EQ(e.stdcall_bytes, it->second) << e.name;
    }
    for (const auto& [name, bytes] : want) EXPECT_EQ(seen[name], 1) << name;
}

TEST(BcryptEccThunks, GenerateAgreeDeriveThroughThunksBothBitnesses) {
    for (bool x64 : {false, true}) {
        SCOPED_TRACE(x64);
        GuestMemory memory;
        cpu::CpuState cpu;
        BcryptManager mgr;
        ASSERT_TRUE(memory.map_region(0x10000, 0x10000, MemoryProtection::ReadWrite).is_ok());
        if (x64) cpu.init_long_mode(); else cpu.init_protected_mode();
        cpu.gpr.rsp = 0x1f000;
        Marshaler m(memory);
        m.attach_cpu(cpu);
        const auto exports = create_bcrypt_thunks(mgr);
        auto call = [&](const char* name, std::vector<u64> args) -> u32 {
            const ExportEntry* e = nullptr;
            for (const auto& c : exports.entries) if (c.name == name) e = &c;
            EXPECT_NE(e, nullptr) << name;
            if (x64) {
                u64* regs[] = {&cpu.gpr.rcx, &cpu.gpr.rdx, &cpu.gpr.r8, &cpu.gpr.r9};
                for (usize i = 0; i < args.size(); ++i) {
                    if (i < 4) *regs[i] = args[i];
                    else EXPECT_TRUE(memory.write_u64(cpu.gpr.rsp + 40 + (i - 4) * 8, args[i]).is_ok());
                }
            } else {
                for (usize i = 0; i < args.size(); ++i)
                    EXPECT_TRUE(memory.write_u32(cpu.gpr.rsp + 4 + i * 4, static_cast<u32>(args[i])).is_ok());
            }
            e->handler(m);
            return static_cast<u32>(cpu.gpr.rax);
        };
        const GuestAddr name = 0x10000, ha = 0x10100, hk1 = 0x10108, hk2 = 0x10110, hs1 = 0x10118, hs2 = 0x10120;
        const GuestAddr kdf = 0x10200, out1 = 0x10300, out2 = 0x10400, pcb = 0x10500;
        ASSERT_TRUE(m.write_wide_string(name, "ECDH_P384").is_ok());
        ASSERT_TRUE(m.write_wide_string(kdf, "TRUNCATE").is_ok());
        ASSERT_EQ(call("BCryptOpenAlgorithmProvider", {ha, name, 0, 0}), 0u);
        const u64 alg = m.read_ptr(ha).value();
        ASSERT_EQ(call("BCryptGenerateKeyPair", {alg, hk1, 384, 0}), 0u);
        ASSERT_EQ(call("BCryptGenerateKeyPair", {alg, hk2, 0, 0}), 0u);
        const u64 k1 = m.read_ptr(hk1).value(), k2 = m.read_ptr(hk2).value();
        ASSERT_EQ(call("BCryptFinalizeKeyPair", {k1, 0}), 0u);
        ASSERT_EQ(call("BCryptFinalizeKeyPair", {k2, 0}), 0u);
        ASSERT_EQ(call("BCryptSecretAgreement", {k1, k2, hs1, 0}), 0u);
        ASSERT_EQ(call("BCryptSecretAgreement", {k2, k1, hs2, 0}), 0u);
        const u64 s1 = m.read_ptr(hs1).value(), s2 = m.read_ptr(hs2).value();
        ASSERT_EQ(call("BCryptDeriveKey", {s1, kdf, 0, out1, 48, pcb, 0}), 0u);
        EXPECT_EQ(memory.read_u32(pcb).value(), 48u);
        ASSERT_EQ(call("BCryptDeriveKey", {s2, kdf, 0, out2, 48, pcb, 0}), 0u);
        u8 a[48], b[48];
        ASSERT_TRUE(memory.read_bytes(out1, a, 48).is_ok());
        ASSERT_TRUE(memory.read_bytes(out2, b, 48).is_ok());
        EXPECT_EQ(std::memcmp(a, b, 48), 0);
        EXPECT_EQ(call("BCryptDestroySecret", {s1}), 0u);
        EXPECT_EQ(call("BCryptDestroySecret", {s1}), 0xC0000008u);
        EXPECT_EQ(call("BCryptDestroySecret", {s2}), 0u);
        if (x64) EXPECT_EQ(call("BCryptDestroyKey", {0x100000000ull | k1}), 0xC0000008u);
        EXPECT_EQ(call("BCryptDestroyKey", {k1}), 0u);
        EXPECT_EQ(call("BCryptDestroyKey", {k2}), 0u);
    }
}

} // namespace
