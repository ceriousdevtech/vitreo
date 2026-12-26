// SPDX-License-Identifier: LGPL-2.1-only
/// @file oleaut32_date_frame.cpp
/// @brief oleaut32 #184 SystemTimeToVariantTime, #114 VarBstrFromDate and
///        #417 OleCreatePropertyFrame.
///
/// Contract: Learn and tools/oracle_probe/ole_moniker_storage_date_probe.c,
/// measured in tests/oracle_data/ole_moniker_storage_date_probe{32,64}.expected
/// (st2vt, bstrdate, xbstrdate, frame rows).

#include "oleaut32_date_frame.hpp"
#include "oleaut32.hpp"

#include "winapi/core/export_table.hpp"
#include "winapi/core/guest_text.hpp"
#include "winapi/core/marshaler.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "winapi/com/ole32/task_memory.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace vitreo::winapi::inline oleaut32 {

namespace {

constexpr u32 kSOk = 0;
constexpr u32 kSFalse = 1;
constexpr u32 kENotImpl = 0x80004001u;
constexpr u32 kENoInterface = 0x80004002u;
constexpr u32 kEPointer = 0x80004003u;
constexpr u32 kEFail = 0x80004005u;
constexpr u32 kEInvalidArg = 0x80070057u;
constexpr u32 kEOutOfMemory = 0x8007000Eu;

// oleauto.h / winnls.h
constexpr u32 VAR_TIMEVALUEONLY = 0x1;
constexpr u32 VAR_DATEVALUEONLY = 0x2;
constexpr u32 VAR_CALENDAR_HIJRI = 0x8;
constexpr u32 VAR_FOURDIGITYEARS = 0x40;
constexpr u32 VAR_CALENDAR_GREGORIAN = 0x100;
constexpr u32 LOCALE_USE_NLS = 0x10000000;
constexpr u32 LOCALE_NOUSEROVERRIDE = 0x80000000;
constexpr u32 LOCALE_SSHORTDATE = 0x1F;
constexpr u32 LOCALE_ICALENDARTYPE = 0x1009;
constexpr u32 LOCALE_SDAYNAME1 = 0x2A;
constexpr u32 LOCALE_SABBREVDAYNAME1 = 0x31;
constexpr u32 LOCALE_SMONTHNAME1 = 0x38;
constexpr u32 LOCALE_SABBREVMONTHNAME1 = 0x44;
constexpr u32 DATE_SHORTDATE = 0x1;
constexpr u32 CAL_THAI = 7;

void unimplemented_once(const std::string& what) {
    static std::mutex lock;
    static std::vector<std::string> seen;
    std::lock_guard guard(lock);
    if (std::find(seen.begin(), seen.end(), what) != seen.end()) return;
    seen.push_back(what);
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED oleaut32!%s\n", what.c_str());
}

/// Days since 1970-01-01 of a proleptic Gregorian date.
i64 days_from_civil(i64 y, i64 m, i64 d) {
    y -= m <= 2;
    const i64 era = (y >= 0 ? y : y - 399) / 400;
    const i64 yoe = y - era * 400;
    const i64 doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const i64 doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

constexpr i64 kDateEpochFrom1970 = -25569;  // 1899-12-30

oleaut_date::Civil civil_from_day(i64 day_number) {
    const i64 z = day_number + kDateEpochFrom1970 + 719468;
    const i64 era = (z >= 0 ? z : z - 146096) / 146097;
    const i64 doe = z - era * 146097;
    const i64 yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const i64 doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const i64 mp = (5 * doy + 2) / 153;
    const i64 d = doy - (153 * mp + 2) / 5 + 1;
    const i64 m = mp < 10 ? mp + 3 : mp - 9;
    oleaut_date::Civil c;
    c.year = static_cast<u16>(yoe + era * 400 + (m <= 2));
    c.month = static_cast<u16>(m);
    c.day = static_cast<u16>(d);
    c.day_of_week = static_cast<u16>(((day_number % 7) + 7 + 6) % 7);  // 1899-12-30 was a Saturday
    return c;
}

std::u16string digits(u64 v, usize width) {
    std::u16string s;
    do { s.insert(s.begin(), static_cast<char16_t>(u'0' + v % 10)); v /= 10; } while (v != 0);
    while (s.size() < width) s.insert(s.begin(), u'0');
    return s;
}

} // namespace

// =============================================================================
// Date arithmetic
// =============================================================================

std::optional<double> oleaut_date::system_time_to_variant(const Civil& st) {
    // Measured (st2vt): years 0-49 are 2000-2049 and 50-99 1950-1999; 100 to
    // 9999 as given; month 0 is December of the year before, day 0 the last
    // day of the month before, and a day past the month's end runs into the
    // next (but not past 31); wMilliseconds and wDayOfWeek are ignored.
    i64 year = st.year;
    if (year < 50) year += 2000;
    else if (year < 100) year += 1900;
    if (year > 9999 || st.month > 12 || st.day > 31 || st.hour > 23 || st.minute > 59 || st.second > 59)
        return std::nullopt;
    i64 month = st.month;
    if (month == 0) {
        month = 12;
        --year;
    }
    const i64 day = days_from_civil(year, month, 1) - kDateEpochFrom1970 + (static_cast<i64>(st.day) - 1);
    const double fraction = static_cast<double>(st.hour * 3600 + st.minute * 60 + st.second) / 86400.0;
    // A negative DATE's fraction counts away from zero (-1.25 = 1899-12-29 06:00).
    return day >= 0 ? static_cast<double>(day) + fraction : static_cast<double>(day) - fraction;
}

std::optional<oleaut_date::Split> oleaut_date::split_date(double date) {
    if (!(date > -657435.0 && date < 2958466.0)) return std::nullopt;
    const double whole = std::trunc(date);
    const double fraction = std::fabs(date - whole);
    i64 days = static_cast<i64>(whole);
    i64 seconds = static_cast<i64>(std::llround(fraction * 86400.0));
    if (seconds >= 86400) {
        seconds -= 86400;
        days += date < 0 ? -1 : 1;
    }
    Split out;
    out.day_number = days;
    out.seconds = static_cast<u32>(seconds);
    out.civil = civil_from_day(days);
    out.civil.hour = static_cast<u16>(seconds / 3600);
    out.civil.minute = static_cast<u16>(seconds / 60 % 60);
    out.civil.second = static_cast<u16>(seconds % 60);
    return out;
}

oleaut_date::Civil oleaut_date::hijri_from_day(i64 day_number) {
    // Tabular Islamic calendar from the astronomical epoch (Thursday
    // 622-07-15 Julian, JD 1948438.5): matches every VAR_CALENDAR_HIJRI row
    // measured (1899 through 9999); dates before the epoch read 1/1/1.
    i64 days = day_number + 466580;
    Civil c;
    c.day_of_week = civil_from_day(day_number).day_of_week;
    if (days < 0) {
        c.year = 1;
        c.month = 1;
        c.day = 1;
        return c;
    }
    const auto leap = [](i64 y) { return (11 * y + 14) % 30 < 11; };
    i64 year = (days / 10631) * 30;
    days %= 10631;
    i64 y = 1;
    for (;; ++y) {
        const i64 length = leap(y) ? 355 : 354;
        if (days < length) break;
        days -= length;
    }
    year += y;
    i64 month = 1;
    for (;; ++month) {
        const i64 length = (month % 2 == 1 || (month == 12 && leap(y))) ? 30 : 29;
        if (days < length) break;
        days -= length;
    }
    c.year = static_cast<u16>(year);
    c.month = static_cast<u16>(month);
    c.day = static_cast<u16>(days + 1);
    return c;
}

oleaut_date::Result oleaut_date::bstr_from_date(double date, u32 flags, const Nls& nls) {
    // The LCID is checked first: an unknown one is E_FAIL even for a date out
    // of range (bstrdate d=9 lcid=0x9999).
    const auto picture = nls.locale_info(LOCALE_SSHORTDATE);
    if (!picture) return {kEFail, {}};
    const auto split = split_date(date);
    if (!split) return {kEInvalidArg, {}};
    const Civil& civil = split->civil;
    if (flags & LOCALE_USE_NLS) {
        // The locale's own short date and time, both always.
        const auto d = nls.date(civil, nullptr);
        const auto t = nls.time(civil);
        if (!d || !t) return {kEInvalidArg, {}};
        return {kSOk, *d + u" " + *t};
    }
    // A date of 1899-12-30 shows only its time, a time of midnight only its
    // date, and a midnight 1899-12-30 its time (bstrdate d=0,1,7).
    const bool show_date = split->day_number != 0 && !(flags & VAR_TIMEVALUEONLY);
    const bool show_time = (split->seconds != 0 || split->day_number == 0) && !(flags & VAR_DATEVALUEONLY);
    std::u16string text;
    if (show_date) {
        const bool hijri = (flags & VAR_CALENDAR_HIJRI) != 0;
        bool thai = false;
        if (!(flags & VAR_CALENDAR_GREGORIAN)) {
            const auto cal = nls.locale_info(LOCALE_ICALENDARTYPE);
            thai = cal && *cal == digits(CAL_THAI, 1);
        }
        Civil shown = hijri ? hijri_from_day(split->day_number) : civil;
        u64 year = shown.year;
        if (thai) year += 543;  // the Thai Buddhist era, on a Hijri year too (xbstrdate 0x41e f=0x8)
        // Two-digit years only inside the 1950-2049 window and without
        // VAR_FOURDIGITYEARS (xbstrdate dd.MM.yy rows: 1929 and 1930 whole,
        // 2000, 2029 and 2030 short; the same window SystemTimeToVariantTime
        // reads two-digit years with). Hijri and Thai years are always whole.
        const bool full_year = hijri || thai || (flags & VAR_FOURDIGITYEARS) || year < 1950 || year > 2049;
        const std::u16string& p = *picture;
        for (usize i = 0; i < p.size();) {
            const char16_t c = p[i];
            if (c == u'\'') {
                usize j = i + 1;
                for (; j < p.size(); ++j) {
                    if (p[j] == u'\'') {
                        if (j + 1 < p.size() && p[j + 1] == u'\'') { text += u'\''; ++j; continue; }
                        break;
                    }
                    text += p[j];
                }
                i = j + 1;
                continue;
            }
            usize run = 1;
            while (i + run < p.size() && p[i + run] == c) ++run;
            if (c == u'd') {
                if (run <= 2) {
                    text += digits(shown.day, run);
                } else {
                    if (hijri) {
                        unimplemented_once("VarBstrFromDate: VAR_CALENDAR_HIJRI with a day-name short date");
                        return {kEFail, {}};
                    }
                    const u32 index = (shown.day_of_week + 6u) % 7u;  // LOCALE_SDAYNAME1 is Monday
                    const auto name = nls.locale_info((run == 3 ? LOCALE_SABBREVDAYNAME1 : LOCALE_SDAYNAME1) + index);
                    if (!name) return {kEFail, {}};
                    text += *name;
                }
            } else if (c == u'M') {
                if (run <= 2) {
                    text += digits(shown.month, run);
                } else {
                    if (hijri) {
                        unimplemented_once("VarBstrFromDate: VAR_CALENDAR_HIJRI with a month-name short date");
                        return {kEFail, {}};
                    }
                    const auto name = nls.locale_info((run == 3 ? LOCALE_SABBREVMONTHNAME1 : LOCALE_SMONTHNAME1) +
                                                      shown.month - 1u);
                    if (!name) return {kEFail, {}};
                    text += *name;
                }
            } else if (c == u'y') {
                if (full_year || run > 2) text += digits(year, 1);
                else text += digits(year % 100, run);
            } else if (c == u'g') {
                unimplemented_once("VarBstrFromDate: an era (g) in the short date");
                return {kEFail, {}};
            } else {
                text.append(run, c);
            }
            i += run;
        }
    }
    if (show_time) {
        const auto t = nls.time(civil);
        if (!t) return {kEFail, {}};
        if (!text.empty()) text += u' ';
        text += *t;
    }
    return {kSOk, std::move(text)};
}

// =============================================================================
// Guest plumbing
// =============================================================================

u64 OleAut32Manager::call_guest_export(Marshaler& m, const char* dll, const char* name,
                                       std::initializer_list<u64> args, bool& ok) {
    ok = false;
    if (m_thunks == nullptr || !m_guest_call) return 0;
    auto fn = m_thunks->get_thunk_address(dll, name);
    if (fn.is_err()) return 0;
    std::vector<u64> values(args);
    ok = true;
    const u64 r = m_guest_call(fn.value(), values.data(), values.size(), m.cpu_is_64bit());
    return m.cpu_is_64bit() ? r : (r & 0xFFFFFFFFull);
}

GuestAddr OleAut32Manager::task_alloc(u64 size) {
    return m_task_memory == nullptr ? 0 : m_task_memory->allocate(size ? size : 1);
}

void OleAut32Manager::task_free(GuestAddr address) {
    if (address != 0 && m_task_memory != nullptr) m_task_memory->free(address);
}

namespace {

/// SYSTEMTIME into guest memory.
void write_systemtime(Marshaler& m, GuestAddr at, const oleaut_date::Civil& c) {
    const u16 fields[8] = {c.year, c.month, c.day_of_week, c.day, c.hour, c.minute, c.second, 0};
    for (u32 i = 0; i < 8; ++i) (void)m.write_u16(at + i * 2, fields[i]);
}

/// The text of an NLS call that wrote into the guest @p buffer (256 units).
std::optional<std::u16string> nls_text(OleAut32Manager& mgr, Marshaler& m, const char* name,
                                       std::initializer_list<u64> args, GuestAddr buffer) {
    bool ok = false;
    const u64 r = mgr.call_guest_export(m, "kernel32.dll", name, args, ok);
    if (!ok || static_cast<u32>(r) == 0) return std::nullopt;
    return guest_text::read_u16z(m.memory(), buffer, 256, guest_text::OnFault::Fail, guest_text::OnCap::Truncate);
}

} // namespace

u32 OleAut32Manager::var_bstr_from_date(Marshaler& m) {
    // HRESULT VarBstrFromDate(DATE dateIn, LCID lcid, ULONG dwFlags, BSTR* pbstrOut)
    // The DATE is XMM0 on x64 (lcid RDX, dwFlags R8, pbstrOut R9) and two
    // stack slots on x86.
    const bool is64 = m.cpu_is_64bit();
    u64 bits = 0;
    if (is64 && m.cpu() != nullptr) bits = m.cpu()->sse.xmm[0].u64_[0];
    else bits = (m.arg(0) & 0xFFFFFFFFull) | (m.arg(1) << 32);
    double date = 0;
    std::memcpy(&date, &bits, sizeof(date));
    const u32 base = is64 ? 1 : 2;
    const u32 lcid = m.arg32(base);
    const u32 flags = m.arg32(base + 1);
    const GuestAddr out = m.arg_ptr(base + 2);
    // Windows faults on a NULL pbstrOut (probe "bstrdate null-out").
    if (out == 0) return kEInvalidArg;

    const u32 nouser = flags & LOCALE_NOUSEROVERRIDE;
    const GuestAddr block = task_alloc(16 + 256 * 2);
    if (block == 0) return kEOutOfMemory;
    const GuestAddr st = block;
    const GuestAddr buffer = block + 16;
    oleaut_date::Nls nls;
    nls.locale_info = [&](u32 lctype) {
        return nls_text(*this, m, "GetLocaleInfoW", {lcid, lctype | nouser, buffer, 256}, buffer);
    };
    nls.date = [&](const oleaut_date::Civil& c, const std::u16string*) {
        write_systemtime(m, st, c);
        return nls_text(*this, m, "GetDateFormatW", {lcid, DATE_SHORTDATE | nouser, st, 0, buffer, 256}, buffer);
    };
    nls.time = [&](const oleaut_date::Civil& c) {
        write_systemtime(m, st, c);
        return nls_text(*this, m, "GetTimeFormatW", {lcid, nouser, st, 0, buffer, 256}, buffer);
    };
    const auto result = oleaut_date::bstr_from_date(date, flags, nls);
    task_free(block);
    if (result.hr != kSOk) return result.hr;
    std::vector<Byte> utf16;
    for (const char16_t c : result.text) {
        utf16.push_back(static_cast<Byte>(c & 0xFF));
        utf16.push_back(static_cast<Byte>(c >> 8));
    }
    const GuestAddr bstr = allocate_bstr_bytes(m, utf16);
    if (bstr == 0) return kEOutOfMemory;
    (void)m.write_ptr(out, bstr);
    return kSOk;
}

// =============================================================================
// OleCreatePropertyFrame
// =============================================================================
//
// HRESULT OleCreatePropertyFrame(HWND hwndOwner, UINT x, UINT y,
//     LPCOLESTR lpszCaption, ULONG cObjects, LPUNKNOWN* ppUnk, ULONG cPages,
//     LPCLSID pPageClsID, LCID lcid, DWORD dwReserved, LPVOID pvReserved)
//
// Measured (frame rows): NULL ppUnk or pPageClsID is E_INVALIDARG; no pages,
// or a page CoCreateInstance(CLSCTX_INPROC_SERVER, IID_IPropertyPage)
// refuses, is E_FAIL; the reserved arguments are not checked. Each page gets
// SetPageSite(site), GetPageInfo (cb = sizeof(PROPPAGEINFO)), SetObjects
// (cObjects, ppUnk); the frame is a modal property sheet captioned
// "<caption> Properties" whose page dialogs host the pages: Activate(page
// dialog, its client rectangle, TRUE) and Show(SW_SHOW) when the page is
// created, Apply on OK, Deactivate when it is destroyed, then the final
// Release (no SetPageSite(NULL)). The site answers GetLocaleID with lcid,
// GetPageContainer E_NOTIMPL and TranslateAccelerator S_FALSE.


namespace {

constexpr Guid kIidIPropertyPage{0xB196B28Du, 0xBAB4, 0x101A, {0xB6, 0x9C, 0x00, 0xAA, 0x00, 0x34, 0x1D, 0x07}};
constexpr Guid kIidIPropertyPageSite{0xB196B28Cu, 0xBAB4, 0x101A, {0xB6, 0x9C, 0x00, 0xAA, 0x00, 0x34, 0x1D, 0x07}};
constexpr Guid kIidIUnknown{0x00000000u, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};

// IPropertyPage vtable slots (ocidl.h IPropertyPageVtbl).
constexpr u32 kRelease = 2, kSetPageSite = 3, kActivate = 4, kDeactivate = 5, kGetPageInfo = 6, kSetObjects = 7,
              kShow = 8, kApply = 11;
constexpr u32 WM_DESTROY = 0x0002, WM_NOTIFY = 0x004E, WM_INITDIALOG = 0x0110;
constexpr u32 PSN_APPLY = 0xFFFFFF36u;
constexpr u32 PSNRET_NOERROR = 0, PSNRET_INVALID_NOCHANGEPAGE = 2;
constexpr u32 PSM_CHANGED = 0x0468;
constexpr u32 PSCB_INITIALIZED = 1;
constexpr u32 PSH_PROPTITLE = 0x1, PSH_PROPSHEETPAGE = 0x8, PSH_USECALLBACK = 0x100;
constexpr u32 PSP_DLGINDIRECT = 0x1, PSP_USETITLE = 0x8;
constexpr u32 SW_SHOW = 5;
constexpr u32 PROPPAGESTATUS_DIRTY = 1;
constexpr u32 CLSCTX_INPROC_SERVER = 1;
constexpr u32 SWP_NOSIZE = 0x1, SWP_NOZORDER = 0x4, SWP_NOACTIVATE = 0x10;
constexpr u32 DS_CONTROL = 0x0400, WS_CHILD = 0x40000000u;

struct Page {
    GuestAddr page = 0;  ///< IPropertyPage*
    GuestAddr site = 0;  ///< our IPropertyPageSite
    GuestAddr hwnd = 0;
};

struct Frame {
    u32 lcid = 0;
    i32 x = 0, y = 0;
    GuestAddr owner = 0;
    std::vector<Page> pages;
};

struct FrameState {
    std::mutex mutex;
    std::unordered_map<u32, Frame*> frames;                       ///< by id
    std::unordered_map<GuestAddr, std::pair<u32, usize>> sites;   ///< site object -> frame, page
    std::unordered_map<GuestAddr, std::pair<u32, usize>> windows; ///< page dialog -> frame, page
    u32 next_id = 1;
    GuestAddr site_vtable[2] = {};
};

FrameState& frame_state() {
    static FrameState s;
    return s;
}

thread_local Frame* t_current_frame = nullptr;

constexpr std::array<std::string_view, 7> kSiteMethods{{
    "Vitreo_PropFrameSite_QueryInterface", "Vitreo_PropFrameSite_AddRef", "Vitreo_PropFrameSite_Release",
    "Vitreo_PropFrameSite_OnStatusChange", "Vitreo_PropFrameSite_GetLocaleID",
    "Vitreo_PropFrameSite_GetPageContainer", "Vitreo_PropFrameSite_TranslateAccelerator"}};
constexpr std::array<u16, 7> kSiteArgBytes{{12, 4, 4, 8, 8, 8, 8}};

u32 vcall(OleAut32Manager& mgr, Marshaler& m, GuestAddr object, u32 slot, std::initializer_list<u64> rest) {
    const GuestAddr ps = m.cpu_is_64bit() ? 8u : 4u;
    const GuestAddr vtbl = static_cast<GuestAddr>(m.read_ptr(object).value_or(0));
    const GuestAddr fn = vtbl ? static_cast<GuestAddr>(m.read_ptr(vtbl + slot * ps).value_or(0)) : 0;
    if (fn == 0) return kEPointer;
    std::vector<u64> args{object};
    args.insert(args.end(), rest.begin(), rest.end());
    return static_cast<u32>(mgr.call_guest_pointer(m, fn, args));
}

u64 user32(OleAut32Manager& mgr, Marshaler& m, const char* name, std::initializer_list<u64> args) {
    bool ok = false;
    return mgr.call_guest_export(m, "user32.dll", name, args, ok);
}

GuestAddr site_vtable(OleAut32Manager& mgr, Marshaler& m) {
    FrameState& fs = frame_state();
    const usize b = m.cpu_is_64bit() ? 1 : 0;
    std::lock_guard lock(fs.mutex);
    if (fs.site_vtable[b] != 0) return fs.site_vtable[b];
    ThunkRegistry* thunks = mgr.thunk_registry();
    if (thunks == nullptr) return 0;
    const GuestAddr ps = m.cpu_is_64bit() ? 8u : 4u;
    const GuestAddr table = mgr.task_alloc(ps * kSiteMethods.size());
    if (table == 0) return 0;
    for (usize i = 0; i < kSiteMethods.size(); ++i) {
        auto fn = thunks->get_thunk_address("oleaut32.dll", kSiteMethods[i]);
        if (fn.is_err()) return 0;
        (void)m.write_ptr(table + static_cast<GuestAddr>(i) * ps, fn.value());
    }
    fs.site_vtable[b] = table;
    return table;
}

std::optional<std::pair<Frame*, usize>> lookup(std::unordered_map<GuestAddr, std::pair<u32, usize>>& map,
                                                GuestAddr key) {
    FrameState& fs = frame_state();
    std::lock_guard lock(fs.mutex);
    auto it = map.find(key);
    if (it == map.end()) return std::nullopt;
    auto f = fs.frames.find(it->second.first);
    if (f == fs.frames.end()) return std::nullopt;
    return std::make_pair(f->second, it->second.second);
}

/// The page dialog procedure (DLGPROC) of every frame page.
u64 page_proc(OleAut32Manager& mgr, Marshaler& m) {
    const bool is64 = m.cpu_is_64bit();
    const GuestAddr hwnd = m.arg_ptr(0);
    const u32 msg = m.arg32(1);
    const GuestAddr lparam = m.arg_ptr(3);
    FrameState& fs = frame_state();
    if (msg == WM_INITDIALOG) {
        // lParam is the PROPSHEETPAGEW; its lParam field holds frame | page.
        const u64 cookie = is64 ? m.read_u64(lparam + 48).value_or(0) : m.read_u32(lparam + 28).value_or(0);
        const u32 id = static_cast<u32>(cookie >> 16);
        const usize index = static_cast<usize>(cookie & 0xFFFF);
        Frame* frame = nullptr;
        {
            std::lock_guard lock(fs.mutex);
            auto f = fs.frames.find(id);
            if (f == fs.frames.end() || index >= f->second->pages.size()) return 0;
            frame = f->second;
            frame->pages[index].hwnd = hwnd;
            fs.windows[hwnd] = {id, index};
        }
        const GuestAddr rect = mgr.task_alloc(16);
        if (rect == 0) return 0;
        (void)user32(mgr, m, "GetClientRect", {hwnd, rect});
        const GuestAddr page = frame->pages[index].page;
        (void)vcall(mgr, m, page, kActivate, {hwnd, rect, 1});
        (void)vcall(mgr, m, page, kShow, {SW_SHOW});
        mgr.task_free(rect);
        return 0;
    }
    const auto found = lookup(fs.windows, hwnd);
    if (!found) return 0;
    const GuestAddr page = found->first->pages[found->second].page;
    if (msg == WM_NOTIFY && lparam != 0) {
        const u32 code = m.read_u32(lparam + (is64 ? 16u : 8u)).value_or(0);
        if (code == PSN_APPLY) {
            const u32 hr = vcall(mgr, m, page, kApply, {});
            const u32 result = (hr & 0x80000000u) != 0 ? PSNRET_INVALID_NOCHANGEPAGE : PSNRET_NOERROR;
            (void)user32(mgr, m, is64 ? "SetWindowLongPtrW" : "SetWindowLongW", {hwnd, 0 /*DWLP_MSGRESULT*/, result});
            return 1;
        }
        return 0;
    }
    if (msg == WM_DESTROY) {
        (void)vcall(mgr, m, page, kDeactivate, {});
        std::lock_guard lock(fs.mutex);
        fs.windows.erase(hwnd);
    }
    return 0;
}

/// PropSheetProc: PSCB_INITIALIZED places the frame at (x, y) of the owner.
u64 sheet_proc(OleAut32Manager& mgr, Marshaler& m) {
    const GuestAddr hwnd = m.arg_ptr(0);
    if (m.arg32(1) != PSCB_INITIALIZED || t_current_frame == nullptr) return 0;
    const GuestAddr point = mgr.task_alloc(8);
    if (point == 0) return 0;
    (void)m.write_u32(point, static_cast<u32>(t_current_frame->x));
    (void)m.write_u32(point + 4, static_cast<u32>(t_current_frame->y));
    if (t_current_frame->owner != 0) (void)user32(mgr, m, "ClientToScreen", {t_current_frame->owner, point});
    const i32 x = static_cast<i32>(m.read_u32(point).value_or(0));
    const i32 y = static_cast<i32>(m.read_u32(point + 4).value_or(0));
    mgr.task_free(point);
    (void)user32(mgr, m, "SetWindowPos",
                 {hwnd, 0, static_cast<u64>(static_cast<i64>(x)), static_cast<u64>(static_cast<i64>(y)), 0, 0,
                  SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE});
    return 0;
}

u64 site_method(OleAut32Manager& mgr, Marshaler& m, u32 slot) {
    const GuestAddr self = m.arg_ptr(0);
    const auto found = lookup(frame_state().sites, self);
    switch (slot) {
    case 0: {  // QueryInterface
        const GuestAddr out = m.arg_ptr(2);
        if (out == 0) return kEPointer;
        auto iid = m.read_struct<Guid>(m.arg_ptr(1));
        if (iid.is_ok() && (iid.value() == kIidIUnknown || iid.value() == kIidIPropertyPageSite)) {
            (void)m.write_ptr(out, self);
            return kSOk;
        }
        (void)m.write_ptr(out, 0);
        return kENoInterface;
    }
    case 1: return 2;  // the frame owns the site for its whole run
    case 2: return 1;
    case 3: {  // OnStatusChange(dwFlags)
        if (found && (m.arg32(1) & PROPPAGESTATUS_DIRTY) != 0) {
            const GuestAddr hwnd = found->first->pages[found->second].hwnd;
            if (hwnd != 0) {
                const u64 sheet = user32(mgr, m, "GetParent", {hwnd});
                (void)user32(mgr, m, "SendMessageW", {sheet, PSM_CHANGED, hwnd, 0});
            }
        }
        return kSOk;
    }
    case 4: {  // GetLocaleID(LCID*)
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return kEPointer;
        (void)m.write_u32(out, found ? found->first->lcid : 0);
        return kSOk;
    }
    case 5: return kENotImpl;  // GetPageContainer (measured: E_NOTIMPL, out untouched)
    case 6: return kSFalse;    // TranslateAccelerator (measured: S_FALSE)
    default: return kENotImpl;
    }
}

} // namespace

u64 OleAut32Manager::call_guest_pointer(Marshaler& m, GuestAddr fn, const std::vector<u64>& args) {
    if (fn == 0 || !m_guest_call) return kENotImpl;
    std::vector<u64> values(args);
    const u64 r = m_guest_call(fn, values.data(), values.size(), m.cpu_is_64bit());
    return m.cpu_is_64bit() ? r : (r & 0xFFFFFFFFull);
}

u32 OleAut32Manager::ole_create_property_frame(Marshaler& m) {
    const bool is64 = m.cpu_is_64bit();
    const GuestAddr ps = is64 ? 8u : 4u;
    const GuestAddr owner = m.arg_ptr(0);
    const i32 x = static_cast<i32>(m.arg32(1));
    const i32 y = static_cast<i32>(m.arg32(2));
    const GuestAddr caption_ptr = m.arg_ptr(3);
    const u32 object_count = m.arg32(4);
    const GuestAddr objects = m.arg_ptr(5);
    const u32 page_count = m.arg32(6);
    const GuestAddr clsids = m.arg_ptr(7);
    const u32 lcid = m.arg32(8);
    if (objects == 0 || clsids == 0) return kEInvalidArg;
    if (page_count == 0 || page_count > 0xFFFF) return kEFail;
    if (!m_guest_call || m_thunks == nullptr || m_task_memory == nullptr) return kEFail;

    Frame frame;
    frame.lcid = lcid;
    frame.x = x;
    frame.y = y;
    frame.owner = owner;
    FrameState& fs = frame_state();
    u32 id = 0;
    {
        std::lock_guard lock(fs.mutex);
        id = fs.next_id++;
        fs.frames[id] = &frame;
    }
    std::vector<GuestAddr> owned;  // task memory freed at the end
    const auto alloc = [&](u64 size) {
        const GuestAddr a = task_alloc(size);
        if (a != 0) owned.push_back(a);
        return a;
    };
    const auto finish = [&](u32 hr) {
        for (const Page& p : frame.pages) {
            if (p.page != 0) (void)vcall(*this, m, p.page, kRelease, {});
        }
        {
            std::lock_guard lock(fs.mutex);
            for (const Page& p : frame.pages) {
                fs.sites.erase(p.site);
                if (p.hwnd != 0) fs.windows.erase(p.hwnd);
            }
            fs.frames.erase(id);
        }
        for (const GuestAddr a : owned) task_free(a);
        return hr;
    };

    const GuestAddr vtable = site_vtable(*this, m);
    const GuestAddr scratch = alloc(64);
    if (vtable == 0 || scratch == 0) return finish(kEOutOfMemory);
    (void)m.write_struct(scratch, kIidIPropertyPage);
    std::vector<std::u16string> titles;
    std::vector<std::pair<i32, i32>> sizes;
    for (u32 i = 0; i < page_count; ++i) {
        (void)m.write_ptr(scratch + 16, 0);
        bool ok = false;
        const u32 hr = static_cast<u32>(call_guest_export(
            m, "ole32.dll", "CoCreateInstance",
            {clsids + static_cast<GuestAddr>(i) * 16, 0, CLSCTX_INPROC_SERVER, scratch, scratch + 16}, ok));
        const GuestAddr page = static_cast<GuestAddr>(m.read_ptr(scratch + 16).value_or(0));
        if (!ok || (hr & 0x80000000u) != 0 || page == 0) return finish(kEFail);
        Page entry;
        entry.page = page;
        entry.site = alloc(ps);
        if (entry.site == 0) {
            frame.pages.push_back(entry);
            return finish(kEOutOfMemory);
        }
        (void)m.write_ptr(entry.site, vtable);
        {
            std::lock_guard lock(fs.mutex);
            fs.sites[entry.site] = {id, frame.pages.size()};
        }
        frame.pages.push_back(entry);
        (void)vcall(*this, m, page, kSetPageSite, {entry.site});
        // PROPPAGEINFO: cb, pszTitle, SIZE size, pszDocString, pszHelpFile,
        // dwHelpContext (28 bytes on x86, 48 on x64).
        const GuestAddr info = scratch + 24;
        const u32 info_size = is64 ? 48u : 28u;
        std::vector<u8> zero(info_size, 0);
        (void)m.memory().write_bytes(info, zero.data(), zero.size());
        (void)m.write_u32(info, info_size);
        std::u16string title;
        i32 cx = 0, cy = 0;
        if ((vcall(*this, m, page, kGetPageInfo, {info}) & 0x80000000u) == 0) {
            const GuestAddr t = static_cast<GuestAddr>(m.read_ptr(info + ps).value_or(0));
            if (t != 0) {
                title = guest_text::read_u16z(m.memory(), t, 1024, guest_text::OnFault::Fail, guest_text::OnCap::Truncate)
                            .value_or(u"");
            }
            cx = static_cast<i32>(m.read_u32(info + 2 * ps).value_or(0));
            cy = static_cast<i32>(m.read_u32(info + 2 * ps + 4).value_or(0));
            for (const GuestAddr field : {info + ps, info + 2 * ps + 8, info + 3 * ps + 8}) {
                const GuestAddr text = static_cast<GuestAddr>(m.read_ptr(field).value_or(0));
                if (text != 0) task_free(text);
            }
        }
        titles.push_back(title);
        sizes.emplace_back(cx, cy);
        (void)vcall(*this, m, page, kSetObjects, {object_count, objects});
    }

    // One PSP_DLGINDIRECT page per property page: an empty DS_CONTROL child
    // template the size the page asked for (pixels to dialog units).
    const u32 base = static_cast<u32>(user32(*this, m, "GetDialogBaseUnits", {}));
    const i32 bx = std::max<i32>(1, static_cast<i32>(base & 0xFFFF));
    const i32 by = std::max<i32>(1, static_cast<i32>(base >> 16));
    const u32 psp_size = is64 ? 72u : 40u;  // PROPSHEETPAGEW_V1_SIZE
    const GuestAddr psp = alloc(static_cast<u64>(psp_size) * page_count);
    if (psp == 0) return finish(kEOutOfMemory);
    std::vector<u8> zero_psp(static_cast<usize>(psp_size) * page_count, 0);
    (void)m.memory().write_bytes(psp, zero_psp.data(), zero_psp.size());
    const auto wide = [&](const std::u16string& text) {
        const GuestAddr at = alloc((text.size() + 1) * 2);
        if (at == 0) return GuestAddr{0};
        for (usize i = 0; i < text.size(); ++i) (void)m.write_u16(at + static_cast<GuestAddr>(i * 2), text[i]);
        (void)m.write_u16(at + static_cast<GuestAddr>(text.size() * 2), 0);
        return at;
    };
    auto proc = m_thunks->get_thunk_address("oleaut32.dll", "Vitreo_PropFrame_PageProc");
    auto callback = m_thunks->get_thunk_address("oleaut32.dll", "Vitreo_PropFrame_SheetProc");
    if (proc.is_err() || callback.is_err()) return finish(kEFail);
    for (u32 i = 0; i < page_count; ++i) {
        const GuestAddr templ = alloc(24);
        const GuestAddr title = wide(titles[i]);
        if (templ == 0 || title == 0) return finish(kEOutOfMemory);
        // DLGTEMPLATE: style, dwExtendedStyle, cdit, x, y, cx, cy; then empty
        // menu, class and title.
        std::vector<u8> t(24, 0);
        const u32 style = WS_CHILD | DS_CONTROL;
        std::memcpy(&t[0], &style, 4);
        const i16 cx = static_cast<i16>(sizes[i].first * 4 / bx);
        const i16 cy = static_cast<i16>(sizes[i].second * 8 / by);
        std::memcpy(&t[14], &cx, 2);
        std::memcpy(&t[16], &cy, 2);
        (void)m.memory().write_bytes(templ, t.data(), t.size());
        const GuestAddr e = psp + static_cast<GuestAddr>(i) * psp_size;
        (void)m.write_u32(e, psp_size);
        (void)m.write_u32(e + 4, PSP_DLGINDIRECT | PSP_USETITLE);
        (void)m.write_ptr(e + (is64 ? 16u : 12u), templ);        // pResource
        (void)m.write_ptr(e + (is64 ? 32u : 20u), title);        // pszTitle
        (void)m.write_ptr(e + (is64 ? 40u : 24u), proc.value()); // pfnDlgProc
        (void)m.write_ptr(e + (is64 ? 48u : 28u), (static_cast<u64>(id) << 16) | i);  // lParam
    }
    // PROPSHEETHEADERW (V1): a NULL caption reads "Properties"; otherwise
    // PSH_PROPTITLE adds " Properties" (measured root_caption).
    const u32 psh_size = is64 ? 72u : 40u;  // PROPSHEETHEADERW_V1_SIZE
    const GuestAddr psh = alloc(psh_size);
    if (psh == 0) return finish(kEOutOfMemory);
    std::vector<u8> zero_psh(psh_size, 0);
    (void)m.memory().write_bytes(psh, zero_psh.data(), zero_psh.size());
    std::u16string caption;
    if (caption_ptr != 0)
        caption = guest_text::read_u16z(m.memory(), caption_ptr, 1024, guest_text::OnFault::Fail, guest_text::OnCap::Truncate)
                      .value_or(u"");
    const GuestAddr caption_text = wide(caption_ptr != 0 ? caption : u"Properties");
    if (caption_text == 0) return finish(kEOutOfMemory);
    (void)m.write_u32(psh, psh_size);
    (void)m.write_u32(psh + 4, PSH_PROPSHEETPAGE | PSH_USECALLBACK | (caption_ptr != 0 ? PSH_PROPTITLE : 0));
    (void)m.write_ptr(psh + 8, owner);                                  // hwndParent
    (void)m.write_ptr(psh + (is64 ? 32u : 20u), caption_text);          // pszCaption
    (void)m.write_u32(psh + (is64 ? 40u : 24u), page_count);            // nPages
    (void)m.write_ptr(psh + (is64 ? 56u : 32u), psp);                   // ppsp
    (void)m.write_ptr(psh + (is64 ? 64u : 36u), callback.value());      // pfnCallback
    Frame* previous = t_current_frame;
    t_current_frame = &frame;
    bool ok = false;
    const i64 result = static_cast<i64>(call_guest_export(m, "comctl32.dll", "PropertySheetW", {psh}, ok));
    t_current_frame = previous;
    const bool failed = !ok || (is64 ? result < 0 : static_cast<i32>(result) < 0);
    return finish(failed ? kEFail : kSOk);
}

// =============================================================================
// Export rows
// =============================================================================

void append_date_frame_exports(DllExports& exports, OleAut32Manager& mgr) {
    // #184 INT SystemTimeToVariantTime(LPSYSTEMTIME lpSystemTime, DOUBLE* pvtime)
    exports.entries.push_back(ExportEntry{
        "SystemTimeToVariantTime", 184,
        [](Marshaler& m) {
            const GuestAddr st = m.arg_ptr(0);
            const GuestAddr out = m.arg_ptr(1);
            // A NULL pointer faults on Windows (probe st2vt null-st / null-out).
            if (st == 0 || out == 0) {
                m.set_return(0);
                return;
            }
            oleaut_date::Civil c;
            u16 f[8] = {};
            for (u32 i = 0; i < 8; ++i) f[i] = m.read_u16(st + i * 2).value_or(0);
            c.year = f[0]; c.month = f[1]; c.day_of_week = f[2]; c.day = f[3];
            c.hour = f[4]; c.minute = f[5]; c.second = f[6];
            const auto v = oleaut_date::system_time_to_variant(c);
            if (!v) {
                m.set_return(0);  // FALSE, *pvtime untouched
                return;
            }
            u64 bits = 0;
            std::memcpy(&bits, &*v, 8);
            (void)m.write_u64(out, bits);
            m.set_return(1);
        },
        8});
    // #114 HRESULT VarBstrFromDate(DATE, LCID, ULONG, BSTR*): 20 bytes on x86.
    exports.entries.push_back(ExportEntry{
        "VarBstrFromDate", 114, [&mgr](Marshaler& m) { m.set_return(mgr.var_bstr_from_date(m)); }, 20});
    // #417 OleCreatePropertyFrame: 11 arguments, 44 bytes on x86.
    exports.entries.push_back(ExportEntry{
        "OleCreatePropertyFrame", 417, [&mgr](Marshaler& m) { m.set_return(mgr.ole_create_property_frame(m)); }, 44});
    exports.entries.push_back(ExportEntry{
        "Vitreo_PropFrame_PageProc", 0, [&mgr](Marshaler& m) { m.set_return(page_proc(mgr, m)); }, 16});
    exports.entries.push_back(ExportEntry{
        "Vitreo_PropFrame_SheetProc", 0, [&mgr](Marshaler& m) { m.set_return(sheet_proc(mgr, m)); }, 12});
    for (u32 i = 0; i < kSiteMethods.size(); ++i) {
        exports.entries.push_back(ExportEntry{std::string(kSiteMethods[i]), 0,
                                              [&mgr, i](Marshaler& m) { m.set_return(site_method(mgr, m, i)); },
                                              kSiteArgBytes[i]});
    }
}

} // namespace vitreo::winapi::oleaut32
