// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_source_resolver.hpp
/// @brief the source resolver (IMFSourceResolver, sync and async, cancel),
/// the built-in byte-stream handlers (IMFByteStreamHandler per container) and
/// the file: scheme handler (IMFSchemeHandler).
///
/// Contract sources: Learn IMFSourceResolver (CreateObjectFromURL,
/// CreateObjectFromByteStream, Begin / End, CancelObjectCreation),
/// "Source Resolver", "Scheme Handlers and Byte-Stream Handlers",
/// IMFByteStreamHandler, IMFSchemeHandler, MF_RESOLUTION_FLAGS (mfidl.h);
/// every rule Learn leaves open from tests/oracle_data/
/// mf_m5_source_probe{64,32}.expected "== Resolver sync", "== Resolver
/// async", "== Resolver URLs", "== Resolver byte streams", "== Local
/// handlers", "== Handler registry".
///
/// Resolution order (recorded): the local handlers (unless
/// MF_RESOLUTION_DISABLE_LOCAL_PLUGINS), the registry (HKCU, HKLM), then
/// Vitreo's built-in handlers, which are not registry entries (Windows'
/// handler CLSIDs have no SDK name). A handler refusing with
/// MF_E_UNSUPPORTED_SCHEME / MF_E_UNSUPPORTED_BYTESTREAM_TYPE passes to the
/// next; any other failure ends the resolution. Network schemes have no
/// handler: MF_E_UNSUPPORTED_SCHEME (decision 11; Windows connects and fails
/// c00d0035).
///
/// Threading: synchronous calls run on the caller's guest thread; the
/// Begin* operations run on MFASYNC_CALLBACK_QUEUE_STANDARD (a guest
/// worker). A guest handler is called with no lock held and waited for on
/// the calling thread.

#pragma once

#include <vitreo/common.hpp>
#include "media/contracts/demuxer.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_property_store.hpp"

#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace vitreo::winapi::inline mfsrc {

/// MF_RESOLUTION_FLAGS (mfidl.h).
namespace mfres {
inline constexpr u32 kMediaSource = 0x1;
inline constexpr u32 kByteStream = 0x2;
inline constexpr u32 kContentDoesNotHaveToMatch = 0x10;
inline constexpr u32 kKeepByteStreamAliveOnFail = 0x20;
inline constexpr u32 kDisableLocalPlugins = 0x40;
/// MF_OBJECT_TYPE (mfidl.h).
inline constexpr u32 kObjectMediaSource = 0, kObjectByteStream = 1, kObjectInvalid = 2;
}  // namespace mfres

/// The host resolution every entry point shares.
class MfSourceResolution {
public:
    explicit MfSourceResolution(MfPlatManager& mgr) : m_mgr(mgr) {}
    /// CreateObjectFromURL: @p type / @p object written on success only.
    [[nodiscard]] u32 from_url(Marshaler& m, const std::u16string& url, u32 flags, GuestAddr props, u32& type,
                               GuestAddr& object, const std::atomic<bool>* cancel = nullptr);
    /// CreateObjectFromByteStream (@p url null: no URL given). On failure the
    /// stream is closed (recorded "stream=closed(c00d36b2)", with or without
    /// KEEP_BYTE_STREAM_ALIVE_ON_FAIL).
    [[nodiscard]] u32 from_byte_stream(Marshaler& m, GuestAddr bs, const std::u16string* url, u32 flags, GuestAddr props,
                                       u32& type, GuestAddr& object);
    /// The container kind the built-in handler of @p ext (with its dot,
    /// any case) parses, or Unknown.
    [[nodiscard]] static vitreo::media::ContainerKind builtin_kind(std::u16string_view ext);
    /// The container kind the built-in handler of MIME type @p mime (any
    /// case) parses, or Unknown.
    [[nodiscard]] static vitreo::media::ContainerKind builtin_kind_for_mime(std::u16string_view mime);
    /// The built-in handler's GetMaxNumberOfBytesRequiredForResolution
    /// (recorded "== Resolver byte streams").
    [[nodiscard]] static u64 max_bytes_for_resolution(vitreo::media::ContainerKind kind);
    /// A built-in handler's parse: a media source over @p bs as @p kind
    /// (Unknown: by content). Does not close @p bs.
    [[nodiscard]] u32 open_builtin(Marshaler& m, GuestAddr bs, vitreo::media::ContainerKind kind, GuestAddr& source);
    /// The file: scheme handler's byte-stream step: @p path supplies the
    /// extension (no content sniffing without one unless asked).
    [[nodiscard]] u32 from_byte_stream_for_url(Marshaler& m, GuestAddr bs, const std::u16string& path,
                                               const std::u16string& handler_url, u32 flags, GuestAddr props, u32& type,
                                               GuestAddr& object) {
        return byte_stream_resolve(m, bs, path, handler_url, flags, props, type, object);
    }
    /// The file: scheme handler: @p url (any recorded form) to a byte stream.
    [[nodiscard]] u32 open_file_url(Marshaler& m, const std::u16string& url, GuestAddr& bs);

private:
    [[nodiscard]] u32 byte_stream_resolve(Marshaler& m, GuestAddr bs, const std::u16string& ext_source,
                                          const std::u16string& handler_url, u32 flags, GuestAddr props, u32& type,
                                          GuestAddr& object);
    /// A guest (local or registry) handler: Begin / wait / End.
    [[nodiscard]] u32 call_handler(Marshaler& m, GuestAddr handler, bool scheme, GuestAddr bs, const std::u16string& url,
                                   u32 flags, GuestAddr props, u32& type, GuestAddr& object);
    /// The candidate's handler interface (one reference) or 0 with @p hr.
    [[nodiscard]] GuestAddr activate_candidate(Marshaler& m, const MfHandlerRegistry::Candidate& c, bool scheme, u32& hr);
    MfPlatManager& m_mgr;
};

