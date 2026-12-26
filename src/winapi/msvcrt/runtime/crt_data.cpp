// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

#include "crt_data.hpp"
#include "crt_init.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/system/ntdll/nls/codepage_convert.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include <algorithm>
#include <string>
#include <vector>

namespace vitreo::winapi::inline msvcrt {

u16 CrtDataBlock::ctype_bits(u8 ch) noexcept {
    // The "C" locale table. Bytes >= 0x80 classify as nothing, matching the
    // CRT's single-byte default locale.
    if (ch == '\t') return CT_SPACE | CT_CONTROL;
    if (ch >= '\n' && ch <= '\r') return CT_SPACE | CT_CONTROL;
    if (ch == ' ') return CT_SPACE | CT_BLANK;
    if (ch < 0x20 || ch == 0x7F) return CT_CONTROL;
    if (ch >= '0' && ch <= '9') return CT_DIGIT | CT_HEX;
    if (ch >= 'A' && ch <= 'F') return CT_UPPER | CT_HEX;
    if (ch >= 'G' && ch <= 'Z') return CT_UPPER;
    if (ch >= 'a' && ch <= 'f') return CT_LOWER | CT_HEX;
    if (ch >= 'g' && ch <= 'z') return CT_LOWER;
    if (ch < 0x7F) return CT_PUNCT;
    return 0;
}

u8 CrtDataBlock::mbctype_bits(u8 ch) noexcept {
    u16 wide = 0;
    const auto decoded = codepage::multi_byte_to_wide(
        codepage::kCpAcp, 0, &ch, 1, &wide, 1);
    if (!decoded.ok() || decoded.count != 1) return 0;
    const u16 flags = codepage::ctype1_flags(wide);
    constexpr u16 C1_UPPER = 0x0001;
    constexpr u16 C1_LOWER = 0x0002;
    if ((flags & C1_UPPER) != 0) return MB_SBUP;
    if ((flags & C1_LOWER) != 0) return MB_SBLOW;
    return 0;
}

bool CrtDataBlock::initialize(GuestMemory& memory, u64 base, std::string_view cmdline) {
    // The process environment owns the original Unicode command line. A/W
    // CRT cells are separate writable variables; ACP conversion must not
    // destroy characters that the wide form can represent.
    const std::string_view original = cmdline.empty() ? "program.exe" : cmdline;
    m_command_line = utf8_to_acp(original);
    const auto wide = utf8_to_utf16(original);
    m_wide_command_line.assign(wide.begin(), wide.end());
    const usize cmd_len = m_command_line.size() + 1;
    const usize wide_bytes = (wide.size() + 1) * sizeof(u16);

    // Preserve the inline slots for ordinary command lines. Longer strings
    // use appended process-lifetime backing instead of truncating at argv or
    // the fixed wide-string slot. Neither string may overlap CRT variables.
    usize extent = REGION_SIZE;
    u64 narrow_offset = CMDLINE_STR_OFFSET;
    if (cmd_len > ARGV_TABLE_OFFSET - CMDLINE_STR_OFFSET) {
        narrow_offset = extent;
        extent += cmd_len;
    }
    u64 wide_offset = WCMDLINE_STR_OFFSET;
    if (wide_bytes > WCMDLINE_STR_END - WCMDLINE_STR_OFFSET) {
        extent = (extent + sizeof(u16) - 1) & ~(sizeof(u16) - 1);
        wide_offset = extent;
        extent += wide_bytes;
    }
    const usize mapped_bytes =
        (extent + GUEST_PAGE_SIZE - 1) & ~(GUEST_PAGE_SIZE - 1);
    auto result = memory.map_region(base, mapped_bytes,
                                     MemoryProtection::ReadWrite);
    if (result.is_err()) {
        return false;
    }

    // Initialize _commode = 0 (commit mode)
    (void)memory.write_u32(base + COMMODE_OFFSET, 0);
    // Initialize _fmode = 0 (text mode)
    (void)memory.write_u32(base + FMODE_OFFSET, 0);
    // Initialize _adjust_fdiv = 0 (no FDIV bug workaround)
    (void)memory.write_u32(base + ADJUST_FDIV_OFFSET, 0);

    // Initialize _acmdln -- write command line string at CMDLINE_STR_OFFSET,
    // then store its guest address at ACMDLN_OFFSET.
    const char* cmd_src = m_command_line.data();
    for (usize i = 0; i < cmd_len; ++i) {
        (void)memory.write_u8(base + narrow_offset + i,
                              static_cast<u8>(i < cmd_len - 1 ? cmd_src[i] : '\0'));
    }
    if (m_guest_64bit) {
        (void)memory.write_u64(base + ACMDLN64_OFFSET, base + narrow_offset);
    } else {
        (void)memory.write_u32(base + ACMDLN_OFFSET,
                              static_cast<u32>(base + narrow_offset));
    }

    // Build __argv / __argc from the same command line. Tokenize a working
    // copy so _acmdln keeps the original unbroken string. Supports basic
    // double-quoted arguments (Windows CommandLineToArgvW subset).
    std::vector<std::string> args;
    {
        std::string working(cmd_src, cmd_len > 0 ? cmd_len - 1 : 0);
        std::string current;
        bool in_quote = false;
        auto flush = [&]() {
            if (!current.empty()) {
                args.push_back(current);
                current.clear();
            }
        };
        for (char ch : working) {
            if (ch == '"') {
                in_quote = !in_quote;
                continue;
            }
            if (!in_quote && (ch == ' ' || ch == '\t')) {
                flush();
                continue;
            }
            current.push_back(ch);
        }
        flush();
        if (args.empty()) args.emplace_back("program.exe");
    }

    // Leave room for the null terminator slot in the argv table.
    constexpr usize max_argv =
        static_cast<usize>((ACRT_IOB_OFFSET - ARGV_TABLE_OFFSET) / 4) - 1;
    if (args.size() > max_argv) args.resize(max_argv);

    usize string_cursor = CMDLINE_STR_OFFSET + cmd_len;
    // Align string storage for the per-arg copies.
    string_cursor = (string_cursor + 3u) & ~usize{3};

    std::vector<u64> arg_addrs;
    arg_addrs.reserve(args.size());
    for (const auto& arg : args) {
        const usize need = arg.size() + 1;
        if (string_cursor + need > ARGV_TABLE_OFFSET) break;
        const u64 addr = base + string_cursor;
        for (usize i = 0; i < arg.size(); ++i) {
            (void)memory.write_u8(base + string_cursor + i,
                                  static_cast<u8>(arg[i]));
        }
        (void)memory.write_u8(base + string_cursor + arg.size(), 0);
        arg_addrs.push_back(addr);
        string_cursor += need;
    }
    if (arg_addrs.empty()) {
        // Fall back to pointing argv[0] at the _acmdln string.
        arg_addrs.push_back(base + narrow_offset);
    }

    // `char** __argv` holds pointer-width entries: 4-byte ones in the x86
    // table, 8-byte ones in the x64 table (a 4-byte table read by an x64
    // guest pairs two string pointers into one bogus address).
    if (m_guest_64bit) {
        for (usize i = 0; i < arg_addrs.size(); ++i) {
            (void)memory.write_u64(base + ARGV64_TABLE_OFFSET + i * 8, arg_addrs[i]);
        }
        (void)memory.write_u64(base + ARGV64_TABLE_OFFSET + arg_addrs.size() * 8, 0);
        (void)memory.write_u64(base + ARGV_VAR_OFFSET, base + ARGV64_TABLE_OFFSET);
    } else {
        for (usize i = 0; i < arg_addrs.size(); ++i) {
            (void)memory.write_u32(base + ARGV_TABLE_OFFSET + i * 4,
                                   static_cast<u32>(arg_addrs[i]));
        }
        (void)memory.write_u32(
            base + ARGV_TABLE_OFFSET + arg_addrs.size() * 4, 0);
        (void)memory.write_u32(base + ARGV_VAR_OFFSET,
                               static_cast<u32>(base + ARGV_TABLE_OFFSET));
    }
    (void)memory.write_u32(base + ARGC_OFFSET,
                           static_cast<u32>(arg_addrs.size()));

    // Modern UCRT FILE is opaque to callers. The backing cells exposed by
    // _get_stream_buffer_pointers start empty, which models unbuffered streams.
    for (u32 index = 0; index < ACRT_STREAM_COUNT; ++index) {
        const u64 stream = base + ACRT_IOB_OFFSET + index * ACRT_FILE_SIZE;
        (void)memory.write_u64(stream + ACRT_PTR_OFFSET, 0);
        (void)memory.write_u32(stream + ACRT_COUNT_OFFSET, 0);
        (void)memory.write_u64(stream + ACRT_BASE_OFFSET, 0);
    }

    // Legacy msvcrt `FILE _iob[3]`. The struct is public in older CRT headers:
    //   char* _ptr; int _cnt; char* _base; int _flag;
    //   int _file; int _charbuf; int _bufsiz; char* _tmpfname;
    // Only _file and _flag are meaningful to a guest that hands the FILE*
    // straight back to the CRT; the buffer cells stay null (unbuffered).
    constexpr u32 IOREAD  = 0x0001;
    constexpr u32 IOWRT   = 0x0002;
    for (u32 index = 0; index < ACRT_STREAM_COUNT; ++index) {
        const u64 file = base + IOB_OFFSET + index * LEGACY_FILE_SIZE;
        for (u64 off = 0; off < LEGACY_FILE_SIZE; off += 4) {
            (void)memory.write_u32(file + off, 0);
        }
        (void)memory.write_u32(file + 12, index == 0 ? IOREAD : IOWRT);
        (void)memory.write_u32(file + 16, index);
    }
    // The x64 `_iob`: char* _ptr; int _cnt; char* _base; int _flag;
    // int _file; int _charbuf; int _bufsiz; char* _tmpfname.
    for (u32 index = 0; index < ACRT_STREAM_COUNT; ++index) {
        const u64 file = base + IOB64_OFFSET + index * LEGACY_FILE_SIZE64;
        for (u64 off = 0; off < LEGACY_FILE_SIZE64; off += 8) {
            (void)memory.write_u64(file + off, 0);
        }
        (void)memory.write_u32(file + LEGACY64_FLAG_OFFSET,
                               index == 0 ? IOREAD : IOWRT);
        (void)memory.write_u32(file + LEGACY64_FILE_OFFSET, index);
    }

    // ctype table + the `_pctype` pointer variable that indexes into it.
    for (u64 slot = 0; slot < CTYPE_TOTAL_SLOTS; ++slot) {
        const u16 bits = slot < CTYPE_NEGATIVE_SLOTS
                             ? 0
                             : ctype_bits(static_cast<u8>(
                                   slot - CTYPE_NEGATIVE_SLOTS));
        (void)memory.write_u16(base + CTYPE_TABLE_OFFSET + slot * 2, bits);
    }
    (void)memory.write_u32(
        base + PCTYPE_PTR_OFFSET,
        static_cast<u32>(base + CTYPE_TABLE_OFFSET + CTYPE_NEGATIVE_SLOTS * 2));
    // Single-byte "C" locale.
    (void)memory.write_u32(base + MB_CUR_MAX_OFFSET, 1);

    // _mbctype from the ANSI code page, and the "C" locale's VC6 globals.
    (void)memory.write_u8(base + MBCTYPE_OFFSET, 0);
    for (u32 ch = 0; ch < 256; ++ch) {
        (void)memory.write_u8(base + MBCTYPE_OFFSET + 1 + ch,
                              mbctype_bits(static_cast<u8>(ch)));
    }
    (void)memory.write_u32(base + LC_CODEPAGE_OFFSET, 0);
    (void)memory.write_u32(base + LC_COLLATE_CP_OFFSET, 0);
    for (u64 i = 0; i < LC_HANDLE_COUNT; ++i) {
        (void)memory.write_u32(base + LC_HANDLE_OFFSET + i * 4, 0);
    }
    (void)memory.write_u32(base + SETLC_ACTIVE_OFFSET, 0);
    (void)memory.write_u32(base + UNGUARDED_READLC_ACTIVE_OFFSET, 0);

    // _HUGE / HUGE_VAL -- IEEE-754 positive infinity (MSVC exports the double).
    constexpr u64 huge_bits = 0x7FF0000000000000ull;
    (void)memory.write_u64(base + HUGE_OFFSET, huge_bits);

    // _wcmdln uses the original UTF-16, including surrogate pairs, rather
    // than widening an already lossy narrow command line.
    for (usize i = 0; i < wide.size(); ++i) {
        (void)memory.write_u16(base + wide_offset + i * sizeof(u16), wide[i]);
    }
    (void)memory.write_u16(base + wide_offset + wide.size() * sizeof(u16), 0);
    if (m_guest_64bit) {
        (void)memory.write_u64(base + WCMDLN_OFFSET, base + wide_offset);
    } else {
        (void)memory.write_u32(base + WCMDLN_OFFSET,
                              static_cast<u32>(base + wide_offset));
    }
    (void)memory.write_u16(base + EMPTY_WSTRING_OFFSET, 0);
    (void)memory.write_u64(base + PGMPTR_OFFSET, 0);    // NULL until argv is configured
    (void)memory.write_u64(base + WPGMPTR_OFFSET, 0);

    // `ioinfo* __pioinfo[64]`: array 0 exists from start-up, the others are
    // NULL until a descriptor needs them; `ioinfo __badioinfo` is osfhnd -1,
    // osfile FTEXT (0x80), pipech LF, the rest zero (msvcrt_ioinfo_probe).
    {
        const u64 slot = m_guest_64bit ? 8 : 4;
        const u64 size = ioinfo_size(m_guest_64bit);
        for (u32 i = 0; i < IOINFO_ARRAYS; ++i) {
            const u64 value = i == 0 ? base + IOINFO0_OFFSET : 0;
            if (m_guest_64bit) (void)memory.write_u64(base + PIOINFO_OFFSET + i * slot, value);
            else (void)memory.write_u32(base + PIOINFO_OFFSET + i * slot, static_cast<u32>(value));
        }
        for (u32 i = 0; i < IOINFO_ARRAY_ELTS; ++i) {
            write_closed_ioinfo(memory, base + IOINFO0_OFFSET + i * size, m_guest_64bit, true);
        }
        for (u64 k = 0; k < size; ++k) (void)memory.write_u8(base + BADIOINFO_OFFSET + k, 0);
        for (u64 k = 0; k < slot; ++k) (void)memory.write_u8(base + BADIOINFO_OFFSET + k, 0xFF);
        (void)memory.write_u8(base + BADIOINFO_OFFSET + slot, 0x80);
        (void)memory.write_u8(base + BADIOINFO_OFFSET + slot + 1, 0x0A);
    }

    // `int _sys_nerr` and `char* _sys_errlist[]`: msvcrt's classic message
    // table, indices 0.._sys_nerr where the last is "Unknown error"
    // (msvcrt_staples_probe sys_errlist rows; same text on x86 and x64).
    (void)memory.write_u32(base + SYS_NERR_OFFSET, static_cast<u32>(SYS_NERR_VALUE));
    {
        u64 cursor = SYS_ERRLIST_STR_OFFSET;
        const u64 slot = m_guest_64bit ? 8 : 4;
        for (i32 i = 0; i <= SYS_NERR_VALUE; ++i) {
            const char* text = crt_errno_message(i, true);
            const u64 at = base + cursor;
            for (usize k = 0;; ++k) {
                (void)memory.write_u8(at + k, static_cast<u8>(text[k]));
                if (text[k] == '\0') { cursor += k + 1; break; }
            }
            if (m_guest_64bit) {
                (void)memory.write_u64(base + SYS_ERRLIST_OFFSET + i * slot, at);
            } else {
                (void)memory.write_u32(base + SYS_ERRLIST_OFFSET + i * slot,
                                       static_cast<u32>(at));
            }
        }
    }

    m_base = base;
    m_initialized = true;
    return true;
}

void CrtDataBlock::write_closed_ioinfo(GuestMemory& memory, u64 entry, bool is_64bit,
                                       bool first_array) {
    const u64 ptr = is_64bit ? 8 : 4;
    const u64 size = ioinfo_size(is_64bit);
    for (u64 k = 0; k < size; ++k) (void)memory.write_u8(entry + k, 0);
    for (u64 k = 0; k < ptr; ++k) (void)memory.write_u8(entry + k, 0xFF);   // osfhnd -1
    (void)memory.write_u8(entry + ptr + 1, 0x0A);                            // pipech LF
    (void)memory.write_u8(entry + ptr + 2, first_array ? 0x0A : 0);         // pipech2
    (void)memory.write_u8(entry + ptr + 3, first_array ? 0x0A : 0);
    const u64 lockinit = is_64bit ? 12 : 8;
    (void)memory.write_u32(entry + lockinit, 4);
    const u64 cs = lockinit + 4;
    for (u64 k = 0; k < ptr; ++k) (void)memory.write_u8(entry + cs + k, 0xFF);  // DebugInfo
    (void)memory.write_u32(entry + cs + ptr, 0xFFFFFFFFu);                       // LockCount
    // RecursionCount, OwningThread, LockSemaphore 0; SpinCount 4000.
    const u64 spin = cs + ptr + 4 + 4 + ptr + ptr;
    if (is_64bit) (void)memory.write_u64(entry + spin, 4000);
    else (void)memory.write_u32(entry + spin, 4000);
}

u64 CrtDataBlock::resolve_data_import(std::string_view name) const {
    if (!m_initialized) {
        return 0;
    }
    if (name == "_commode") {
        return commode_addr();
    }
    if (name == "_fmode") {
        return fmode_addr();
    }
    if (name == "_adjust_fdiv") {
        return adjust_fdiv_addr();
    }
    if (name == "_acmdln") {
        return acmdln_addr();
    }
    if (name == "_wcmdln") {
        return wcmdln_addr();
    }
    if (name == "_pgmptr") {
        return pgmptr_addr();
    }
    if (name == "_wpgmptr") {
        return wpgmptr_addr();
    }
    if (name == "_HUGE") {
        return huge_addr();
    }
    if (name == "__argc") {
        return argc_addr();
    }
    if (name == "__argv") {
        return argv_var_addr();
    }
    if (name == "_iob") {
        return iob_addr();
    }
    if (name == "__initenv") {
        return initenv_addr();
    }
    if (name == "__pioinfo") return pioinfo_addr();
    if (name == "__badioinfo") return badioinfo_addr();
    if (name == "_sys_nerr") return sys_nerr_addr();
    if (name == "_sys_errlist") return sys_errlist_addr();
    if (name == "_daylight") return daylight_addr();
    if (name == "_timezone") return timezone_addr();
    if (name == "_dstbias") return dstbias_addr();
    if (name == "_tzname") return tzname_addr();
    if (name == "__winitenv") {
        return winitenv_addr();
    }
    if (name == "_pctype") {
        return pctype_addr();
    }
    if (name == "__mb_cur_max") {
        return mb_cur_max_addr();
    }
    if (name == "_mbctype") return mbctype_addr();
    if (name == "__lc_codepage") return m_base + LC_CODEPAGE_OFFSET;
    if (name == "__lc_collate_cp") return m_base + LC_COLLATE_CP_OFFSET;
    if (name == "__lc_handle") return m_base + LC_HANDLE_OFFSET;
    if (name == "__setlc_active") return m_base + SETLC_ACTIVE_OFFSET;
    if (name == "__unguarded_readlc_active") {
        return m_base + UNGUARDED_READLC_ACTIVE_OFFSET;
    }
    return 0;
}

} // namespace vitreo::winapi::msvcrt
