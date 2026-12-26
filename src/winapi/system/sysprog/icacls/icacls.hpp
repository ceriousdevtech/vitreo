// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file icacls.hpp
/// @brief icacls.exe, the Windows program that shows and edits file and
///        directory DACLs, owners and integrity labels.
///
/// Contract: Learn "icacls" and tools/oracle_probe/icacls (icaprobe.c, 170
/// cases run on winoracle into icaprobe.expected; the same probe runs under
/// Vitreo for the differential). Windows' icacls opens each object and reads
/// and writes it with GetSecurityInfo / SetSecurityInfo (SE_FILE_OBJECT),
/// resolves accounts with LookupAccountNameW / LookupAccountSidW and the SDDL
/// conversions, walks with FindFirstFileW, and builds ACLs itself; so does
/// this one, through IcaclsHost. Measured rules:
///
///  * arguments: the first is the name (a file, directory or a pattern with
///    `*`/`?` in its last component); then switches, case-insensitive:
///    /grant[:r] Sid:perm..., /deny Sid:perm..., /remove[:g|:d] Sid...,
///    /inheritance:e|d|r, /setintegritylevel [(OI)(CI)]L|M|H, /reset,
///    /setowner user, /findsid Sid, /verify, /save file, /restore file with
///    /substitute old new..., /T /C /L /Q. A stray argument or a malformed
///    one is `Invalid parameter "<arg>"` on stderr, exit 87, nothing else.
///    No argument: the usage text, exit 160; "/?": the usage text, exit 0; a
///    switch first: the usage text, then `First parameter must be a file name
///    pattern or "/?"` on stderr, exit 87.
///  * perm: inheritance groups (OI)(CI)(IO)(NP) (repeats allowed, (I) is
///    invalid), then one simple right F M RX R W D (N is invalid) or a
///    parenthesized comma list of specific rights (DE RC WDAC WO S AS MA GR GW
///    GE GA RD WD AD REA WEA X DC RA WA) or simple rights; nothing may follow.
///  * Sid: `*` + a SID string (ConvertStringSidToSidW, then LookupAccountSidW
///    must know it) or an account name (LookupAccountNameW). Every account is
///    resolved before any object is touched; a failure prints
///    `<arg>: <system message>`, counts one failed file and exits with the
///    error (1332, 1337), /setowner's without the `<arg>: ` prefix and with no
///    failed file, /findsid's silently.
///  * objects: a name without wildcards is the object; with /T a directory is
///    then walked (each directory's entries, then its subdirectories in
///    turn). A pattern lists its matches; with /T every subdirectory is
///    searched with the same pattern. Children print as name + "\" + path.
///  * edits act on the DACL's explicit ACEs in switch order, then
///    SetSecurityInfo(DACL | PROTECTED_ or UNPROTECTED_DACL) re-inherits:
///    grant ORs into the first allow ACE with the same SID and flags, else
///    inserts a new allow ACE before the first allow ACE (so several new SIDs
///    end up in reverse order), and first strips the granted rights from the
///    same-flag deny ACEs of that SID; grant:r removes the same-flag allow
///    ACEs of the SID and inserts; deny inserts a new deny ACE first and
///    strips its rights from the same-flag allow ACEs; a stripped ACE keeps
///    SYNCHRONIZE if it had it and goes when nothing else is left; remove
///    drops the SID's explicit ACEs (:g allow only, :d deny only);
///    inheritance:d copies the inherited ACEs as explicit and protects,
///    :r drops them and protects, :e unprotects; reset sets an empty
///    unprotected DACL.
///  * output: an edit prints `processed file: <name>` per object (not with
///    /Q); a listing prints `<name> <ace>` then one ACE per line indented to
///    the name's width plus one, LF-terminated, then an empty line (an empty
///    DACL prints `<name> ` alone, a NULL DACL `<name>  No permissions are
///    set. All users have full control.`); every run ends with `Successfully
///    processed N files; Failed processing M files` (CRLF). An object error
///    prints `<name>: <system message>` on stderr and stops the run with that
///    exit code, unless /C, which continues and exits 0.
///
/// Not reproduced: the usage text is Vitreo's own wording of the same syntax
/// (the switch summary and rights tables), not Microsoft's help prose.

#include <vitreo/common.hpp>

#include <optional>
#include <string>
#include <vector>

