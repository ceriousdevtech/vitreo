#include "winspool.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include <cstdio>

namespace vitreo::winapi::inline winspool {

void WinspoolManager::impl_ClosePrinter(Marshaler& m) {
    // The capsule has no printers, so OpenPrinter never hands out a handle
    // and every handle here is invalid: FALSE with ERROR_INVALID_HANDLE
    // (Learn ClosePrinter), not a success for a printer that never existed.
    (void)m.arg(0); // hPrinter
    set_last_error(error_codes::ERROR_INVALID_HANDLE);
    m.set_return(0);
}

void WinspoolManager::impl_OpenPrinterA(Marshaler& m) {
    impl_OpenPrinterW(m);
}

void WinspoolManager::impl_OpenPrinterW(Marshaler& m) {
    // BOOL OpenPrinterW(LPWSTR pPrinterName, LPHANDLE phPrinter,
    //                   LPPRINTER_DEFAULTS pDefault)
    // Capsule has no printers: fail, but honor out-param contracts.
    (void)m.arg(0); // pPrinterName
    const GuestAddr ph_printer = m.arg_ptr(1);
    (void)m.arg(2); // pDefault
    if (ph_printer == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    (void)m.write_ptr(ph_printer, 0);
    VITREO_TRACE("[winspool] OpenPrinterW -> FALSE (no printers)\n");
    set_last_error(error_codes::ERROR_INVALID_PRINTER_NAME);
    m.set_return(0); // FALSE
}

void WinspoolManager::impl_DocumentPropertiesA(Marshaler& m) {
    impl_DocumentPropertiesW(m);
}

void WinspoolManager::impl_DocumentPropertiesW(Marshaler& m) {
    for (int i = 0; i < 6; i++) (void)m.arg(i);
    VITREO_TRACE("[winspool] DocumentPropertiesW -> -1 (error)\n");
    m.set_return(static_cast<u64>(static_cast<u32>(-1)));
}

namespace {

// ------------------------------------------------------------------------
// Wave 6: no-printers stubs
// ------------------------------------------------------------------------
// BOOL EnumPrinters{A,W}(DWORD Flags, LPTSTR Name, DWORD Level, LPBYTE
// pPrinterEnum, DWORD cbBuf, LPDWORD pcbNeeded, LPDWORD pcReturned).
// Measured (winspool_noprinter_probe, x86 = x64, A = W): levels 0, 1, 2, 4
// and 5 are accepted, any other is ERROR_INVALID_LEVEL; a NULL pcbNeeded or
// pcReturned is ERROR_INVALID_PARAMETER; both leave the outputs untouched.
// An enumeration that finds nothing (flags 0 on Windows; every enumeration in
// a capsule, which has no printers) is TRUE with *pcbNeeded = *pcReturned = 0
// and the last error set to 0.
void winspool_enum_printers(Marshaler& m) {
    (void)m.arg(0);  // Flags
    (void)m.arg(1);  // Name
    const u32 level = static_cast<u32>(m.arg(2));
    (void)m.arg(3);  // pPrinterEnum
    (void)m.arg(4);  // cbBuf
    const GuestAddr needed = m.arg_ptr(5);
    const GuestAddr returned = m.arg_ptr(6);
    if (level != 0 && level != 1 && level != 2 && level != 4 && level != 5) {
        set_last_error(error_codes::ERROR_INVALID_LEVEL);
        m.set_return(0);
        return;
    }
    if (needed == 0 || returned == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    (void)m.write_u32(needed, 0);
    (void)m.write_u32(returned, 0);
    set_last_error(0);
    m.set_return(1);
}

// Printer-handle functions: OpenPrinter never hands out a handle (no
// printers), so every handle is invalid: 0 / FALSE with ERROR_INVALID_HANDLE
// for a NULL or unknown handle, WritePrinter's *pcWritten untouched
// (winspool_noprinter_probe "null"/"bogus", x86 = x64).
template <u32 kArgs>
void winspool_invalid_printer_handle(Marshaler& m) {
    for (u32 i = 0; i < kArgs; ++i) (void)m.arg(i);
    set_last_error(error_codes::ERROR_INVALID_HANDLE);
    m.set_return(0);
}

// BOOL GetJobW(HANDLE hPrinter, DWORD JobId, DWORD Level, LPBYTE pJob,
//              DWORD cbBuf, LPDWORD pcbNeeded). OpenPrinter never hands out a
// printer handle here (no printers), so every handle is invalid: FALSE with
// ERROR_INVALID_HANDLE and *pcbNeeded untouched, as Windows answers a NULL or
// unknown handle (gimp_misc_probe "GetJobW", x86 = x64).
void winspool_GetJobW(Marshaler& m) {
            for (u32 i = 0; i < 6; ++i) (void)m.arg(i);
            set_last_error(error_codes::ERROR_INVALID_HANDLE);
            m.set_return(0);
}

// Learn: EnumPorts enumerates print ports; may succeed with zero ports.
// Empty success matches EnumPrintersW -- pcbNeeded/pcReturned = 0, TRUE.
void winspool_enum_ports(Marshaler& m) {
        (void)m.arg(0); // pName (NULL = local)
        (void)m.arg(1); // Level (1 or 2)
        (void)m.arg(2); // pPorts
        (void)m.arg(3); // cbBuf
        GuestAddr needed = m.arg_ptr(4);
        GuestAddr returned = m.arg_ptr(5);
        if (needed) (void)m.write_u32(needed, 0);
        if (returned) (void)m.write_u32(returned, 0);
        m.set_return(1); // TRUE
}

void winspool_DeviceCapabilitiesW(Marshaler& m) {
            for (u32 i = 0; i < 5; ++i) (void)m.arg(i);
            m.set_return(static_cast<u64>(static_cast<u32>(-1)));
}

void winspool_GetPrinterDriverW(Marshaler& m) {
            for (u32 i = 0; i < 5; ++i) (void)m.arg(i);
            GuestAddr needed = m.arg_ptr(5);
            if (needed) (void)m.write_u32(needed, 0);
            set_last_error(error_codes::ERROR_INVALID_HANDLE);
            m.set_return(0);
}

void winspool_GetPrinterW(Marshaler& m) {
            (void)m.arg(0); (void)m.arg(1); (void)m.arg(2); (void)m.arg(3);
            GuestAddr needed = m.arg_ptr(4);
            if (needed) (void)m.write_u32(needed, 0);
            set_last_error(error_codes::ERROR_INVALID_HANDLE);
            m.set_return(0);
}

void winspool_GetDefaultPrinterW(Marshaler& m) {
            (void)m.arg_ptr(0);
            GuestAddr sz = m.arg_ptr(1);
            if (sz) (void)m.write_u32(sz, 1);
            set_last_error(error_codes::ERROR_FILE_NOT_FOUND);
            m.set_return(0);
}

constexpr ExportRow<WinspoolManager> kWinspoolExports[] = {
    row<WinspoolManager, &WinspoolManager::impl_ClosePrinter>("ClosePrinter", 0, 4),
    row<WinspoolManager, &WinspoolManager::impl_OpenPrinterA>("OpenPrinterA", 0, 12),
    row<WinspoolManager, &WinspoolManager::impl_OpenPrinterW>("OpenPrinterW", 0, 12),
    row<WinspoolManager, &WinspoolManager::impl_DocumentPropertiesA>("DocumentPropertiesA", 0, 24),
    row<WinspoolManager, &WinspoolManager::impl_DocumentPropertiesW>("DocumentPropertiesW", 0, 24),
    row<WinspoolManager, winspool_enum_printers>("EnumPrintersA", 0, 28),
    row<WinspoolManager, winspool_enum_printers>("EnumPrintersW", 0, 28),
    row<WinspoolManager, winspool_invalid_printer_handle<3>>("StartDocPrinterA", 0, 12),
    row<WinspoolManager, winspool_invalid_printer_handle<3>>("StartDocPrinterW", 0, 12),
    row<WinspoolManager, winspool_invalid_printer_handle<1>>("EndDocPrinter", 0, 4),
    row<WinspoolManager, winspool_invalid_printer_handle<1>>("StartPagePrinter", 0, 4),
    row<WinspoolManager, winspool_invalid_printer_handle<1>>("EndPagePrinter", 0, 4),
    row<WinspoolManager, winspool_invalid_printer_handle<4>>("WritePrinter", 0, 16),
    row<WinspoolManager, winspool_enum_ports>("EnumPortsA", 0, 24),
    row<WinspoolManager, winspool_enum_ports>("EnumPortsW", 0, 24),
    row<WinspoolManager, winspool_DeviceCapabilitiesW>("DeviceCapabilitiesW", 0, 20),
    row<WinspoolManager, winspool_GetPrinterDriverW>("GetPrinterDriverW", 0, 24),
    row<WinspoolManager, winspool_GetPrinterW>("GetPrinterW", 0, 20),
    row<WinspoolManager, winspool_GetJobW>("GetJobW", 0, 24),
    row<WinspoolManager, winspool_GetDefaultPrinterW>("GetDefaultPrinterW", 203, 8),
};

}  // namespace

DllExports create_winspool_thunks(WinspoolManager& mgr) {
    DllExports exports;
    exports.entries.reserve(9);

    append_rows(exports, kWinspoolExports, mgr);

    return exports;
}

} // namespace vitreo::winapi::winspool
