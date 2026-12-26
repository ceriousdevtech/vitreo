/// @file error.cpp
/// @brief GetLastError/SetLastError and the system message table

#include "error.hpp"

#include <cstdio>
#include <cstring>
#include <unordered_map>

namespace vitreo::winapi {

// =============================================================================
// Win32 Error Message Lookup
// =============================================================================

static const std::unordered_map<u32, const char*> k_error_messages = {
#include "crypto_error_messages.inc"
#include "com_error_messages.inc"
    {0,     "The operation completed successfully."},
    {1,     "Incorrect function."},
    {2,     "The system cannot find the file specified."},
    {3,     "The system cannot find the path specified."},
    {4,     "The system cannot open the file."},
    {5,     "Access is denied."},
    {6,     "The handle is invalid."},
    {8,     "Not enough memory resources are available to process this command."},
    {14,    "Not enough storage is available to complete this operation."},
    {15,    "The system cannot find the drive specified."},
    {17,    "The system cannot move the file to a different disk drive."},
    {18,    "There are no more files."},
    {21,    "The device is not ready."},
    {29,    "The system cannot write to the specified device."},
    {30,    "The system cannot read from the specified device."},
    {32,    "The process cannot access the file because it is being used by another process."},
    {33,    "The process cannot access the file because another process has locked a portion of the file."},
    {36,    "Too many files opened for sharing."},
    {50,    "The request is not supported."},
    {80,    "The file exists."},
    {87,    "The parameter is incorrect."},
    {109,   "The pipe has been ended."},
    {111,   "The file name is too long."},
    {112,   "There is not enough space on the disk."},
    {120,   "This function is not supported on this system."},
    {122,   "The data area passed to a system call is too small."},
    {123,   "The filename, directory name, or volume label syntax is incorrect."},
    {126,   "The specified module could not be found."},
    {127,   "The specified procedure could not be found."},
    {145,   "The directory is not empty."},
    {170,   "The requested resource is in use."},
    {183,   "Cannot create a file when that file already exists."},
    {193,   "%1 is not a valid Win32 application."},
    {206,   "The filename or extension is too long."},
    {232,   "The pipe is being closed."},
    {234,   "More data is available."},
    {267,   "The directory name is invalid."},
    {534,   "Arithmetic result exceeded 32 bits."},
    {1008,  "An attempt was made to reference a token that does not exist."},
    {1150,  "The specified program is not a Windows or MS-DOS program."},
    {1223,  "The operation was canceled by the user."},
    {1314,  "A required privilege is not held by the client."},
    {1332,  "No mapping between account names and security IDs was done."},
    {1337,  "The security ID structure is invalid."},
    {10054, "An existing connection was forcibly closed by the remote host."},
    {10060, "A connection attempt failed because the connected party did not properly respond."},
    {10061, "No connection could be made because the target machine actively refused it."},
};

const char* lookup_error_message(u32 code) {
    auto it = k_error_messages.find(code);
    if (it != k_error_messages.end()) return it->second;
    return nullptr;
}

// =============================================================================
// Error Management Functions
// =============================================================================

u32 get_last_error() noexcept {
    return g_last_error;
}

void set_last_error(u32 error_code) noexcept {
    g_last_error = error_code;
}

u32* last_error_slot() noexcept { return &g_last_error; }

} // namespace vitreo::winapi