/// IMFSourceResolver.
class MfSourceResolverObject final : public MfObject {
public:
    static constexpr MfKind kKind = MfKind::SourceResolver;
    explicit MfSourceResolverObject(MfPlatManager& mgr) : m_mgr(mgr), m_res(mgr) {}
    ~MfSourceResolverObject() override;
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;
    void on_final_release(Marshaler& m) override;
    /// MFCreateSourceResolver(ppISourceResolver).
    [[nodiscard]] static u32 create(MfPlatManager& mgr, Marshaler& m, GuestAddr out);

private:
    struct Op {
        std::atomic<bool> cancelled{false};
        std::atomic<bool> done{false};
        u32 hr{0};
        u32 type{mfres::kObjectInvalid};
        GuestAddr object{0};  ///< one reference, released with the result or the resolver
        std::weak_ptr<MfObject> result;  ///< the result this operation made (cells are reused)
    };
    /// The live operation of @p result (stale entries of destroyed results
    /// are dropped, their objects released).
    [[nodiscard]] std::shared_ptr<Op> live_op(Marshaler& m, GuestAddr result);
    [[nodiscard]] u32 begin(Marshaler& m, bool byte_stream);
    [[nodiscard]] u32 end(Marshaler& m);
    [[nodiscard]] u32 cancel(Marshaler& m, GuestAddr cookie);
    MfPlatManager& m_mgr;
    MfSourceResolution m_res;
    std::mutex m_mutex;
    std::map<GuestAddr, std::shared_ptr<Op>> m_ops;  ///< by result cell (= the URL cancel cookie)
};

/// A built-in IMFByteStreamHandler for one container kind.
class MfByteStreamHandlerObject final : public MfObject {
public:
    static constexpr MfKind kKind = MfKind::ByteStreamHandler;
    MfByteStreamHandlerObject(MfPlatManager& mgr, vitreo::media::ContainerKind kind) : m_mgr(mgr), m_kind(kind), m_res(mgr) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;
    void on_final_release(Marshaler& m) override;

private:
    MfPlatManager& m_mgr;
    vitreo::media::ContainerKind m_kind;
    MfSourceResolution m_res;
    std::mutex m_mutex;
    std::map<GuestAddr, std::pair<u32, GuestAddr>> m_done;  ///< result -> (hr, source)
};

/// The built-in file: IMFSchemeHandler.
class MfFileSchemeHandlerObject final : public MfObject {
public:
    static constexpr MfKind kKind = MfKind::SchemeHandler;
    explicit MfFileSchemeHandlerObject(MfPlatManager& mgr) : m_mgr(mgr), m_res(mgr) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;
    void on_final_release(Marshaler& m) override;

private:
    MfPlatManager& m_mgr;
    MfSourceResolution m_res;
    std::mutex m_mutex;
    std::map<GuestAddr, std::tuple<u32, u32, GuestAddr>> m_done;  ///< result -> (hr, type, object)
};

}  // namespace vitreo::winapi::mfsrc
