#pragma once
/// @file shell_association.hpp
/// @brief HKCR association commands for ShellExecute: URL protocols
/// (HKCR\<scheme> with "URL Protocol") and documents (.ext -> ProgID), the
/// verb choice, and the command-line substitution. Values measured in
/// tools/oracle_probe/shell_assoc_probe.expected (identical x86 / x64).

#include <vitreo/common.hpp>

#include <string>
#include <string_view>
#include <vector>

namespace vitreo::winapi::inline shell32 {

/// The verb command of a class, or why there is none.
struct ShellAssociation {
    enum class Status {
        Found,
        /// No class, no "URL Protocol" on a scheme class, or no shell verbs:
        /// ShellExecute returns 5 with last error 0x80004021
        /// (shell_assoc_probe se_noscheme, se_no_url_protocol,
        /// see_doc_noassoc_noui, se_url_noshell).
        NoAssociation,
        /// The class has verbs but not the requested (or the shell key's
        /// default) one: SE_ERR_NOASSOC (31), ERROR_NO_ASSOCIATION
        /// (se_url_edit, se_doc_badverb, se_doc_default_ghost).
        NoVerb,
        /// The verb runs through DelegateExecute (a COM handler).
        Unsupported,
    };
    Status status = Status::NoAssociation;
    /// The command\(default) value, REG_EXPAND_SZ already expanded.
    std::string command;
};

/// The RFC 3986 scheme of @p target, lowercased, when it is longer than one
/// character (so "C:\x" is a path); empty when @p target is not a URL.
[[nodiscard]] std::string shell_url_scheme(std::string_view target);

/// Returns the URL without trailing ASCII space, tab, CR or LF.
[[nodiscard]] std::string_view trim_shell_url_suffix(std::string_view url);

/// The URL handed to the handler: scheme lowercased, trailing whitespace
/// dropped, an empty path after an authority becomes "/", and dot segments
/// are removed from the path (shell_assoc_probe se_canon_*).
[[nodiscard]] std::string canonical_shell_url(std::string_view url);

/// Expands an association command: %1 and %L are @p target, %* the raw
/// parameters, %2..%9 the parameters split by CommandLineToArgvW rules
/// (empty when absent), %% a percent sign; any other %x is copied as is
/// (se_subst). Returns false with @p unsupported set for a shell placeholder
/// this runtime does not implement (%0 %D %H %I %S %U %V %W).
[[nodiscard]] bool substitute_association_command(
    std::string_view command, std::string_view target,
    std::string_view parameters, const std::vector<std::string>& arguments,
    std::string& out, char& unsupported);

/// Splits a command line into its program (the leading quoted token, else
/// the text up to the first blank) and the rest, without the separating
/// blanks.
void split_association_command(std::string_view command, std::string& program,
                               std::string& rest);

} // namespace vitreo::winapi::shell32
