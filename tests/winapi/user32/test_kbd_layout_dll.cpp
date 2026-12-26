// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_kbd_layout_dll.cpp
/// @brief KBDUS.DLL's KBDTABLES against Windows' (tests/oracle_data/
///        kbd_layout_probe{32,64}.expected, read from the real DLL) and
///        against Vitreo's own MapVirtualKeyEx / ToUnicodeEx / VkKeyScanEx
///        tables (kbd_layout.hpp), which must agree with it.

#include <gtest/gtest.h>
#include <vitreo/common.hpp>
#include "winapi/user32/windows/kbd_layout_dll.hpp"
#include "winapi/user32/windows/kbd_layout.hpp"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

constexpr u64 kBase = 0x100000;

struct Tables {
    std::vector<u8> bytes;
    u64 t = 0;
    u64 rd(u64 a, u32 n) const {
        u64 v = 0;
        std::memcpy(&v, bytes.data() + (a - kBase), n);
        return v;
    }
    std::string wstr(u64 a) const {
        std::string s = "\"";
        for (u16 c; (c = static_cast<u16>(rd(a, 2))) != 0; a += 2) {
            char buf[8];
            if (c >= 0x20 && c < 0x7f && c != '"') s.push_back(static_cast<char>(c));
            else { std::snprintf(buf, sizeof buf, "\\u%04x", c); s += buf; }
        }
        return s + "\"";
    }
};

Tables build() {
    Tables t;
    u64 off = 0;
    t.bytes = winapi::kbd_dll::build_us_tables(kBase, off);
    t.t = kBase + off;
    return t;
}

/// The probe's dump_tables, over the generated block (8-byte pointers).
std::vector<std::string> dump(const Tables& x) {
    std::vector<std::string> out;
    char line[512];
    const u64 t = x.t;
    out.push_back("KBDTABLES ptr=8 offsets mod=0 vkw=8 dead=16 names=24 ext=32 deadnames=40 vsc=48 max=56 e0=64 "
                  "e1=72 flags=80 lgmax=84 cblg=85 lig=88 type=96 subtype=100");
    std::snprintf(line, sizeof line, " fLocaleFlags=%08llx nLgMax=%llu cbLgEntry=%llu dwType=%llu dwSubType=%llu bMaxVSCtoVK=%llu",
                  (unsigned long long)x.rd(t + 80, 4), (unsigned long long)x.rd(t + 84, 1),
                  (unsigned long long)x.rd(t + 85, 1), (unsigned long long)x.rd(t + 96, 4),
                  (unsigned long long)x.rd(t + 100, 4), (unsigned long long)x.rd(t + 56, 1));
    out.push_back(line);
    const u64 mod = x.rd(t, 8);
    const u64 maxbits = x.rd(mod + 8, 2);
    std::string s = " modifiers wMaxModBits=" + std::to_string(maxbits) + " ModNumber=";
    for (u64 i = 0; i <= maxbits; ++i) s += std::to_string(x.rd(mod + 10 + i, 1)) + " ";
    out.push_back(s);
    s = " vk_to_bit:";
    for (u64 e = x.rd(mod, 8); x.rd(e, 1); e += 2) {
        std::snprintf(line, sizeof line, " %02llx=%llu", (unsigned long long)x.rd(e, 1), (unsigned long long)x.rd(e + 1, 1));
        s += line;
    }
    out.push_back(s);
    const u64 tab = x.rd(t + 8, 8);
    for (u64 ti = 0; x.rd(tab + ti * 16, 8); ++ti) {
        const u64 n = x.rd(tab + ti * 16 + 8, 1), cb = x.rd(tab + ti * 16 + 9, 1);
        out.push_back(" table " + std::to_string(ti) + " n=" + std::to_string(n) + " cb=" + std::to_string(cb));
        for (u64 e = x.rd(tab + ti * 16, 8); x.rd(e, 1); e += cb) {
            std::snprintf(line, sizeof line, "  vk=%02llx attr=%02llx", (unsigned long long)x.rd(e, 1),
                          (unsigned long long)x.rd(e + 1, 1));
            s = line;
            for (u64 k = 0; k < n; ++k) {
                std::snprintf(line, sizeof line, " %04llx", (unsigned long long)x.rd(e + 2 + 2 * k, 2));
                s += line;
            }
            out.push_back(s);
        }
    }
    out.push_back(x.rd(t + 16, 8) ? " deadkeys:" : " deadkeys: none");
    const char* names[2] = {" names:", " names_ext:"};
    for (int w = 0; w < 2; ++w) {
        out.push_back(names[w]);
        for (u64 e = x.rd(t + 24 + 8 * w, 8); e && x.rd(e + 8, 8); e += 16) {
            std::snprintf(line, sizeof line, "  %02llx ", (unsigned long long)x.rd(e, 1));
            out.push_back(line + x.wstr(x.rd(e + 8, 8)));
        }
    }
    out.push_back(x.rd(t + 40, 8) ? " names_dead:" : " names_dead: none");
    s = " vsc_to_vk:";
    for (u64 i = 0; i < x.rd(t + 56, 1); ++i) {
        std::snprintf(line, sizeof line, " %04llx", (unsigned long long)x.rd(x.rd(t + 48, 8) + 2 * i, 2));
        s += line;
    }
    out.push_back(s);
    const char* ev[2] = {" vsc_vk_e0:", " vsc_vk_e1:"};
    for (int w = 0; w < 2; ++w) {
        s = ev[w];
        for (u64 e = x.rd(t + 64 + 8 * w, 8); x.rd(e, 1); e += 4) {
            std::snprintf(line, sizeof line, " %02llx=%04llx", (unsigned long long)x.rd(e, 1), (unsigned long long)x.rd(e + 2, 2));
            s += line;
        }
        out.push_back(s);
    }
    out.push_back(x.rd(t + 88, 8) ? " ligatures: present" : " ligatures: none");
    return out;
}

