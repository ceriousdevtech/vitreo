// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_handler_registry.hpp
/// @brief process-local scheme / byte-stream handler registrations
/// (MFRegisterLocalSchemeHandler, MFRegisterLocalByteStreamHandler) and the
/// registry lookup of handler CLSIDs, in the order the source resolver asks them.
///
/// Contract sources: Learn MFRegisterLocalSchemeHandler,
/// MFRegisterLocalByteStreamHandler, "Scheme Handlers and Byte-Stream
/// Handlers" (HKLM / HKCU SOFTWARE\Microsoft\Windows Media
/// Foundation\SchemeHandlers and ByteStreamHandlers: a key per scheme,
/// extension or MIME type, one value per handler CLSID); the recorded rows
/// of tests/oracle_data/mf_m5_source_probe{64,32}.expected "== Local
/// handlers" and "== Handler registry".
///
/// Recorded rules: a NULL activate, or both names NULL, is E_INVALIDARG; a
/// name is kept as given (an extension without the dot, a scheme without
/// the colon, never match); registering the same name again replaces the
/// entry, the replaced activate gets ShutdownObject and its reference is
/// released ("registration calls into the activates calls=1: aShutdown",
/// "activate refs after registration: bytestream=3 scheme=2"); matching
/// ignores case; locals come before the registry; the last MFShutdown drops
/// them all ("activate refs after restart: bytestream=0 scheme=0").
/// Threading: one mutex; no guest call is made with it held.

#pragma once

#include <vitreo/common.hpp>
#include "winapi/media/mfplat/mf_object_table.hpp"
#include "winapi/media/mfplat/mf_services.hpp"

#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace vitreo::winapi::inline mfplat {

class MfHandlerRegistry {
public:
    explicit MfHandlerRegistry(MfRuntime& rt) : m_rt(rt) {}

    /// MFRegisterLocalSchemeHandler(szScheme, pActivate).
    [[nodiscard]] u32 register_local_scheme(Marshaler& m, GuestAddr scheme, GuestAddr activate);
    /// MFRegisterLocalByteStreamHandler(szFileExtension, szMimeType, pActivate).
    [[nodiscard]] u32 register_local_byte_stream(Marshaler& m, GuestAddr ext, GuestAddr mime, GuestAddr activate);
    /// Every local registration released (the last MFShutdown).
    void drop_locals(Marshaler& m);

    struct Candidate {
        enum class Kind : u8 { Local, Registry } kind{Kind::Local};
        GuestAddr activate{0};  ///< Local: one reference the caller releases
        MfGuid clsid{};         ///< Registry: the handler class
    };
    /// Handlers for @p scheme (with its colon): the locals (unless
    /// @p skip_locals), then HKCU, then HKLM SchemeHandlers\<scheme> values.
    [[nodiscard]] std::vector<Candidate> scheme_candidates(Marshaler& m, std::u16string_view scheme, bool skip_locals);
    /// Byte-stream handlers for @p ext (with its dot) or @p mime, same order.
    [[nodiscard]] std::vector<Candidate> byte_stream_candidates(Marshaler& m, std::u16string_view ext,
                                                                std::u16string_view mime, bool skip_locals);
    /// The locally registered scheme names / MIME types (for
    /// MFGetSupportedSchemes / MFGetSupportedMimeTypes: recorded "after local
    /// registration: vitreoprobe:=yes").
    [[nodiscard]] std::vector<std::u16string> local_schemes() const;
    [[nodiscard]] std::vector<std::u16string> local_mime_types() const;
    [[nodiscard]] usize local_count() const;

    [[nodiscard]] static std::u16string lower(std::u16string_view s);

private:
    struct Local {
        std::u16string ext, mime;  ///< byte-stream entries (either may be empty)
        std::u16string scheme;     ///< scheme entries
        GuestAddr activate{0};     ///< one reference
    };
    void registry_values(Marshaler& m, std::u16string_view sub, std::vector<Candidate>& out);
    MfRuntime& m_rt;
    mutable std::mutex m_mutex;
    std::vector<Local> m_schemes;
    std::vector<Local> m_byte_streams;
};

} // namespace vitreo::winapi::mfplat
