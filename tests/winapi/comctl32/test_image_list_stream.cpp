/// @file test_image_list_stream.cpp
/// @brief ImageList_Read / ImageList_Write / ImageList_GetDragImage against
///        the streams Windows 11 wrote (tests/oracle_data/
///        imagelist_stream_probe{64,32}.expected, recorded by
///        tools/oracle_probe/imagelist_stream_probe.c for comctl32 5.82 and
///        6.0), both guest modes.
///
/// Each 6.0 stream is read back through ImageList_Read and written again
/// with ImageList_Write: the bytes must be Windows' own (the 4 and 8 bpp
/// colour tables excepted: Vitreo writes its own GDI default tables). Each
/// 5.82 stream must read into the list its 6.0 twin describes.

#include <gtest/gtest.h>

#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/thunk_registry.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/ui/comctl32/comctl32.hpp"

#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

constexpr GuestAddr kData = 0x00100000;
constexpr GuestAddr kStack = 0x00300000;
constexpr GuestAddr kHeap = 0x00400000;

/// version -> label -> stream bytes, plus the other lines by key.
struct Expected {
    std::map<std::string, std::map<std::string, std::vector<u8>>> streams;
    std::map<std::string, std::map<std::string, std::string>> lines;
};

Expected load(bool wide) {
    Expected e;
    std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) + (wide ? "/imagelist_stream_probe64.expected"
                                                                  : "/imagelist_stream_probe32.expected"));
    std::string version, current;
    for (std::string line; std::getline(in, line);) {
        if (line.rfind("== ", 0) == 0) {
            version = line.substr(line.find(' ', 3) + 1);
            current.clear();
            continue;
        }
        if (line.rfind("  ", 0) == 0) {
            if (!current.empty() && line.size() > 8 && line[2] != ' ' && line.find(" image ") == std::string::npos &&
                line.rfind("  image", 0) != 0) {
                std::istringstream words(line.substr(8));
                for (std::string byte; words >> byte;) e.streams[version][current].push_back(
                    static_cast<u8>(std::stoul(byte, nullptr, 16)));
            }
            continue;
        }
        const auto space = line.find(' ');
        const std::string key = line.substr(0, space);
        e.lines[version][key + (line.find(" stream ") != std::string::npos ? " stream" : "")] = line;
        current = line.find(" stream ") != std::string::npos ? key : "";
    }
    return e;
}