std::vector<std::string> expected(const char* bits) {
    std::string path = __FILE__;
    path = path.substr(0, path.rfind("/winapi/user32/")) + "/oracle_data/kbd_layout_probe" + bits + ".expected";
    std::ifstream in(path);
    std::vector<std::string> lines;
    bool on = false;
    for (std::string l; std::getline(in, l);) {
        if (l.rfind("KBDTABLES", 0) == 0) on = true;
        if (on) lines.push_back(l);
    }
    return lines;
}

}  // namespace

TEST(KbdLayoutDll, TablesMatchWindowsKbdusBothBitnesses) {
    const auto ours = dump(build());
    for (const char* bits : {"64", "32"}) {
        SCOPED_TRACE(bits);
        const auto theirs = expected(bits);
        ASSERT_FALSE(theirs.empty());
        ASSERT_EQ(ours.size(), theirs.size());
        for (usize i = 0; i < ours.size(); ++i) EXPECT_EQ(ours[i], theirs[i]) << "line " << i;
    }
}

TEST(KbdLayoutDll, ExportsOnlyKbdLayerDescriptorAtOrdinal1) {
    const auto exports = winapi::kbd_dll::create_kbdus_thunks();
    ASSERT_EQ(exports.entries.size(), 1u);
    EXPECT_EQ(exports.entries[0].name, "KbdLayerDescriptor");
    EXPECT_EQ(exports.entries[0].ordinal, 1);
}

