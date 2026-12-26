// SPDX-License-Identifier: LGPL-2.1-only
/// @file misc_exports.cpp
/// @brief winhttp.dll exports outside the handle model: the HTTP date
///        helpers, WinHttpCheckPlatform, the COM entry points, and the
///        exports Vitreo does not implement (each fails at its call site).
///
/// Contract: Microsoft Learn, SDK 10.0.26100.0 winhttp.h, and
/// tools/oracle_probe/winhttp_misc_exports_probe{64,32}.expected (x86 = x64).

#include "misc_exports.hpp"
#include <vitreo/case_fold.hpp>
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"

#include <atomic>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace vitreo::winapi::inline winhttp {

#include "http_auth_constants.inc"

namespace {

constexpr std::string_view kDays[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
constexpr std::string_view kMonths[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};

bool leap(u32 year) { return (year % 4 == 0 && year % 100 != 0) || year % 400 == 0; }

u32 days_in_month(u32 year, u32 month) {
    static constexpr u8 kDaysIn[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    return month == 2 && leap(year) ? 29u : kDaysIn[month - 1];
}

/// Day of week (0 = Sunday) of a Gregorian date (Sakamoto).
u32 day_of_week(u32 year, u32 month, u32 day) {
    static constexpr u8 t[] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
    if (month < 3) year -= 1;
    return (year + year / 4 - year / 100 + year / 400 + t[month - 1] + day) % 7;
}

struct SystemTime {
    u16 year, month, day_of_week, day, hour, minute, second, milliseconds;
};

bool read_system_time(Marshaler& m, GuestAddr address, SystemTime& out) {
    u16* fields[] = {&out.year, &out.month, &out.day_of_week, &out.day,
                     &out.hour, &out.minute, &out.second, &out.milliseconds};
    for (unsigned i = 0; i < 8; ++i) {
        auto value = m.memory().read_u16(address + i * 2);
        if (value.is_err()) return false;
        *fields[i] = value.value();
    }
    return true;
}

bool write_system_time(Marshaler& m, GuestAddr address, const SystemTime& in) {
    const u16 fields[] = {in.year, in.month, in.day_of_week, in.day,
                          in.hour, in.minute, in.second, in.milliseconds};
    for (unsigned i = 0; i < 8; ++i)
        if (!m.write_u16(address + i * 2, fields[i]).is_ok()) return false;
    return true;
}

void unimplemented_once(std::atomic_flag& flag, const char* what) {
    if (!flag.test_and_set()) std::fprintf(stderr, "[vitreo] UNIMPLEMENTED winhttp!%s\n", what);
}

/// Cursor over the ASCII date text.
struct DateScanner {
    std::string_view text;
    std::size_t at = 0;

    void spaces() { while (at < text.size() && (text[at] == ' ' || text[at] == '\t')) ++at; }
    bool done() { spaces(); return at >= text.size(); }
    bool literal(char c) {
        if (at < text.size() && text[at] == c) { ++at; return true; }
        return false;
    }
    std::string_view word() {
        const std::size_t begin = at;
        while (at < text.size() && std::isalpha(static_cast<unsigned char>(text[at]))) ++at;
        return text.substr(begin, at - begin);
    }
    /// Digits; @p count receives how many there were.
    std::optional<u32> number(unsigned& count) {
        u32 value = 0;
        count = 0;
        while (at < text.size() && std::isdigit(static_cast<unsigned char>(text[at])) && count < 9) {
            value = value * 10 + static_cast<u32>(text[at] - '0');
            ++at;
            ++count;
        }
        if (count == 0) return std::nullopt;
        return value;
    }
};

std::optional<u32> name_index(std::string_view word, const std::string_view* names, unsigned count) {
    if (word.size() < 3) return std::nullopt;
    for (unsigned i = 0; i < count; ++i) {
        bool match = true;
        for (unsigned c = 0; c < 3; ++c)
            if (std::tolower(static_cast<unsigned char>(word[c])) !=
                std::tolower(static_cast<unsigned char>(names[i][c])))
                match = false;
        if (match) return i;
    }
    return std::nullopt;
}

enum class Parse { Ok, Invalid, Unsupported };

/// HH:MM:SS with an optional ignored fraction.
Parse parse_clock(DateScanner& scan, SystemTime& st) {
    unsigned digits = 0;
    const auto hour = scan.number(digits);
    if (!hour) return Parse::Invalid;  // a zone where the time belongs (no-time-zone)
    if (!scan.literal(':')) return Parse::Unsupported;
    const auto minute = scan.number(digits);
    if (!minute) return Parse::Unsupported;
    // HH:MM with no seconds fails on Windows (no-seconds).
    if (!scan.literal(':')) return Parse::Invalid;
    const auto second = scan.number(digits);
    if (!second) return Parse::Invalid;
    if (scan.literal('.')) (void)scan.number(digits);  // milliseconds are not kept (ms-fraction)
    if (*hour > 23 || *minute > 59 || *second > 59) return Parse::Invalid;
    st.hour = static_cast<u16>(*hour);
    st.minute = static_cast<u16>(*minute);
    st.second = static_cast<u16>(*second);
    return Parse::Ok;
}

/// Year as written; two digits YY are 20YY below 80 and 19YY from 80 on
/// (measured for 00-99 cut points: 79 -> 2079, 80 -> 1980, in every form).
std::optional<u32> parse_year(DateScanner& scan) {
    unsigned digits = 0;
    const auto value = scan.number(digits);
    if (!value || digits == 1 || digits == 3) return std::nullopt;
    return digits == 2 ? (*value < 80 ? 2000 + *value : 1900 + *value) : *value;
}

/// The three HTTP-date forms (RFC 9110 5.6.7): IMF-fixdate / RFC 1123
/// ("Sun, 06 Nov 1994 08:49:37 GMT", the time optional), RFC 850
/// ("Sunday, 06-Nov-94 08:49:37 GMT") and asctime ("Sun Nov  6 08:49:37
/// 1994"). Any trailing zone token is ignored (GMT, UTC and +0200 alike);
/// the day name is kept as written (wrong-dow) and the day is checked only
/// against 31 (feb-30 and day 0 succeed).
Parse parse_http_date(std::string_view text, SystemTime& st) {
    DateScanner scan{text};
    scan.spaces();
    const auto day_name = name_index(scan.word(), kDays, 7);
    if (!day_name) return Parse::Unsupported;
    st = {};
    st.day_of_week = static_cast<u16>(*day_name);
    unsigned digits = 0;
    if (scan.literal(',')) {
        scan.spaces();
        const auto day = scan.number(digits);
        if (!day) return Parse::Unsupported;
        const bool rfc850 = scan.literal('-');
        if (!rfc850) scan.spaces();
        const auto month = name_index(scan.word(), kMonths, 12);
        if (!month) return Parse::Unsupported;
        if (rfc850 && !scan.literal('-')) return Parse::Unsupported;
        if (!rfc850) scan.spaces();
        const auto year = parse_year(scan);
        if (!year) return Parse::Unsupported;
        if (*day > 31) return Parse::Invalid;
        st.year = static_cast<u16>(*year > 0xFFFF ? 0xFFFF : *year);
        st.month = static_cast<u16>(*month + 1);
        st.day = static_cast<u16>(*day);
        if (scan.done()) return Parse::Ok;  // no-time: midnight
        const Parse clock = parse_clock(scan, st);
        if (clock != Parse::Ok) return clock;
    } else {
        scan.spaces();
        const auto month = name_index(scan.word(), kMonths, 12);
        if (!month) return Parse::Unsupported;
        scan.spaces();
        const auto day = scan.number(digits);
        if (!day) return Parse::Unsupported;
        scan.spaces();
        const Parse clock = parse_clock(scan, st);
        if (clock != Parse::Ok) return clock;
        scan.spaces();
        const auto year = parse_year(scan);
        if (!year) return Parse::Unsupported;
        if (*day > 31) return Parse::Invalid;
        st.year = static_cast<u16>(*year > 0xFFFF ? 0xFFFF : *year);
        st.month = static_cast<u16>(*month + 1);
        st.day = static_cast<u16>(*day);
    }
    // A zone (or any word) may follow; a further token is outside the grammar.
    scan.spaces();
    if (scan.at < text.size()) {
        if (text[scan.at] == '+' || text[scan.at] == '-') {
            ++scan.at;
            (void)scan.number(digits);
        } else {
            const auto zone = scan.word();
            if (zone.empty()) return Parse::Unsupported;
            if (ascii_iequals(zone, "AM") || ascii_iequals(zone, "PM")) return Parse::Invalid;  // pm
        }
    }
    return scan.done() ? Parse::Ok : Parse::Unsupported;
}

} // namespace

void winhttp_WinHttpCheckPlatform(Marshaler& m) {
    // BOOL WinHttpCheckPlatform(void): TRUE when WinHTTP is supported on
    // this platform. Measured: TRUE, the last error untouched.
    m.set_return(1);
}

void winhttp_WinHttpTimeFromSystemTime(Marshaler& m) {
    // BOOL WinHttpTimeFromSystemTime(const SYSTEMTIME* pst, LPWSTR pwszTime)
    // Learn: formats a GMT time per the HTTP specification into a buffer of
    // WINHTTP_TIME_FORMAT_BUFSIZE bytes. Measured: "Sun, 06 Nov 1994
    // 08:49:37 GMT" (RFC 1123; the year unpadded past four digits); the day
    // of week is computed from the date (wDayOfWeek and wMilliseconds are
    // ignored); a NULL argument or a date SystemTimeToFileTime would refuse
    // (month 0/13, day 0, Feb 30, hour 24, year 99) ERROR_INVALID_PARAMETER
    // with the buffer untouched; success sets the last error to 0.
    const GuestAddr time_address = m.arg_ptr(0);
    const GuestAddr buffer = m.arg_ptr(1);
    SystemTime st{};
    if (time_address == 0 || buffer == 0 || !read_system_time(m, time_address, st) ||
        st.year < 1601 || st.year > 30827 || st.month < 1 || st.month > 12 || st.day < 1 ||
        st.day > days_in_month(st.year, st.month) || st.hour > 23 || st.minute > 59 ||
        st.second > 59 || st.milliseconds > 999) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    char text[64];
    const u32 dow = day_of_week(st.year, st.month, st.day);
    const int length = std::snprintf(text, sizeof(text), "%.3s, %02u %.3s %04u %02u:%02u:%02u GMT",
                                     kDays[dow].data(), static_cast<unsigned>(st.day),
                                     kMonths[st.month - 1].data(), static_cast<unsigned>(st.year),
                                     static_cast<unsigned>(st.hour), static_cast<unsigned>(st.minute),
                                     static_cast<unsigned>(st.second));
    static_assert(http_contract::WINHTTP_TIME_FORMAT_BUFSIZE == 62);
    if (length <= 0 || static_cast<u32>(length + 1) * 2 > http_contract::WINHTTP_TIME_FORMAT_BUFSIZE ||
        !m.write_wide_string(buffer, std::string_view(text, static_cast<std::size_t>(length))).is_ok()) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    set_last_error(0);
    m.set_return(1);
}

void winhttp_WinHttpTimeToSystemTime(Marshaler& m) {
    // BOOL WinHttpTimeToSystemTime(LPCWSTR pwszTime, SYSTEMTIME* pst)
    // Learn: converts an HTTP time/date string to a SYSTEMTIME. Measured
    // (winhttp_misc_exports_probe "to *"): the three HTTP-date forms parse
    // (parse_http_date), milliseconds 0; an empty string gives the current
    // UTC time; NULL arguments, a day past 31, an hour past 23, HH:MM with
    // no seconds and an AM/PM token ERROR_INVALID_PARAMETER. Windows also
    // accepts and rejects other free-form text with its own token rules,
    // which have not been measured: those fail loudly here.
    const GuestAddr text_address = m.arg_ptr(0);
    const GuestAddr time_address = m.arg_ptr(1);
    auto fail = [&] {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
    };
    if (text_address == 0 || time_address == 0) return fail();
    auto text = m.read_wide_string(text_address);
    if (text.is_err()) return fail();
    SystemTime st{};
    std::string_view view = text.value();
    std::size_t first = view.find_first_not_of(" \t");
    Parse result;
    if (first == std::string_view::npos) {
        // Empty (or blank): the current time.
        const auto now = std::chrono::system_clock::now();
        const std::time_t seconds = std::chrono::system_clock::to_time_t(now);
        std::tm utc{};
        gmtime_r(&seconds, &utc);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000;
        st = {static_cast<u16>(utc.tm_year + 1900), static_cast<u16>(utc.tm_mon + 1),
              static_cast<u16>(utc.tm_wday), static_cast<u16>(utc.tm_mday),
              static_cast<u16>(utc.tm_hour), static_cast<u16>(utc.tm_min),
              static_cast<u16>(utc.tm_sec), static_cast<u16>(ms)};
        result = Parse::Ok;
    } else {
        result = parse_http_date(view, st);
    }
    if (result == Parse::Unsupported) {
        static std::atomic_flag warned = ATOMIC_FLAG_INIT;
        unimplemented_once(warned, "WinHttpTimeToSystemTime: text outside the HTTP-date forms");
        return fail();
    }
    if (result == Parse::Invalid || !write_system_time(m, time_address, st)) return fail();
    set_last_error(0);
    m.set_return(1);
}

void winhttp_DllCanUnloadNow(Marshaler& m) {
    // HRESULT DllCanUnloadNow(void). Measured: S_FALSE.
    m.set_return(1u);
}

void winhttp_DllGetClassObject(Marshaler& m) {
    // HRESULT DllGetClassObject(REFCLSID, REFIID, LPVOID*). Measured: an
    // unknown CLSID CLASS_E_CLASSNOTAVAILABLE with *ppv untouched. winhttp.dll
    // registers no class Vitreo provides, so every CLSID gets that answer;
    // the classes the real DLL may serve are not modelled.
    static std::atomic_flag warned = ATOMIC_FLAG_INIT;
    unimplemented_once(warned, "DllGetClassObject: winhttp.dll COM classes");
    (void)m.arg_ptr(0);
    m.set_return(0x80040111u);  // CLASS_E_CLASSNOTAVAILABLE
}

// Exports Vitreo does not implement. Each fails where it is called, once
// logged, with the failure its prototype allows (SDK winhttp.h): DWORD error
// returns ERROR_WINHTTP_INTERNAL_ERROR, BOOL / HINTERNET returns FALSE /
// NULL with that last error. The undocumented exports (no prototype in the
// SDK) return ERROR_CALL_NOT_IMPLEMENTED with that last error.
#define VITREO_WINHTTP_UNIMPLEMENTED(name, what, ret, error)              \
    void winhttp_##name(Marshaler& m) {                                    \
        static std::atomic_flag warned = ATOMIC_FLAG_INIT;                 \
        unimplemented_once(warned, #name ": " what);                       \
        if ((error) != 0) set_last_error(error);                           \
        m.set_return(ret);                                                 \
    }

constexpr u32 kInternal = http_contract::ERROR_WINHTTP_INTERNAL_ERROR;
constexpr u32 kNotImpl = error_codes::ERROR_CALL_NOT_IMPLEMENTED;

VITREO_WINHTTP_UNIMPLEMENTED(WinHttpAddRequestHeadersEx, "WINHTTP_EXTENDED_HEADER lists", kInternal, 0)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpQueryHeadersEx, "WINHTTP_EXTENDED_HEADER queries", kInternal, 0)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpReadDataEx, "extended reads", kInternal, 0)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpQueryConnectionGroup, "connection groups", kInternal, 0)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpResetAutoProxy, "autoproxy cache reset", kInternal, 0)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpWriteProxySettings, "WINHTTP_PROXY_SETTINGS", kInternal, 0)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpReadProxySettings, "WINHTTP_PROXY_SETTINGS", kInternal, 0)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpGetProxySettingsVersion, "proxy settings version", kInternal, 0)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpSetProxySettingsPerUser, "per-user proxy settings", kInternal, 0)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpProtocolCompleteUpgrade, "protocol upgrades", 0, kInternal)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpProtocolSend, "protocol upgrades", kInternal, 0)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpProtocolReceive, "protocol upgrades", kInternal, 0)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpRegisterProxyChangeNotification, "proxy change notifications", kInternal, 0)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpUnregisterProxyChangeNotification, "proxy change notifications", kInternal, 0)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpGetProxySettingsEx, "WINHTTP_PROXY_SETTINGS_EX", kInternal, 0)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpGetProxySettingsResultEx, "WINHTTP_PROXY_SETTINGS_EX", kInternal, 0)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpFreeProxySettingsEx, "WINHTTP_PROXY_SETTINGS_EX", kInternal, 0)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpSetDefaultProxyConfiguration, "machine proxy configuration", 0, kInternal)