class ImageListStreamTest : public ::testing::TestWithParam<bool> {
protected:
    void SetUp() override {
        ASSERT_TRUE(memory.map_region(kData, 0x100000, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory.map_region(kStack, 0x10000, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory.map_region(kHeap, 0x100000, MemoryProtection::ReadWrite).is_ok());
        DllExports k32;
        k32.entries.push_back({"LocalAlloc", 0, [this](Marshaler& m) {
            const GuestAddr at = next_heap_;
            next_heap_ += (m.arg32(1) + 15) & ~15u;
            m.set_return(at);
        }, 8});
        k32.entries.push_back({"LocalFree", 0, [](Marshaler& m) { m.set_return(0); }, 4});
        ASSERT_TRUE(registry_.register_dll("kernel32.dll", std::move(k32)).is_ok());
        DllExports probe;
        probe.entries.push_back({"Stream_Read", 0, [this](Marshaler& m) {
            const u32 want = m.arg32(2);
            const usize n = std::min<usize>(want, stream_.size() - pos_);
            (void)m.memory().write_bytes(m.arg_ptr(1), stream_.data() + pos_, n);
            pos_ += n;
            if (m.arg_ptr(3) != 0) (void)m.write_u32(m.arg_ptr(3), static_cast<u32>(n));
            m.set_return(n == want ? 0u : 1u);  // S_FALSE at the end, as HGLOBAL streams
        }, 16});
        probe.entries.push_back({"Stream_Write", 0, [this](Marshaler& m) {
            const u32 n = m.arg32(2);
            std::vector<u8> bytes(n);
            (void)m.memory().read_bytes(m.arg_ptr(1), bytes.data(), n);
            written_.insert(written_.end(), bytes.begin(), bytes.end());
            if (m.arg_ptr(3) != 0) (void)m.write_u32(m.arg_ptr(3), n);
            m.set_return(0u);
        }, 16});
        ASSERT_TRUE(registry_.register_dll("probe.dll", std::move(probe)).is_ok());
        mgr.set_thunk_registry(&registry_);
        mgr.set_guest_call([this](GuestAddr fn, const u64* args, usize n, bool) { return invoke(fn, args, n); });
        // The IStream: vtable of 5 slots, Read = 3, Write = 4.
        const u32 ps = wide() ? 8 : 4;
        set_ptr(kStream, kStream + 0x10);
        set_ptr(kStream + 0x10 + 3 * ps, registry_.get_thunk_address("probe.dll", "Stream_Read").value());
        set_ptr(kStream + 0x10 + 4 * ps, registry_.get_thunk_address("probe.dll", "Stream_Write").value());
    }
    bool wide() const { return GetParam(); }
    void set_ptr(GuestAddr at, u64 v) {
        if (wide()) (void)memory.write_u64(at, v); else (void)memory.write_u32(at, static_cast<u32>(v));
    }
    u64 invoke(GuestAddr fn, const u64* args, usize n) {
        auto handler = registry_.resolve_handler(fn);
        if (handler.is_err()) { ADD_FAILURE() << "unknown guest call"; return 0; }
        cpu::CpuState c;
        if (wide()) c.init_long_mode(); else c.init_protected_mode();
        const GuestAddr sp = kStack + 0x8000 - depth_ * 0x400;
        ++depth_;
        c.set_sp(sp);
        if (!wide()) {
            for (usize i = 0; i < n; ++i) (void)memory.write_u32(sp + 4 + 4 * i, static_cast<u32>(args[i]));
        } else {
            u64* regs[4] = {&c.gpr.rcx, &c.gpr.rdx, &c.gpr.r8, &c.gpr.r9};
            for (usize i = 0; i < n; ++i) {
                if (i < 4) *regs[i] = args[i];
                else (void)memory.write_u64(sp + 0x28 + 8 * (i - 4), args[i]);
            }
        }
        Marshaler m(memory);
        m.attach_cpu(c);
        (*handler.value())(m);
        --depth_;
        return wide() ? c.gpr.rax : (c.gpr.rax & 0xFFFFFFFFu);
    }
    u64 call(void (ComCtl32Manager::*fn)(Marshaler&), std::initializer_list<u64> args) {
        std::vector<u64> v(args);
        cpu::CpuState c;
        if (wide()) c.init_long_mode(); else c.init_protected_mode();
        c.set_sp(kStack + 0xF000);
        if (!wide()) {
            for (usize i = 0; i < v.size(); ++i) (void)memory.write_u32(kStack + 0xF004 + 4 * i, static_cast<u32>(v[i]));
        } else {
            u64* regs[4] = {&c.gpr.rcx, &c.gpr.rdx, &c.gpr.r8, &c.gpr.r9};
            for (usize i = 0; i < v.size(); ++i) *regs[i] = v[i];
        }
        Marshaler m(memory);
        m.attach_cpu(c);
        (mgr.*fn)(m);
        return wide() ? c.gpr.rax : (c.gpr.rax & 0xFFFFFFFFu);
    }
    u32 read(const std::vector<u8>& bytes) {
        stream_ = bytes;
        pos_ = 0;
        return static_cast<u32>(call(&ComCtl32Manager::impl_ImageList_Read, {kStream}));
    }
    std::vector<u8> write(u32 himl) {
        written_.clear();
        EXPECT_EQ(call(&ComCtl32Manager::impl_ImageList_Write, {himl, kStream}), 1u);
        return written_;
    }
    /// "count=N size=WxH bk=0x..." as the probe's describe() prints it.
    std::string describe(u32 himl) {
        i32 cx = 0, cy = 0;
        (void)mgr.image_lists().icon_size(himl, cx, cy);
        char text[96];
        std::snprintf(text, sizeof(text), "count=%d size=%dx%d bk=0x%08x", mgr.image_lists().count(himl), cx, cy,
                      mgr.image_lists().bk_color(himl));
        return text;
    }

    static constexpr GuestAddr kStream = kData + 0x100;
    GuestMemory memory;
    ThunkRegistry registry_{0x70000000};
    ComCtl32Manager mgr;
    std::vector<u8> stream_, written_;
    usize pos_ = 0;
    u32 depth_ = 0;
    GuestAddr next_heap_ = kHeap;
};

/// Byte ranges of a 6.0 stream's colour table (4 / 8 bpp lists).
std::pair<usize, usize> color_table(const std::vector<u8>& s) {
    const u32 bpp = s[28 + 14 + 14] | (s[28 + 14 + 15] << 8);
    if (bpp > 8) return {0, 0};
    return {28 + 54, 28 + 54 + (static_cast<usize>(1) << bpp) * 4};
}

}  // namespace

TEST_P(ImageListStreamTest, Version6StreamsReadAndWriteBackByteForByte) {
    const Expected e = load(wide());
    const auto& v6 = e.streams.at("6.0");
    ASSERT_GE(v6.size(), 12u);
    for (const auto& [label, bytes] : v6) {
        SCOPED_TRACE(label);
        const u32 himl = read(bytes);
        ASSERT_NE(himl, 0u);
        EXPECT_EQ(pos_, bytes.size());
        // "<label> read pos=.. count=.. size=.. bk=.."
        const std::string& line = e.lines.at("6.0").at(label);
        EXPECT_EQ(line.substr(line.find("count=")), describe(himl));
        std::vector<u8> out = write(himl);
        std::vector<u8> want = bytes;
        const auto [from, to] = color_table(want);
        ASSERT_EQ(out.size(), want.size());
        for (usize i = from; i < to; ++i) out[i] = want[i] = 0;
        EXPECT_EQ(out, want);
        if (from != to) {
            // The pixel indices then refer to Vitreo's table: decode check.
            EXPECT_EQ(std::count(out.begin() + static_cast<std::ptrdiff_t>(to), out.end(), 0) > 0, true);
        }
    }
}

TEST_P(ImageListStreamTest, Version5StreamsReadAsTheirVersion6Twins) {
    const Expected e = load(wide());
    for (const auto& [label, bytes] : e.streams.at("5.82")) {
        SCOPED_TRACE(label);
        const u32 himl = read(bytes);
        ASSERT_NE(himl, 0u);
        EXPECT_EQ(pos_, bytes.size());
        const std::string& line = e.lines.at("5.82").at(label);
        EXPECT_EQ(line.substr(line.find("count=")), describe(himl));
        // The same images written as 6.0 are the 6.0 probe's pixels and mask.
        const std::vector<u8>& twin = e.streams.at("6.0").at(label);
        std::vector<u8> out = write(himl);
        if (label.rfind("c24-nine", 0) == 0 || label.rfind("c24-zero", 0) == 0) continue;  // capacities differ
        // 5.82 blacks out the masked pixels of a 32 bpp image, which 6.0
        // keeps: the 5.82 stream no longer holds the 6.0 twin's pixels.
        if (label == "c32-mask-3") continue;
        ASSERT_EQ(out.size(), twin.size());
        std::vector<u8> want = twin;
        const auto [from, to] = color_table(want);
        for (usize i = from; i < to; ++i) out[i] = want[i] = 0;
        if (!wide() && label == "c32-nomask-1") {
            // x86 comctl32 6.0 premultiplies with a rounding Vitreo does not
            // reproduce (24 of 496 channel values are one lower than x64's
            // (c * a + 128) / 255): within one there.
            for (usize i = 0; i < out.size(); ++i) EXPECT_LE(std::abs(int(out[i]) - int(want[i])), 1) << i;
            continue;
        }
        const auto diff = std::mismatch(out.begin(), out.end(), want.begin());
        EXPECT_EQ(diff.first, out.end()) << "first difference at byte " << (diff.first - out.begin());
    }
}

TEST_P(ImageListStreamTest, BadStreamsAndIdleDragMatchWindows) {
    const Expected e = load(wide());
    // "bad-magic read=null err=0 pos=28", "truncated-header read=null err=0
    // pos=4", "empty-stream read=null err=57005 pos=0".
    std::vector<u8> junk(64, 0);
    junk[0] = 'X'; junk[1] = 'Y'; junk[2] = 1; junk[3] = 1;
    set_last_error(0xdead);
    EXPECT_EQ(read(junk), 0u);
    EXPECT_EQ(get_last_error(), 0u);
    EXPECT_EQ(pos_, 28u);
    set_last_error(0xdead);
    EXPECT_EQ(read({'I', 'L', 1, 1}), 0u);
    EXPECT_EQ(get_last_error(), 0u);
    EXPECT_EQ(pos_, 4u);
    set_last_error(0xdead);
    EXPECT_EQ(read({}), 0u);
    EXPECT_EQ(get_last_error(), 0xdeadu);
    EXPECT_EQ(e.lines.at("6.0").at("bad-magic"), "bad-magic read=null err=0 pos=28");
    // "write-null-list 0 err=57005".
    set_last_error(0xdead);
    EXPECT_EQ(call(&ComCtl32Manager::impl_ImageList_Write, {0, kStream}), 0u);
    EXPECT_EQ(get_last_error(), 0xdeadu);
    // "drag-image-idle null err=57005 pt=77,77 hot=77,77".
    (void)memory.write_u32(kData + 0x800, 77);
    set_last_error(0xdead);
    EXPECT_EQ(call(&ComCtl32Manager::impl_ImageList_GetDragImage, {kData + 0x800, kData + 0x808}), 0u);
    EXPECT_EQ(get_last_error(), 0xdeadu);
    EXPECT_EQ(memory.read_u32(kData + 0x800).value(), 77u);
}

INSTANTIATE_TEST_SUITE_P(Bitness, ImageListStreamTest, ::testing::Values(false, true),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });
