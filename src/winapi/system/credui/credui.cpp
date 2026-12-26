/// @file credui.cpp
/// @brief CredUIPromptForWindowsCredentialsW/A -- no credential-provider UI.

#include "credui.hpp"

#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/advapi32/security/credentials.hpp"

#include <cstdio>
#include <mutex>
#include <string>

namespace vitreo::winapi::inline credui {
namespace {

constexpr u32 CREDUIWIN_IN_CRED_ONLY = 0x20;

void cred_ui_prompt_for_windows_credentials(Marshaler& m) {
    const GuestAddr auth_package = m.arg_ptr(2);
    const GuestAddr in_auth_buffer = m.arg_ptr(3);
    const GuestAddr out_auth_buffer = m.arg_ptr(5);
    const GuestAddr out_auth_buffer_size = m.arg_ptr(6);
    const u32 flags = static_cast<u32>(m.arg(8));

    if (auth_package == 0 || out_auth_buffer == 0 || out_auth_buffer_size == 0) {
        m.set_return(error_codes::ERROR_INVALID_PARAMETER);
        return;
    }
    // Learn: CREDUIWIN_IN_CRED_ONLY with a null pvInAuthBuffer fails.
    if ((flags & CREDUIWIN_IN_CRED_ONLY) != 0 && in_auth_buffer == 0) {
        m.set_return(error_codes::ERROR_INVALID_PARAMETER);
        return;
    }

    // Learn: ERROR_SUCCESS on submit; ERROR_CANCELLED if the user cancels.
    // Vitreo has no credential-provider UI, so cancel and do not
    // invent a packed credential BLOB.
    (void)m.write_ptr(out_auth_buffer, 0);
    (void)m.write_u32(out_auth_buffer_size, 0);
    m.set_return(error_codes::ERROR_CANCELLED);
}

// DWORD CredUIPromptForCredentials{W,A}(PCREDUI_INFO pUiInfo,
//     PCTSTR pszTargetName, PCtxtHandle pContext, DWORD dwAuthError,
//     PTSTR pszUserName, ULONG ulUserNameBufferSize, PTSTR pszPassword,
//     ULONG ulPasswordBufferSize, BOOL* save, DWORD dwFlags) -- stdcall 40.
//
// Vitreo never collects credentials: where Windows would show the dialog,
// it behaves as Windows does when no interactive desktop can show it (an
// ssh / service logon). That case and the argument checks were measured on
// Windows 11 (wine_staples_security_probe credui_*, x86 = x64):
//  - pContext not NULL, or a CREDUI_INFO whose cbSize is not
//    sizeof(CREDUI_INFO): ERROR_INVALID_PARAMETER, last error untouched;
//  - a flag outside CREDUI_FLAGS_PROMPT_VALID (wincred.h), ALWAYS_SHOW_UI
//    without GENERIC_CREDENTIALS, two of REQUIRE_SMARTCARD /
//    REQUIRE_CERTIFICATE / EXCLUDE_CERTIFICATES, USERNAME_TARGET with
//    GENERIC, or PERSIST with DO_NOT_PERSIST: ERROR_INVALID_FLAGS;
//  - a NULL target (unless DO_NOT_PERSIST with a message and caption, Learn):
//    ERROR_INVALID_PARAMETER, last error ERROR_MOD_NOT_FOUND; an empty or
//    long generic target is accepted;
//  - a NULL user name or password buffer, or a NULL save with
//    SHOW_SAVE_CHECK_BOX: ERROR_INVALID_PARAMETER, last error untouched;
//  - then the desktop is unavailable (last error ERROR_ACCESS_DENIED): a
//    zero-length user name or password buffer is ERROR_INVALID_PARAMETER,
//    anything else ERROR_CANCELLED with every buffer left as it was.
// Learn's other limits (target, message and caption lengths) apply too.
// A GENERIC prompt without ALWAYS_SHOW_UI is answered from a stored
// credential without any dialog; that path is not implemented.
template <bool Wide>
void cred_ui_prompt_for_credentials(Marshaler& m) {
    constexpr u32 kErrorInvalidFlags = 1004;
    constexpr u32 kErrorModNotFound = 126;
    constexpr u32 kErrorAccessDenied = 5;
    constexpr u32 kErrorNoSuchLogonSession = 1312;
    constexpr u32 INCORRECT_PASSWORD = 0x1, DO_NOT_PERSIST = 0x2, REQUEST_ADMINISTRATOR = 0x4,
                  EXCLUDE_CERTIFICATES = 0x8, REQUIRE_CERTIFICATE = 0x10,
                  SHOW_SAVE_CHECK_BOX = 0x40, ALWAYS_SHOW_UI = 0x80, REQUIRE_SMARTCARD = 0x100,
                  PASSWORD_ONLY_OK = 0x200, VALIDATE_USERNAME = 0x400,
                  COMPLETE_USERNAME = 0x800, PERSIST = 0x1000, SERVER_CREDENTIAL = 0x4000,
                  EXPECT_CONFIRMATION = 0x20000, GENERIC_CREDENTIALS = 0x40000,
                  USERNAME_TARGET_CREDENTIALS = 0x80000, KEEP_USERNAME = 0x100000;
    constexpr u32 PROMPT_VALID =
        INCORRECT_PASSWORD | DO_NOT_PERSIST | REQUEST_ADMINISTRATOR | EXCLUDE_CERTIFICATES |
        REQUIRE_CERTIFICATE | SHOW_SAVE_CHECK_BOX | ALWAYS_SHOW_UI | REQUIRE_SMARTCARD |
        PASSWORD_ONLY_OK | VALIDATE_USERNAME | COMPLETE_USERNAME | PERSIST | SERVER_CREDENTIAL |
        EXPECT_CONFIRMATION | GENERIC_CREDENTIALS | USERNAME_TARGET_CREDENTIALS | KEEP_USERNAME;
    constexpr u32 kMaxMessage = 1024, kMaxCaption = 128;
    constexpr u32 kMaxDomainTarget = 256 + 1 + 80, kMaxGenericTarget = 32767;

    const GuestAddr ui = m.arg_ptr(0);
    const GuestAddr target = m.arg_ptr(1);
    const GuestAddr context = m.arg_ptr(2);
    (void)m.arg32(3);  // dwAuthError: only shapes the dialog
    const GuestAddr user = m.arg_ptr(4);
    const u32 user_size = m.arg32(5);
    const GuestAddr password = m.arg_ptr(6);
    const u32 password_size = m.arg32(7);
    const GuestAddr save = m.arg_ptr(8);
    const u32 flags = m.arg32(9);
    const bool is64 = m.cpu_is_64bit();
    const u32 ptr = is64 ? 8u : 4u;

    auto text_length = [&](GuestAddr at, u32 limit) -> u32 {
        u32 n = 0;
        while (n <= limit) {
            const u32 c = Wide ? m.read_u16(at + n * 2).value_or(0) : m.read_u8(at + n).value_or(0);
            if (c == 0) break;
            ++n;
        }
        return n;
    };
    auto fail = [&](u32 status) { m.set_return(status); };

    if (context != 0) return fail(error_codes::ERROR_INVALID_PARAMETER);
    GuestAddr message = 0, caption = 0;
    if (ui != 0) {
        // CREDUI_INFO {cbSize; hwndParent; pszMessageText; pszCaptionText; hbmBanner}
        if (m.read_u32(ui).value_or(0) != 5 * ptr) return fail(error_codes::ERROR_INVALID_PARAMETER);
        message = static_cast<GuestAddr>(m.read_ptr(ui + 2 * ptr).value_or(0));
        caption = static_cast<GuestAddr>(m.read_ptr(ui + 3 * ptr).value_or(0));
    }
    const u32 certificate_kinds = ((flags & REQUIRE_SMARTCARD) != 0) +
                                  ((flags & REQUIRE_CERTIFICATE) != 0) +
                                  ((flags & EXCLUDE_CERTIFICATES) != 0);
    if ((flags & ~PROMPT_VALID) != 0 ||
        ((flags & ALWAYS_SHOW_UI) != 0 && (flags & GENERIC_CREDENTIALS) == 0) ||
        certificate_kinds > 1 ||
        ((flags & USERNAME_TARGET_CREDENTIALS) != 0 && (flags & GENERIC_CREDENTIALS) != 0) ||
        ((flags & PERSIST) != 0 && (flags & DO_NOT_PERSIST) != 0)) {
        return fail(kErrorInvalidFlags);
    }
    if (target == 0) {
        if ((flags & DO_NOT_PERSIST) == 0 || message == 0 || caption == 0) {
            set_last_error(kErrorModNotFound);
            return fail(error_codes::ERROR_INVALID_PARAMETER);
        }
    } else {
        const bool generic = (flags & GENERIC_CREDENTIALS) != 0;
        const u32 limit = generic ? kMaxGenericTarget : kMaxDomainTarget;
        const u32 length = text_length(target, limit);
        if (length > limit || (!generic && length == 0)) return fail(error_codes::ERROR_INVALID_PARAMETER);
    }
    if ((message != 0 && text_length(message, kMaxMessage) > kMaxMessage) ||
        (caption != 0 && text_length(caption, kMaxCaption) > kMaxCaption)) {
        return fail(error_codes::ERROR_INVALID_PARAMETER);
    }
    if (user == 0 || password == 0 || ((flags & SHOW_SAVE_CHECK_BOX) != 0 && save == 0)) {
        return fail(error_codes::ERROR_INVALID_PARAMETER);
    }

    if (target != 0 && (flags & GENERIC_CREDENTIALS) != 0 && (flags & ALWAYS_SHOW_UI) == 0) {
        std::u16string name;
        for (u32 i = 0; i < kMaxGenericTarget; ++i) {
            const u32 c = Wide ? m.read_u16(target + i * 2).value_or(0) : m.read_u8(target + i).value_or(0);
            if (c == 0) break;
            name.push_back(static_cast<char16_t>(c));
        }
        if (generic_credential_exists(name)) {
            static std::once_flag once;
            std::call_once(once, [] {
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED credui!CredUIPromptForCredentials: "
                                     "answering from a stored generic credential\n");
            });
            return fail(kErrorNoSuchLogonSession);
        }
    }

    // Where the dialog would appear: Vitreo shows no credential prompt.
    static std::once_flag declined;
    std::call_once(declined, [] {
        std::fprintf(stderr, "[vitreo] credui!CredUIPromptForCredentials: no credential prompt "
                             "is shown; answering as Windows does without a desktop "
                             "(ERROR_CANCELLED)\n");
    });
    set_last_error(kErrorAccessDenied);
    if (user_size == 0 || password_size == 0) return fail(error_codes::ERROR_INVALID_PARAMETER);
    fail(error_codes::ERROR_CANCELLED);
}

constexpr ExportRow<void> kCreduiExports[] = {
    row<void, cred_ui_prompt_for_credentials<true>>("CredUIPromptForCredentialsW", 0, 40),
    row<void, cred_ui_prompt_for_credentials<false>>("CredUIPromptForCredentialsA", 0, 40),
    row<void, cred_ui_prompt_for_windows_credentials>("CredUIPromptForWindowsCredentialsW", 0, 36),
    row<void, cred_ui_prompt_for_windows_credentials>("CredUIPromptForWindowsCredentialsA", 0, 36),
};

}  // namespace

DllExports create_credui_thunks() {
    DllExports exports;
    append_rows(exports, kCreduiExports);
    return exports;
}

}  // namespace vitreo::winapi::credui