VITREO_WINHTTP_UNIMPLEMENTED(Private1, "undocumented", kNotImpl, kNotImpl)
VITREO_WINHTTP_UNIMPLEMENTED(SvchostPushServiceGlobals, "undocumented service entry", kNotImpl, kNotImpl)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpAutoProxySvcMain, "undocumented service entry", kNotImpl, kNotImpl)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpPacJsWorkerMain, "undocumented worker entry", kNotImpl, kNotImpl)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpConnectionDeletePolicyEntries, "undocumented", kNotImpl, kNotImpl)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpConnectionDeletePolicyEntriesByAppSid, "undocumented", kNotImpl, kNotImpl)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpConnectionDeleteProxyInfo, "undocumented", kNotImpl, kNotImpl)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpConnectionFreeNameList, "undocumented", kNotImpl, kNotImpl)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpConnectionFreeProxyInfo, "undocumented", kNotImpl, kNotImpl)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpConnectionFreeProxyList, "undocumented", kNotImpl, kNotImpl)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpConnectionGetNameList, "undocumented", kNotImpl, kNotImpl)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpConnectionGetProxyInfo, "undocumented", kNotImpl, kNotImpl)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpConnectionGetProxyList, "undocumented", kNotImpl, kNotImpl)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpConnectionOnlyConvert, "undocumented", kNotImpl, kNotImpl)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpConnectionOnlyReceive, "undocumented", kNotImpl, kNotImpl)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpConnectionOnlySend, "undocumented", kNotImpl, kNotImpl)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpConnectionSetPolicyEntries, "undocumented", kNotImpl, kNotImpl)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpConnectionSetProxyInfo, "undocumented", kNotImpl, kNotImpl)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpConnectionUpdateIfIndexTable, "undocumented", kNotImpl, kNotImpl)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpCreateProxyList, "undocumented", kNotImpl, kNotImpl)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpCreateProxyManager, "undocumented", kNotImpl, kNotImpl)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpCreateProxyResult, "undocumented", kNotImpl, kNotImpl)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpCreateUiCompatibleProxyString, "undocumented", kNotImpl, kNotImpl)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpGetProxyForUrlHvsi, "undocumented", kNotImpl, kNotImpl)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpGetTunnelSocket, "undocumented", kNotImpl, kNotImpl)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpProbeConnectivity, "undocumented", kNotImpl, kNotImpl)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpReadProxySettingsHvsi, "undocumented", kNotImpl, kNotImpl)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpRefreshProxySettings, "undocumented", kNotImpl, kNotImpl)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpResolverGetProxyForUrl, "undocumented", kNotImpl, kNotImpl)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpSaveProxyCredentials, "undocumented", kNotImpl, kNotImpl)
VITREO_WINHTTP_UNIMPLEMENTED(WinHttpSetSecureLegacyServersAppCompat, "undocumented", kNotImpl, kNotImpl)

#undef VITREO_WINHTTP_UNIMPLEMENTED

void winhttp_WinHttpFreeQueryConnectionGroupResult(Marshaler& m) {
    // VOID: frees what WinHttpQueryConnectionGroup returned, which never
    // returns a result here.
    (void)m.arg_ptr(0);
}

} // namespace vitreo::winapi::winhttp