// The tables and Vitreo's own MapVirtualKeyEx / ToUnicodeEx / VkKeyScanEx
// answers (kbd_layout.hpp) describe the same layout.
TEST(KbdLayoutDll, TablesAgreeWithToUnicodeAndMapVirtualKey) {
    const Tables x = build();
    const u64 t = x.t;
    // VK_TO_WCHARS: modification number 0 none, 1 Shift, 2 Ctrl, 3 Shift+Ctrl.
    const u32 mods[4] = {0, kbd_us::kShift, kbd_us::kCtrl, kbd_us::kShift | kbd_us::kCtrl};
    const u64 tab = x.rd(t + 8, 8);
    usize checked = 0;
    for (u64 ti = 0; x.rd(tab + ti * 16, 8); ++ti) {
        const u64 n = x.rd(tab + ti * 16 + 8, 1), cb = x.rd(tab + ti * 16 + 9, 1);
        for (u64 e = x.rd(tab + ti * 16, 8); x.rd(e, 1); e += cb) {
            const u32 vk = static_cast<u32>(x.rd(e, 1));
            for (u64 k = 0; k < 4; ++k) {
                const u16 wch = k < n ? static_cast<u16>(x.rd(e + 2 + 2 * k, 2)) : 0xF000;
                const auto* row = kbd_us::to_unicode(vk, mods[k]);
                SCOPED_TRACE(::testing::Message() << "vk " << vk << " mod " << k);
                if (wch == 0xF000 && k >= 2 && vk >= 'A' && vk <= 'Z') {
                    // ToUnicodeEx synthesizes Ctrl+letter as the C0 control
                    // character (letter - 0x40); the tables carry none.
                    ASSERT_NE(row, nullptr);
                    EXPECT_EQ(row->units[0], vk - 0x40u);
                } else if (wch == 0xF000) {  // WCH_NONE: types nothing
                    EXPECT_TRUE(row == nullptr || row->ret == 0);
                } else {
                    ASSERT_NE(row, nullptr);
                    EXPECT_EQ(row->ret, 1);
                    EXPECT_EQ(row->units[0], wch);
                }
                ++checked;
            }
            // CAPLOK: Caps Lock types the shifted character.
            if ((x.rd(e + 1, 1) & 1) != 0) {
                const auto* caps = kbd_us::to_unicode(vk, kbd_us::kCaps);
                ASSERT_NE(caps, nullptr);
                EXPECT_EQ(caps->units[0], static_cast<u16>(x.rd(e + 4, 2)));
            }
            // VkKeyScanEx names a key and shift state the tables type the
            // character with.
            const u16 base = static_cast<u16>(x.rd(e + 2, 2));
            if (base >= 0x20 && base < 0x7F) {
                const u16 scan = kbd_us::vk_key_scan(base);
                ASSERT_NE(scan, 0xFFFFu) << "ch " << base;
                const u32 svk = scan & 0xFF, shift = (scan >> 8) & 0x3;  // 1 Shift, 2 Ctrl
                bool found = false;
                for (u64 tj = 0; x.rd(tab + tj * 16, 8) && !found; ++tj) {
                    const u64 nj = x.rd(tab + tj * 16 + 8, 1), cbj = x.rd(tab + tj * 16 + 9, 1);
                    for (u64 f = x.rd(tab + tj * 16, 8); x.rd(f, 1); f += cbj) {
                        if (x.rd(f, 1) == svk && shift < nj && x.rd(f + 2 + 2 * shift, 2) == base) found = true;
                    }
                }
                EXPECT_TRUE(found) << "ch " << base << " scan " << scan;
            }
        }
    }
    EXPECT_GT(checked, 200u);
    // pusVSCtoVK: MAPVK_VSC_TO_VK_EX (type 3) is the table's VK without the
    // KBDEXT / KBDMULTIVK / KBDSPECIAL / KBDNUMPAD flags.
    const u64 vsc = x.rd(t + 48, 8);
    for (u32 code = 1; code < x.rd(t + 56, 1); ++code) {
        const u32 vk = static_cast<u32>(x.rd(vsc + 2 * code, 2)) & 0xFF;
        u32 mapped = 0;
        ASSERT_TRUE(kbd_us::map_virtual_key(code, 3, mapped));
        EXPECT_EQ(mapped, vk == 0xFF ? 0u : vk) << "scan " << code;
    }
    // E0 table: MAPVK_VSC_TO_VK_EX of 0xE0xx.
    for (u64 e = x.rd(t + 64, 8); x.rd(e, 1); e += 4) {
        u32 mapped = 0;
        ASSERT_TRUE(kbd_us::map_virtual_key(0xE000u | static_cast<u32>(x.rd(e, 1)), 3, mapped));
        EXPECT_EQ(mapped, static_cast<u32>(x.rd(e + 2, 2)) & 0xFF) << "E0 " << x.rd(e, 1);
    }
}
