// SPDX-License-Identifier: LGPL-2.1-only

/// @file api_capture.cpp
/// @brief See api_capture.hpp.

#include "runtime/diagnostics/api_capture.hpp"

#include "core/cpu/cpuid_synth.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/system/ntdll/io/compat_capture.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <set>
#include <string>
#include <tuple>

namespace vitreo::diagnostics {

namespace {

namespace capture = winapi::capture;

std::string leaf_of(std::string_view name) {
    const usize bang = name.rfind('!');
    std::string out(bang == std::string_view::npos ? name : name.substr(bang + 1));
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

/// How a buffer's length is found.
enum class Len : u8 {
    Arg,        ///< the value of argument `len`
    DerefU32,   ///< the DWORD argument `len` points at (after the call for outputs)
    Ret,        ///< the return value
    Fixed,      ///< `len` bytes
    Blob,       ///< `ptr` is a DATA_BLOB {DWORD cbData; BYTE* pbData}
    String,     ///< a NUL-terminated string (ANSI or UTF-16)
};

struct Rule {
    const char* api;  ///< leaf, lower case
    i8 ptr;           ///< argument index of the buffer
    Len kind;
    i16 len;
    bool in;          ///< read before the call
    bool out;         ///< read after the call
};

// Identity sources, file data and crypto buffers. Argument indices are the
// documented parameter order (0-based).
constexpr Rule kRules[] = {
    {"getsystemfirmwaretable", 2, Len::Ret, 0, false, true},
    {"enumsystemfirmwaretables", 1, Len::Ret, 0, false, true},
    {"deviceiocontrol", 2, Len::Arg, 3, true, false},
    {"deviceiocontrol", 4, Len::Arg, 5, false, true},
    {"ntdeviceiocontrolfile", 6, Len::Arg, 7, true, false},
    {"ntdeviceiocontrolfile", 8, Len::Arg, 9, false, true},
    {"getvolumeinformationa", 0, Len::String, 0, true, false},
    {"getvolumeinformationa", 1, Len::String, 0, false, true},
    {"getvolumeinformationa", 3, Len::Fixed, 4, false, true},
    {"getvolumeinformationa", 6, Len::String, 0, false, true},
    {"getvolumeinformationw", 0, Len::String, 0, true, false},
    {"getvolumeinformationw", 1, Len::String, 0, false, true},
    {"getvolumeinformationw", 3, Len::Fixed, 4, false, true},
    {"getvolumeinformationw", 6, Len::String, 0, false, true},
    {"getvolumeinformationbyhandlew", 1, Len::String, 0, false, true},
    {"getvolumeinformationbyhandlew", 3, Len::Fixed, 4, false, true},
    {"getvolumenameforvolumemountpointw", 0, Len::String, 0, true, false},
    {"getvolumenameforvolumemountpointw", 1, Len::String, 0, false, true},
    {"getcomputernamea", 0, Len::String, 0, false, true},
    {"getcomputernamew", 0, Len::String, 0, false, true},
    {"getcomputernameexa", 1, Len::String, 0, false, true},
    {"getcomputernameexw", 1, Len::String, 0, false, true},
    {"getusernamea", 0, Len::String, 0, false, true},
    {"getusernamew", 0, Len::String, 0, false, true},
    {"gethostname", 0, Len::String, 0, false, true},
    {"getadaptersinfo", 0, Len::DerefU32, 1, false, true},
    {"getadaptersaddresses", 3, Len::DerefU32, 4, false, true},
    {"getipaddrtable", 0, Len::DerefU32, 1, false, true},
    {"getiftable", 0, Len::DerefU32, 1, false, true},
    {"getbestroute", 2, Len::Fixed, 56, false, true},
    {"regopenkeyexa", 1, Len::String, 0, true, false},
    {"regopenkeyexw", 1, Len::String, 0, true, false},
    {"regopenkeyexa", 4, Len::Fixed, 8, false, true},
    {"regopenkeyexw", 4, Len::Fixed, 8, false, true},
    {"regqueryvalueexa", 1, Len::String, 0, true, false},
    {"regqueryvalueexw", 1, Len::String, 0, true, false},
    {"regqueryvalueexa", 4, Len::DerefU32, 5, false, true},
    {"regqueryvalueexw", 4, Len::DerefU32, 5, false, true},
    {"reggetvaluea", 1, Len::String, 0, true, false},
    {"reggetvaluew", 1, Len::String, 0, true, false},
    {"reggetvaluea", 2, Len::String, 0, true, false},
    {"reggetvaluew", 2, Len::String, 0, true, false},
    {"reggetvaluea", 5, Len::DerefU32, 6, false, true},
    {"reggetvaluew", 5, Len::DerefU32, 6, false, true},
    {"ntqueryvaluekey", 3, Len::Arg, 4, false, true},
    {"gettokeninformation", 2, Len::Arg, 3, false, true},
    {"ntquerysysteminformation", 1, Len::Arg, 2, false, true},
    {"ntqueryinformationprocess", 2, Len::Arg, 3, false, true},
    {"getsysteminfo", 0, Len::Fixed, 48, false, true},
    {"getnativesysteminfo", 0, Len::Fixed, 48, false, true},
    {"getcurrenthwprofilea", 0, Len::Fixed, 123, false, true},
    {"getcurrenthwprofilew", 0, Len::Fixed, 244, false, true},
    {"uuidcreate", 0, Len::Fixed, 16, false, true},
    {"uuidcreatesequential", 0, Len::Fixed, 16, false, true},
    {"cocreateguid", 0, Len::Fixed, 16, false, true},
    {"createfilea", 0, Len::String, 0, true, false},
    {"createfilew", 0, Len::String, 0, true, false},
    {"getmodulefilenamea", 1, Len::String, 0, false, true},
    {"getmodulefilenamew", 1, Len::String, 0, false, true},
    {"shgetfolderpatha", 4, Len::String, 0, false, true},
    {"shgetfolderpathw", 4, Len::String, 0, false, true},
    {"expandenvironmentstringsw", 0, Len::String, 0, true, false},
    {"expandenvironmentstringsw", 1, Len::String, 0, false, true},
    {"getenvironmentvariablew", 0, Len::String, 0, true, false},
    {"getenvironmentvariablew", 1, Len::String, 0, false, true},
    {"getenvironmentvariablea", 0, Len::String, 0, true, false},
    {"getenvironmentvariablea", 1, Len::String, 0, false, true},
    {"k32getprocessimagefilenamea", 1, Len::String, 0, false, true},
    {"k32getprocessimagefilenamew", 1, Len::String, 0, false, true},
    {"getprocessimagefilenamea", 1, Len::String, 0, false, true},
    {"getprocessimagefilenamew", 1, Len::String, 0, false, true},
    {"queryfullprocessimagenamea", 2, Len::String, 0, false, true},
    {"queryfullprocessimagenamew", 2, Len::String, 0, false, true},
    {"k32getmodulebasenamea", 2, Len::String, 0, false, true},
    {"k32getmodulebasenamew", 2, Len::String, 0, false, true},
    {"k32getmodulefilenameexa", 2, Len::String, 0, false, true},
    {"k32getmodulefilenameexw", 2, Len::String, 0, false, true},
    {"loadlibrarya", 0, Len::String, 0, true, false},
    {"loadlibraryw", 0, Len::String, 0, true, false},
    {"loadlibraryexa", 0, Len::String, 0, true, false},
    {"loadlibraryexw", 0, Len::String, 0, true, false},
    {"getprocaddress", 1, Len::String, 0, true, false},
    {"createnamedpipea", 0, Len::String, 0, true, false},
    {"createnamedpipew", 0, Len::String, 0, true, false},
    {"peeknamedpipe", 3, Len::Fixed, 4, false, true},
    {"peeknamedpipe", 4, Len::Fixed, 4, false, true},
    // Followed files (setting `files`).
    {"readfile", 1, Len::DerefU32, 3, false, true},
    {"writefile", 1, Len::Arg, 2, true, false},
    {"ntreadfile", 5, Len::Arg, 6, false, true},
    {"ntwritefile", 5, Len::Arg, 6, true, false},
    {"getfilesizeex", 1, Len::Fixed, 8, false, true},
    {"getfiletime", 1, Len::Fixed, 8, false, true},
    {"getfiletime", 2, Len::Fixed, 8, false, true},
    {"getfiletime", 3, Len::Fixed, 8, false, true},
    {"getfileinformationbyhandle", 1, Len::Fixed, 52, false, true},
    {"ntqueryinformationfile", 2, Len::Arg, 3, false, true},
    // Crypto: BCrypt.
    {"bcryptopenalgorithmprovider", 1, Len::String, 0, true, false},
    {"bcryptopenalgorithmprovider", 2, Len::String, 0, true, false},
    {"bcryptsetproperty", 1, Len::String, 0, true, false},
    {"bcryptsetproperty", 2, Len::Arg, 3, true, false},
    {"bcryptgetproperty", 1, Len::String, 0, true, false},
    {"bcryptgetproperty", 2, Len::DerefU32, 4, false, true},
    {"bcryptgeneratesymmetrickey", 4, Len::Arg, 5, true, false},
    {"bcryptimportkey", 2, Len::String, 0, true, false},
    {"bcryptimportkey", 6, Len::Arg, 7, true, false},
    {"bcryptimportkeypair", 2, Len::String, 0, true, false},
    {"bcryptimportkeypair", 4, Len::Arg, 5, true, false},
    {"bcryptexportkey", 2, Len::String, 0, true, false},
    {"bcryptexportkey", 3, Len::DerefU32, 5, false, true},
    {"bcryptencrypt", 1, Len::Arg, 2, true, false},
    {"bcryptencrypt", 4, Len::Arg, 5, true, true},
    {"bcryptencrypt", 6, Len::DerefU32, 8, false, true},
    {"bcryptdecrypt", 1, Len::Arg, 2, true, false},
    {"bcryptdecrypt", 4, Len::Arg, 5, true, true},
    {"bcryptdecrypt", 6, Len::DerefU32, 8, false, true},
    {"bcryptcreatehash", 4, Len::Arg, 5, true, false},
    {"bcrypthashdata", 1, Len::Arg, 2, true, false},
    {"bcryptfinishhash", 1, Len::Arg, 2, false, true},
    {"bcrypthash", 1, Len::Arg, 2, true, false},
    {"bcrypthash", 3, Len::Arg, 4, true, false},
    {"bcrypthash", 5, Len::Arg, 6, false, true},
    {"bcryptderivekeypbkdf2", 1, Len::Arg, 2, true, false},
    {"bcryptderivekeypbkdf2", 3, Len::Arg, 4, true, false},
    {"bcryptderivekeypbkdf2", 6, Len::Arg, 7, false, true},
    {"bcryptgenrandom", 1, Len::Arg, 2, false, true},
    // Crypto: CryptoAPI / DPAPI.
    {"cryptprotectdata", 0, Len::Blob, 0, true, false},
    {"cryptprotectdata", 2, Len::Blob, 0, true, false},
    {"cryptprotectdata", 6, Len::Blob, 0, false, true},
    {"cryptunprotectdata", 0, Len::Blob, 0, true, false},
    {"cryptunprotectdata", 2, Len::Blob, 0, true, false},
    {"cryptunprotectdata", 6, Len::Blob, 0, false, true},
    {"crypthashdata", 1, Len::Arg, 2, true, false},
    {"cryptgethashparam", 2, Len::DerefU32, 3, false, true},
    {"cryptimportkey", 1, Len::Arg, 2, true, false},
    {"cryptdecrypt", 4, Len::DerefU32, 5, true, true},
    {"cryptencrypt", 4, Len::DerefU32, 5, true, true},
};

/// The file APIs recorded on a followed handle (argument 0), whatever `apis` says.
constexpr const char* kFileApis[] = {
    "readfile", "writefile", "ntreadfile", "ntwritefile", "readfileex",
    "getfilesize", "getfilesizeex", "setfilepointer", "setfilepointerex",
    "getfileinformationbyhandle", "getfiletime", "ntqueryinformationfile",
    "closehandle", "ntclose", "flushfilebuffers", "setendoffile",
};

bool is_file_api(const std::string& leaf) {
    return std::any_of(std::begin(kFileApis), std::end(kFileApis),
                       [&](const char* f) { return leaf == f; });
}

constexpr usize kHexCap = 2048;
constexpr usize kHashCap = 1u << 24;

usize hex_cap() {
    static const usize cap = [] {
        const std::string v = capture::setting("api_bytes");
        const long n = v.empty() ? 0 : std::strtol(v.c_str(), nullptr, 0);
        return n > 0 ? static_cast<usize>(n) : kHexCap;
    }();
    return cap;
}

bool plausible_ptr(u64 v) { return v >= 0x10000 && v < (1ull << 47); }

std::string read_string(GuestMemory& memory, u64 addr) {
    if (!plausible_ptr(addr)) return {};
    u8 head[2]{};
    if (memory.read_bytes(static_cast<GuestAddr>(addr), head, 2).is_err()) return {};
    const bool wide = head[0] != 0 && head[1] == 0;
    std::string out;
    for (usize i = 0; i < 512; ++i) {
        u16 ch = 0;
        if (wide) {
            u8 b[2]{};
            if (memory.read_bytes(static_cast<GuestAddr>(addr + 2 * i), b, 2).is_err()) break;
            ch = static_cast<u16>(b[0] | (b[1] << 8));
        } else {
            u8 b = 0;
            if (memory.read_bytes(static_cast<GuestAddr>(addr + i), &b, 1).is_err()) break;
            ch = b;
        }
        if (ch == 0) break;
        if (ch < 0x20 || ch > 0x7e) {
            char esc[8];
            std::snprintf(esc, sizeof esc, "\\x%02x", ch & 0xff);
            out += esc;
        } else {
            out += static_cast<char>(ch);
        }
    }
    return wide ? "L\"" + out + "\"" : "\"" + out + "\"";
}

std::string hex(const std::vector<u8>& data) {
    static const char* d = "0123456789abcdef";
    std::string out;
    out.reserve(data.size() * 2);
    for (u8 b : data) {
        out += d[b >> 4];
        out += d[b & 15];
    }
    return out;
}

bool read_u32(GuestMemory& memory, u64 addr, u32& out) {
    if (!plausible_ptr(addr)) return false;
    u8 b[4]{};
    if (memory.read_bytes(static_cast<GuestAddr>(addr), b, 4).is_err()) return false;
    out = static_cast<u32>(b[0]) | (static_cast<u32>(b[1]) << 8) |
          (static_cast<u32>(b[2]) << 16) | (static_cast<u32>(b[3]) << 24);
    return true;
}

bool read_ptr(GuestMemory& memory, u64 addr, bool is_64bit, u64& out) {
    if (!plausible_ptr(addr)) return false;
    u8 b[8]{};
    const usize n = is_64bit ? 8 : 4;
    if (memory.read_bytes(static_cast<GuestAddr>(addr), b, n).is_err()) return false;
    out = 0;
    for (usize i = 0; i < n; ++i) out |= static_cast<u64>(b[i]) << (8 * i);
    return true;
}

/// One buffer: " a<i>=<len>:<hex>" or " a<i>=<len>#<fnv>"; string rules " a<i>=L"..."".
std::string format_buffer(const Rule& r, const u64* args, u64 ret, bool hash_only,
                          bool is_64bit, GuestMemory& memory) {
    u64 ptr = args[r.ptr];
    char tag[16];
    std::snprintf(tag, sizeof tag, " a%d=", r.ptr);
    if (r.kind == Len::String) {
        const std::string s = read_string(memory, ptr);
        if (s.empty()) return {};
        if (!hash_only) return tag + s;
        std::vector<u8> raw(s.begin(), s.end());
        char h[40];
        std::snprintf(h, sizeof h, "str#%016llx",
                      static_cast<unsigned long long>(api_capture_fnv64(raw.data(), raw.size())));
        return tag + std::string(h);
    }
    u64 len = 0;
    switch (r.kind) {
    // Length parameters are DWORDs: the upper half of an x64 stack slot is
    // whatever the caller left there.
    case Len::Arg: len = args[r.len] & 0xffffffffull; break;
    case Len::DerefU32: {
        u32 v = 0;
        if (!read_u32(memory, args[r.len], v)) return {};
        len = v;
        break;
    }
    case Len::Ret: len = ret & 0xffffffffull; break;
    case Len::Fixed: len = static_cast<u64>(r.len); break;
    case Len::Blob: {
        u32 cb = 0;
        u64 pb = 0;
        if (!read_u32(memory, ptr, cb) ||
            !read_ptr(memory, ptr + (is_64bit ? 8 : 4), is_64bit, pb)) {
            return {};
        }
        len = cb;
        ptr = pb;
        break;
    }
    case Len::String: break;
    }
    if (!plausible_ptr(ptr)) return {};
    const usize cap = hash_only ? kHashCap : hex_cap();
    const usize n = static_cast<usize>(std::min<u64>(len, cap));
    std::vector<u8> data(n);
    if (n != 0 && memory.read_bytes(static_cast<GuestAddr>(ptr), data.data(), n).is_err()) {
        return tag + std::to_string(len) + ":unreadable";
    }
    if (hash_only) {
        char h[48];
        std::snprintf(h, sizeof h, "%llu#%016llx", static_cast<unsigned long long>(len),
                      static_cast<unsigned long long>(api_capture_fnv64(data.data(), n)));
        return tag + std::string(h);
    }
    return tag + std::to_string(len) + ":" + hex(data) + (n < len ? "..." : "");
}

std::string format_rules(std::string_view name, const u64* args, u64 ret, bool hash_only,
                         bool is_64bit, GuestMemory& memory, bool want_in) {
    const std::string leaf = leaf_of(name);
    std::string out;
    for (const Rule& r : kRules) {
        if (leaf != r.api) continue;
        if (want_in ? !r.in : !r.out) continue;
        out += format_buffer(r, args, ret, hash_only, is_64bit, memory);
    }
    return out;
}

struct Lists {
    std::string apis;
    std::string apis_hash;
    bool files{false};
    bool pipe{false};
};

const Lists& lists() {
    static const Lists l = [] {
        Lists out;
        if (capture::directory().empty()) return out;
        out.apis = capture::setting("apis");
        out.apis_hash = capture::setting("apis_hash");
        out.files = !capture::setting("files").empty();
        out.pipe = capture::pipe_capture_on();
        return out;
    }();
    return l;
}

} // namespace

u64 api_capture_fnv64(const u8* data, usize len) {
    u64 h = 0xcbf29ce484222325ull;
    for (usize i = 0; i < len; ++i) {
        h ^= data[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

bool api_capture_list_matches(std::string_view list, std::string_view name) {
    if (list.empty()) return false;
    const std::string leaf = leaf_of(name);
    usize start = 0;
    while (start <= list.size()) {
        usize end = list.find(',', start);
        if (end == std::string_view::npos) end = list.size();
        std::string item = leaf_of(list.substr(start, end - start));
        item.erase(std::remove_if(item.begin(), item.end(),
                                  [](unsigned char c) { return std::isspace(c); }),
                   item.end());
        if (!item.empty()) {
            if (item.back() == '*') {
                item.pop_back();
                if (leaf.compare(0, item.size(), item) == 0) return true;
            } else if (leaf == item) {
                return true;
            }
        }
        start = end + 1;
    }
    return false;
}

bool api_capture_enabled() {
    static const bool on = [] {
        const Lists& l = lists();
        return !l.apis.empty() || !l.apis_hash.empty() || l.files || l.pipe;
    }();
    return on;
}

std::string api_capture_format_inputs(std::string_view name, const u64* args, bool hash_only,
                                      bool is_64bit, GuestMemory& memory) {
    return format_rules(name, args, 0, hash_only, is_64bit, memory, true);
}

std::string api_capture_format_outputs(std::string_view name, const u64* args, u64 ret,
                                       bool hash_only, bool is_64bit, GuestMemory& memory) {
    return format_rules(name, args, ret, hash_only, is_64bit, memory, false);
}


// ---- pipe capture -------------------------------------------------------

namespace {

enum class PK : u8 {
    Create,     ///< CreateNamedPipeA/W(name, open, mode, max, out, in, timeout, sa)
    Open,       ///< CreateFileA/W(name, access, share, sa, disp, flags, template)
    Handle,     ///< an API on args[0] (pipe handle, event or port)
    Wait1,      ///< WaitForSingleObject(Ex) / NtWaitForSingleObject (args[0])
    WaitN,      ///< (Msg|Nt)WaitForMultipleObjects(Ex): count args[0], array args[1]
    Port,       ///< CreateIoCompletionPort(file, port, key, n)
    Gqcs,       ///< GetQueuedCompletionStatus(port, &bytes, &key, &ov, ms)
    GqcsEx,     ///< GetQueuedCompletionStatusEx(port, entries, n, &removed, ms, alertable)
};

struct PipeSpec {
    const char* leaf;
    PK kind;
    bool blocking;  ///< may block: an `enter` line first
    i8 ov;          ///< OVERLAPPED argument, -1 none
    i8 req;         ///< bytes requested argument, -1 none
    i8 xfer;        ///< DWORD* transferred argument, -1 none
};

constexpr PipeSpec kPipeSpecs[] = {
    {"createnamedpipea", PK::Create, false, -1, -1, -1},
    {"createnamedpipew", PK::Create, false, -1, -1, -1},
    {"createfilea", PK::Open, false, -1, -1, -1},
    {"createfilew", PK::Open, false, -1, -1, -1},
    {"connectnamedpipe", PK::Handle, true, 1, -1, -1},
    {"disconnectnamedpipe", PK::Handle, false, -1, -1, -1},
    {"setnamedpipehandlestate", PK::Handle, false, -1, -1, -1},
    {"getnamedpipehandlestatea", PK::Handle, false, -1, -1, -1},
    {"getnamedpipehandlestatew", PK::Handle, false, -1, -1, -1},
    {"getnamedpipeinfo", PK::Handle, false, -1, -1, -1},
    {"peeknamedpipe", PK::Handle, false, -1, 2, 3},
    {"transactnamedpipe", PK::Handle, true, 6, 2, 5},
    {"readfile", PK::Handle, true, 4, 2, 3},
    {"writefile", PK::Handle, true, 4, 2, 3},
    {"readfileex", PK::Handle, false, 3, 2, -1},
    {"writefileex", PK::Handle, false, 3, 2, -1},
    {"getoverlappedresult", PK::Handle, true, 1, -1, 2},
    {"getoverlappedresultex", PK::Handle, true, 1, -1, 2},
    {"cancelio", PK::Handle, false, -1, -1, -1},
    {"cancelioex", PK::Handle, false, 1, -1, -1},
    {"flushfilebuffers", PK::Handle, true, -1, -1, -1},
    {"closehandle", PK::Handle, false, -1, -1, -1},
    {"ntclose", PK::Handle, false, -1, -1, -1},
    {"ntreadfile", PK::Handle, true, -1, 6, -1},
    {"ntwritefile", PK::Handle, true, -1, 6, -1},
    {"ntfscontrolfile", PK::Handle, true, -1, -1, -1},
    {"setevent", PK::Handle, false, -1, -1, -1},
    {"resetevent", PK::Handle, false, -1, -1, -1},
    {"waitforsingleobject", PK::Wait1, true, -1, -1, -1},
    {"waitforsingleobjectex", PK::Wait1, true, -1, -1, -1},
    {"ntwaitforsingleobject", PK::Wait1, true, -1, -1, -1},
    {"waitformultipleobjects", PK::WaitN, true, -1, -1, -1},
    {"waitformultipleobjectsex", PK::WaitN, true, -1, -1, -1},
    {"msgwaitformultipleobjects", PK::WaitN, true, -1, -1, -1},
    {"msgwaitformultipleobjectsex", PK::WaitN, true, -1, -1, -1},
    {"ntwaitformultipleobjects", PK::WaitN, true, -1, -1, -1},
    {"createiocompletionport", PK::Port, false, -1, -1, -1},
    {"getqueuedcompletionstatus", PK::Gqcs, true, -1, -1, -1},
    {"getqueuedcompletionstatusex", PK::GqcsEx, true, -1, -1, -1},
    {"postqueuedcompletionstatus", PK::Handle, false, 3, -1, -1},
};

const PipeSpec* pipe_spec(const std::string& leaf) {
    for (const PipeSpec& s : kPipeSpecs) {
        if (leaf == s.leaf) return &s;
    }
    return nullptr;
}

std::string hx(u64 v) {
    char b[24];
    std::snprintf(b, sizeof b, "0x%llx", static_cast<unsigned long long>(v));
    return b;
}

/// The plain text of a string argument (read_string without the quotes).
std::string plain_string(GuestMemory& memory, u64 addr) {
    std::string s = read_string(memory, addr);
    if (s.size() >= 3 && s[0] == 'L') s = s.substr(1);
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"') s = s.substr(1, s.size() - 2);
    return s;
}

usize ptr_size(bool is_64bit) { return is_64bit ? 8 : 4; }

/// The hEvent of an OVERLAPPED: after Internal, InternalHigh, Offset, OffsetHigh.
u64 overlapped_event(GuestMemory& memory, u64 ov, bool is_64bit) {
    u64 ev = 0;
    (void)read_ptr(memory, ov + 2 * ptr_size(is_64bit) + 8, is_64bit, ev);
    return ev;
}

/// " ov=<addr>{st=<Internal> n=<InternalHigh> ev=<hEvent>}".
std::string overlapped_state(GuestMemory& memory, u64 ov, bool is_64bit) {
    if (ov == 0) return " ov=0";
    u64 st = 0, n = 0;
    (void)read_ptr(memory, ov, is_64bit, st);
    (void)read_ptr(memory, ov + ptr_size(is_64bit), is_64bit, n);
    return " ov=" + hx(ov) + "{st=" + hx(st & 0xffffffffull) + " n=" + std::to_string(n) +
           " ev=" + hx(overlapped_event(memory, ov, is_64bit)) + "}";
}

std::string label_of(u64 key) {
    std::string l;
    return capture::pipe_object(key, &l) ? l : std::string{};
}

/// The handles of a wait (one or an array), each with its pipe label.
std::vector<u64> wait_handles(PK kind, const u64* args, bool is_64bit, GuestMemory& memory) {
    std::vector<u64> out;
    if (kind == PK::Wait1) {
        out.push_back(args[0]);
        return out;
    }
    const u64 n = std::min<u64>(args[0] & 0xffffffffull, 64);
    for (u64 i = 0; i < n; ++i) {
        u64 h = 0;
        if (!read_ptr(memory, args[1] + i * ptr_size(is_64bit), is_64bit, h)) break;
        out.push_back(h & (is_64bit ? ~0ull : 0xffffffffull));
    }
    return out;
}

} // namespace

bool api_capture_pipe_begin(ApiCaptureCall& call, std::string_view name, const u64* args,
                            bool is_64bit, GuestMemory& memory) {
    call.pipe = false;
    if (!capture::pipe_capture_on()) return false;
    const std::string leaf = leaf_of(name);
    const PipeSpec* spec = pipe_spec(leaf);
    if (spec == nullptr) return false;
    std::string pre;
    switch (spec->kind) {
    case PK::Create:
    case PK::Open: {
        const std::string pipe = plain_string(memory, args[0]);
        if (!capture::pipe_enabled(pipe)) return false;
        pre = " name=\"" + pipe + "\"";
        break;
    }
    case PK::Handle: {
        const std::string l = label_of(args[0]);
        if (l.empty()) return false;
        pre = " h=" + hx(args[0]) + " [" + l + "]";
        break;
    }
    case PK::Wait1:
    case PK::WaitN: {
        bool any = false;
        pre = " on=";
        for (u64 h : wait_handles(spec->kind, args, is_64bit, memory)) {
            const std::string l = label_of(h);
            any = any || !l.empty();
            pre += hx(h) + (l.empty() ? "" : "[" + l + "]") + ",";
        }
        if (!any) return false;
        pre.pop_back();
        break;
    }
    case PK::Port: {
        const std::string l = label_of(args[0]);
        if (l.empty()) return false;
        pre = " file=" + hx(args[0]) + " [" + l + "] port=" + hx(args[1]) + " key=" + hx(args[2]);
        break;
    }
    case PK::Gqcs:
    case PK::GqcsEx: {
        const std::string l = label_of(args[0]);
        if (l.empty()) return false;
        pre = " port=" + hx(args[0]) + " [" + l + "]";
        break;
    }
    }
    call.pipe = true;
    call.name = std::string(name);
    call.pipe_pre = pre;
    std::copy(args, args + 10, std::begin(call.args));
    if (spec->blocking) {
        std::string line = "enter " + leaf + pre;
        if (spec->req >= 0) line += " req=" + std::to_string(args[spec->req] & 0xffffffffull);
        if (spec->ov >= 0) line += overlapped_state(memory, args[spec->ov], is_64bit);
        capture::record_pipe_event(line);
    }
    return true;
}

std::string api_capture_pipe_end(ApiCaptureCall& call, u64 ret, u32 last_error, bool is_64bit,
                                 GuestMemory& memory) {
    if (!call.pipe) return {};
    call.pipe = false;
    const std::string leaf = leaf_of(call.name);
    const PipeSpec* spec = pipe_spec(leaf);
    if (spec == nullptr) return {};
    const u64* a = call.args;
    const u64 r32 = ret & 0xffffffffull;
    std::string line = leaf + call.pipe_pre;
    switch (spec->kind) {
    case PK::Create: {
        line += " open=" + hx(a[1] & 0xffffffffull) + " mode=" + hx(a[2] & 0xffffffffull) +
                " max=" + std::to_string(a[3] & 0xffffffffull) +
                " out=" + std::to_string(a[4] & 0xffffffffull) +
                " in=" + std::to_string(a[5] & 0xffffffffull) +
                " timeout=" + std::to_string(a[6] & 0xffffffffull);
        const std::string pipe = plain_string(memory, a[0]);
        if (r32 != 0xffffffffull && ret != 0) capture::note_pipe_object(ret, "srv " + pipe);
        break;
    }
    case PK::Open: {
        line += " access=" + hx(a[1] & 0xffffffffull) + " share=" + hx(a[2] & 0xffffffffull) +
                " disp=" + std::to_string(a[4] & 0xffffffffull) +
                " flags=" + hx(a[5] & 0xffffffffull);
        const std::string pipe = plain_string(memory, a[0]);
        if (r32 != 0xffffffffull && ret != 0) capture::note_pipe_object(ret, "cli " + pipe);
        break;
    }
    case PK::Handle: {
        const std::string label = label_of(a[0]);
        if (spec->req >= 0) line += " req=" + std::to_string(a[spec->req] & 0xffffffffull);
        if (spec->xfer >= 0) {
            u32 n = 0;
            line += read_u32(memory, a[spec->xfer], n) ? " xfer=" + std::to_string(n)
                                                       : std::string(" xfer=-");
        }
        if (spec->ov >= 0) {
            const u64 ov = a[spec->ov];
            line += overlapped_state(memory, ov, is_64bit);
            if (ov != 0 && leaf != "postqueuedcompletionstatus") {
                capture::note_pipe_object(ov, "ov " + label);
                const u64 ev = overlapped_event(memory, ov, is_64bit) & ~1ull;
                if (ev != 0 && !capture::pipe_object(ev)) capture::note_pipe_object(ev, "ev " + label);
            }
        }
        if (leaf == "setnamedpipehandlestate") {
            u32 mode = 0;
            line += read_u32(memory, a[1], mode) ? " readmode=" + hx(mode) : std::string(" readmode=-");
        } else if (leaf == "getnamedpipeinfo") {
            u32 v = 0;
            line += read_u32(memory, a[1], v) ? " flags=" + hx(v) : std::string{};
            line += read_u32(memory, a[4], v) ? " max=" + std::to_string(v) : std::string{};
        } else if (leaf == "getnamedpipehandlestatea" || leaf == "getnamedpipehandlestatew") {
            u32 v = 0;
            line += read_u32(memory, a[1], v) ? " state=" + hx(v) : std::string{};
            line += read_u32(memory, a[2], v) ? " instances=" + std::to_string(v) : std::string{};
        } else if (leaf == "peeknamedpipe") {
            u32 v = 0;
            line += read_u32(memory, a[4], v) ? " avail=" + std::to_string(v) : std::string{};
            line += read_u32(memory, a[5], v) ? " left=" + std::to_string(v) : std::string{};
        } else if (leaf == "ntreadfile" || leaf == "ntwritefile" || leaf == "ntfscontrolfile") {
            if (a[1] != 0 && !capture::pipe_object(a[1])) capture::note_pipe_object(a[1], "ev " + label);
            u64 st = 0, info = 0;
            (void)read_ptr(memory, a[4], is_64bit, st);
            (void)read_ptr(memory, a[4] + ptr_size(is_64bit), is_64bit, info);
            line += " event=" + hx(a[1]) + " iosb{st=" + hx(st & 0xffffffffull) +
                    " info=" + std::to_string(info) + "}";
            if (leaf == "ntfscontrolfile") line += " code=" + hx(a[5] & 0xffffffffull);
        } else if (leaf == "getoverlappedresult" || leaf == "getoverlappedresultex") {
            line += " wait=" + hx(a[3] & 0xffffffffull);
        }
        if (leaf == "closehandle" || leaf == "ntclose") {
            capture::forget_pipe_object(a[0]);
        }
        break;
    }
    case PK::Wait1:
    case PK::WaitN:
        break;
    case PK::Port:
        if (ret != 0) {
            capture::note_pipe_object(ret, "port " + label_of(a[0]));
        }
        break;
    case PK::Gqcs: {
        u32 bytes = 0;
        u64 key = 0, ov = 0;
        (void)read_u32(memory, a[1], bytes);
        (void)read_ptr(memory, a[2], is_64bit, key);
        (void)read_ptr(memory, a[3], is_64bit, ov);
        const std::string l = label_of(ov);
        line += " bytes=" + std::to_string(bytes) + " key=" + hx(key) + " ov=" + hx(ov) +
                (l.empty() ? "" : " [" + l + "]");
        break;
    }
    case PK::GqcsEx: {
        u32 removed = 0;
        (void)read_u32(memory, a[3], removed);
        line += " removed=" + std::to_string(removed);
        const usize ent = is_64bit ? 32 : 16;
        for (u32 i = 0; i < std::min<u32>(removed, 16); ++i) {
            u64 key = 0, ov = 0, internal = 0;
            u32 bytes = 0;
            const u64 e = a[1] + i * ent;
            (void)read_ptr(memory, e, is_64bit, key);
            (void)read_ptr(memory, e + ptr_size(is_64bit), is_64bit, ov);
            (void)read_ptr(memory, e + 2 * ptr_size(is_64bit), is_64bit, internal);
            (void)read_u32(memory, e + 3 * ptr_size(is_64bit), bytes);
            const std::string l = label_of(ov);
            line += " {key=" + hx(key) + " ov=" + hx(ov) + " st=" + hx(internal & 0xffffffffull) +
                    " n=" + std::to_string(bytes) + (l.empty() ? "" : " [" + l + "]") + "}";
        }
        break;
    }
    }
    line += " -> " + hx(is_64bit ? ret : r32) + " gle=" + std::to_string(last_error);
    capture::record_pipe_event(line);
    return line;
}

void api_capture_begin(ApiCaptureCall& call, std::string_view name, const cpu::CpuState& cpu,
                       GuestMemory& memory, std::string caller) {
    call.active = false;
    const Lists& l = lists();
    const std::string leaf = leaf_of(name);
    const bool is_64bit = cpu.is_64bit();
    u64 args[10]{};
    if (is_64bit) {
        args[0] = cpu.gpr.rcx;
        args[1] = cpu.gpr.rdx;
        args[2] = cpu.gpr.r8;
        args[3] = cpu.gpr.r9;
        for (usize i = 4; i < 10; ++i) {
            u64 v = 0;
            (void)read_ptr(memory, cpu.sp() + 8 + i * 8, true, v);
            args[i] = v;
        }
    } else {
        for (usize i = 0; i < 10; ++i) {
            u32 v = 0;
            (void)read_u32(memory, static_cast<u32>(cpu.sp()) + 4 + 4 * static_cast<u32>(i), v);
            args[i] = v;
        }
    }
    if (l.pipe) (void)api_capture_pipe_begin(call, name, args, is_64bit, memory);
    bool hash_only = false;
    if (l.files && is_file_api(leaf) && capture::watched_handle(args[0])) {
        hash_only = true;  // a followed file's bytes: lengths and hashes only
    } else if (api_capture_list_matches(l.apis_hash, name)) {
        hash_only = true;
    } else if (!api_capture_list_matches(l.apis, name)) {
        return;
    }
    call.active = true;
    call.hash_only = hash_only;
    call.name = std::string(name);
    call.caller = std::move(caller);
    std::copy(std::begin(args), std::end(args), std::begin(call.args));
    call.pre = api_capture_format_inputs(name, call.args, hash_only, is_64bit, memory);
}

void api_capture_end(ApiCaptureCall& call, const cpu::CpuState& cpu, GuestMemory& memory,
                     u32 last_error) {
    if (call.pipe) {
        const bool pipe_64 = cpu.is_64bit();
        const u64 pipe_ret = pipe_64 ? cpu.gpr.rax : (cpu.gpr.rax & 0xffffffffull);
        (void)api_capture_pipe_end(call, pipe_ret, last_error, pipe_64, memory);
    }
    if (!call.active) return;
    call.active = false;
    const bool is_64bit = cpu.is_64bit();
    const u64 ret = is_64bit ? cpu.gpr.rax : (cpu.gpr.rax & 0xffffffffull);
    std::string line = call.name + " caller=" + call.caller + " args=";
    char buf[32];
    for (usize i = 0; i < 10; ++i) {
        std::snprintf(buf, sizeof buf, "%s%llx", i ? "," : "",
                      static_cast<unsigned long long>(call.args[i]));
        line += buf;
    }
    std::snprintf(buf, sizeof buf, " -> %llx gle=%u", static_cast<unsigned long long>(ret),
                  last_error);
    line += buf;
    std::string path;
    if (capture::watched_handle(call.args[0], &path)) line += " file=\"" + path + "\"";
    if (!call.pre.empty()) line += " in:" + call.pre;
    const std::string post =
        api_capture_format_outputs(call.name, call.args, ret, call.hash_only, is_64bit, memory);
    if (!post.empty()) line += " out:" + post;
    capture::write_line("apis", line);
    const std::string leaf = leaf_of(call.name);
    if ((leaf == "closehandle" || leaf == "ntclose") && (ret != 0) == (leaf == "closehandle")) {
        capture::unwatch_handle(call.args[0]);
    }
}

namespace {

void on_cpuid(u32 processor, u32 leaf, u32 subleaf, u32 eax, u32 ebx, u32 ecx, u32 edx) {
    static std::mutex mu;
    static std::set<std::tuple<u32, u32, u32, u32, u32, u32>> seen;
    {
        std::lock_guard<std::mutex> lk(mu);
        if (!seen.emplace(leaf, subleaf, eax, ebx, ecx, edx).second) return;
    }
    char line[160];
    std::snprintf(line, sizeof line,
                  "leaf=%08x sub=%08x -> %08x %08x %08x %08x cpu=%u", leaf, subleaf, eax, ebx,
                  ecx, edx, processor);
    capture::write_line("cpuid", line);
}

} // namespace

void api_capture_install_cpuid_observer() {
    if (capture::directory().empty()) return;
    const std::string v = capture::setting("cpuid");
    if (v.empty() || v == "0" || v == "off") return;
    cpu::ops::set_cpuid_observer(&on_cpuid);
}

} // namespace vitreo::diagnostics