namespace vitreo::winapi::sysprog::icacls {

using Str = std::u16string;
using Bytes = std::vector<u8>;

/// An object the walk found: its name relative to the search directory.
struct Entry {
    Str name;
    bool directory = false;
};

/// SECURITY_INFORMATION bits icacls uses.
constexpr u32 kOwnerInfo = 0x1, kDaclInfo = 0x4, kSaclInfo = 0x8, kLabelInfo = 0x10;
constexpr u32 kProtectedDacl = 0x80000000u, kUnprotectedDacl = 0x20000000u;

class IcaclsHost {
public:
    virtual ~IcaclsHost() = default;
    /// The program's arguments (argv[0] is the program).
    virtual std::vector<Str> arguments() = 0;
    virtual bool stdout_is_console() = 0;
    virtual void write_console(const Str& text) = 0;
    /// Raw bytes to stdout (1) or stderr (2).
    virtual void write_bytes(int stream, const Bytes& bytes) = 0;
    /// WideCharToMultiByte(CP_ACP).
    virtual Bytes to_acp(const Str& text) = 0;
    /// FormatMessageW(FROM_SYSTEM) of @p code, as the system gives it.
    virtual Str system_message(u32 code) = 0;

    /// Open @p path for reading (and writing when @p write) its security;
    /// 0 with @p error on failure. @p no_follow opens a link itself (/L).
    virtual u64 open(const Str& path, bool write, bool no_follow, u32& error) = 0;
    virtual void close(u64 handle) = 0;
    /// GetSecurityInfo(SE_FILE_OBJECT, @p info): the self-relative
    /// descriptor, or nullopt with @p error.
    virtual std::optional<Bytes> get_security(u64 handle, u32 info, u32& error) = 0;
    /// SetSecurityInfo(SE_FILE_OBJECT, @p info, ...); empty spans are NULL.
    virtual u32 set_security(u64 handle, u32 info, const Bytes* owner, const Bytes* dacl, const Bytes* sacl) = 0;

    /// LookupAccountNameW: the SID, or nullopt with @p error.
    virtual std::optional<Bytes> lookup_name(const Str& name, u32& error) = 0;
    /// LookupAccountSidW: "DOMAIN\name" ("name" with an empty domain), or
    /// nullopt when the SID maps to no account.
    virtual std::optional<Str> lookup_sid(const Bytes& sid) = 0;
    /// ConvertSidToStringSidW of the bytes at a SID position (which may not
    /// be a valid SID: Windows' icacls reads every ACE's SID at offset 8).
    virtual Str sid_string(const Bytes& sid) = 0;
    /// ConvertStringSidToSidW, or nullopt with @p error.
    virtual std::optional<Bytes> string_sid(const Str& text, u32& error) = 0;
    /// ConvertSecurityDescriptorToStringSecurityDescriptorW(@p info).
    virtual Str sd_string(const Bytes& sd, u32 info) = 0;
    /// ConvertStringSecurityDescriptorToSecurityDescriptorW (self-relative).
    virtual std::optional<Bytes> string_sd(const Str& text, u32& error) = 0;

    /// FindFirstFileW / FindNextFileW of @p pattern ("." and ".." left out),
    /// or nullopt with @p error.
    virtual std::optional<std::vector<Entry>> find(const Str& pattern, u32& error) = 0;
    /// GetFileAttributesW, INVALID_FILE_ATTRIBUTES with @p error.
    virtual u32 attributes(const Str& path, u32& error) = 0;
    /// The whole file, or nullopt (the C runtime's errno text in @p crt_error).
    virtual std::optional<Bytes> read_file(const Str& path, Str& crt_error) = 0;
    /// Create or truncate @p path with @p bytes; false with @p crt_error.
    virtual bool write_file(const Str& path, const Bytes& bytes, Str& crt_error) = 0;
};

/// Run icacls; returns the process exit code.
[[nodiscard]] u32 run_icacls(IcaclsHost& host);

// ---- Pieces the tests use directly ------------------------------------------

/// Parse a perm ("(OI)(CI)F", "(R,W)", ...): ACE flags and access mask.
[[nodiscard]] bool parse_perm(const Str& text, u8& flags, u32& mask);
/// How a listing shows an ACE's rights ("F", "RX,D,WDAC", ...; empty when
/// nothing shows). @p basic is an allow or deny ACE; other types list bits.
[[nodiscard]] std::string rights_text(u32 mask, bool basic);

}  // namespace vitreo::winapi::sysprog::icacls
