// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mfsrc/mf_source_resolver.hpp"
#include "winapi/core/guest_text.hpp"

#include "winapi/media/mfplat/mf_work_queues.hpp"
#include "winapi/media/mfplat/mft_driver.hpp"
#include "winapi/media/mfsrc/mf_media_source.hpp"
#include "winapi/media/mfsrc/mf_source_guids.hpp"

namespace vitreo::winapi::inline mfsrc {

namespace {

using Item = MfAttributeStore::Item;
using vitreo::media::ContainerKind;

constexpr u32 S_OK_ = 0;
constexpr u32 E_NOTIMPL_ = 0x80004001u;
constexpr u32 E_NOINTERFACE_ = 0x80004002u;
constexpr u32 E_POINTER_ = 0x80004003u;
constexpr u32 E_ABORT_ = 0x80004004u;
constexpr u32 E_INVALIDARG_ = 0x80070057u;
constexpr u32 E_OUTOFMEMORY_ = 0x8007000Eu;
constexpr u32 HRESULT_ERROR_BAD_NETPATH = 0x80070035u;  // recorded "\\?\C:\dir\av.mp4 -> 80070035"
constexpr u32 MF_E_INVALIDREQUEST_ = 0xC00D36B2u;
constexpr u32 MF_E_UNSUPPORTED_SCHEME_ = 0xC00D36C3u;
constexpr u32 MF_E_UNSUPPORTED_BYTESTREAM_TYPE_ = 0xC00D36C4u;
constexpr u32 MF_E_BYTESTREAM_NOT_SEEKABLE_ = 0xC00D36EEu;

// IMFActivate (mfobjects.h): IMFAttributes 0..32, ActivateObject 33, DetachObject 35.
constexpr u32 kActivateObject = 33, kDetachObject = 35;
// IMFByteStreamHandler / IMFSchemeHandler (mfidl.h): Begin 3, End 4.
constexpr u32 kBeginCreateObject = 3, kEndCreateObject = 4;
// MF_FILE_ACCESSMODE / MF_FILE_OPENMODE / MF_FILE_FLAGS (mfobjects.h).
constexpr u32 kAccessRead = 1, kOpenFailIfNotExist = 0, kFileFlagsNone = 0;

bool failed(u32 hr) { return (hr & 0x80000000u) != 0; }
bool passes_on(u32 hr) { return hr == MF_E_UNSUPPORTED_BYTESTREAM_TYPE_ || hr == MF_E_UNSUPPORTED_SCHEME_; }

constexpr guest_text::U16zLimits kUrlText{32768, guest_text::OnFault::Truncate, guest_text::OnCap::Truncate};

bool starts_ci(std::u16string_view s, std::u16string_view p) {
    return s.size() >= p.size() && MfHandlerRegistry::lower(s.substr(0, p.size())) == MfHandlerRegistry::lower(p);
}

/// The URL's scheme with its colon ("file:"), or empty: the text before the
/// first ':' when it is longer than one character (a drive letter is not a
/// scheme) and made of scheme characters (RFC 3986 3.1).
std::u16string scheme_of(const std::u16string& url) {
    const auto colon = url.find(u':');
    if (colon == std::u16string::npos || colon < 2) return {};
    for (usize i = 0; i < colon; ++i) {
        const char16_t c = url[i];
        const bool ok = (c >= u'a' && c <= u'z') || (c >= u'A' && c <= u'Z') || (c >= u'0' && c <= u'9') || c == u'+' ||
                        c == u'-' || c == u'.';
        if (!ok) return {};
    }
    return MfHandlerRegistry::lower(url.substr(0, colon + 1));
}

/// The extension (with its dot, lower case) of the last path element.
std::u16string extension_of(const std::u16string& path) {
    const auto sep = path.find_last_of(u"\\/");
    const auto dot = path.rfind(u'.');
    if (dot == std::u16string::npos || (sep != std::u16string::npos && dot < sep)) return {};
    return MfHandlerRegistry::lower(path.substr(dot));
}

int hexval(char16_t c) {
    if (c >= u'0' && c <= u'9') return c - u'0';
    if (c >= u'a' && c <= u'f') return c - u'a' + 10;
    if (c >= u'A' && c <= u'F') return c - u'A' + 10;
    return -1;
}

/// Guest scratch the call owns.
struct Scratch {
    MfRuntime& rt;
    GuestAddr at;
    Scratch(MfRuntime& r, u64 n) : rt(r), at(r.task_alloc(n)) {}
    ~Scratch() { rt.task_free(at); }
};

GuestAddr put_wstr(Marshaler& m, Scratch& s, const std::u16string& text) {
    if (s.at == 0) return 0;
    for (usize i = 0; i < text.size(); ++i) (void)m.write_u16(s.at + i * 2, static_cast<u16>(text[i]));
    (void)m.write_u16(s.at + text.size() * 2, 0);
    return s.at;
}

}  // namespace

// ---------------------------------------------------------------- resolution

ContainerKind MfSourceResolution::builtin_kind(std::u16string_view ext) {
    // The extensions the recorded HKLM ByteStreamHandlers keys name, minus
    // the ASF family -- ".wave" and ".mp2" have no
    // handler ("wav.wave -> c00d36c4").
    const std::u16string e = MfHandlerRegistry::lower(ext);
    for (const char16_t* x : {u".mp4", u".m4a", u".m4v", u".mov", u".3gp", u".3g2", u".3gpp", u".3gp2", u".mp4v"})
        if (e == x) return ContainerKind::IsoBmff;
    if (e == u".aac" || e == u".adts") return ContainerKind::Adts;
    if (e == u".mp3") return ContainerKind::MpegAudio;
    if (e == u".wav") return ContainerKind::Wave;
    return ContainerKind::Unknown;
}

ContainerKind MfSourceResolution::builtin_kind_for_mime(std::u16string_view mime) {
    // The MIME types of the recorded HKLM ByteStreamHandlers keys ("== Handler
    // registry"), each with the handler of its container: video/mp4 and
    // audio/mpeg / audio/aac / audio/wav / audio/x-wav are the recorded
    // handlers' own ("handler 0 GetMaxNumberOfBytesRequiredForResolution"
    // 1024 / max / 2048 / 44 / 44); the rest name their container family.
    std::u16string e = MfHandlerRegistry::lower(mime);
    for (const char16_t* x : {u"video/mp4", u"audio/mp4", u"video/x-m4v", u"video/3gpp", u"video/3gpp2", u"audio/3gpp",
                              u"audio/x-m4a"})
        if (e == x) return ContainerKind::IsoBmff;
    for (const char16_t* x : {u"audio/aac", u"audio/aacp", u"audio/vnd.dlna.adts", u"audio/x-aac"})
        if (e == x) return ContainerKind::Adts;
    if (e == u"audio/mpeg" || e == u"audio/mp3") return ContainerKind::MpegAudio;
    if (e == u"audio/wav" || e == u"audio/x-wav") return ContainerKind::Wave;
    return ContainerKind::Unknown;
}

u64 MfSourceResolution::max_bytes_for_resolution(ContainerKind kind) {
    // Recorded "handler 0 GetMaxNumberOfBytesRequiredForResolution": .mp4
    // 1024, .aac 2048, .mp3 18446744073709551615, .wav 44.
    switch (kind) {
        case ContainerKind::IsoBmff: return 1024;
        case ContainerKind::Adts: return 2048;
        case ContainerKind::MpegAudio: return ~0ull;
        case ContainerKind::Wave: return 44;
        default: return 0;
    }
}

u32 MfSourceResolution::open_builtin(Marshaler& m, GuestAddr bs, ContainerKind kind, GuestAddr& source) {
    std::shared_ptr<MfMediaSourceObject> src;
    return MfMediaSourceObject::open(m_mgr, m, bs, kind, src, source);
}

u32 MfSourceResolution::open_file_url(Marshaler& m, const std::u16string& url, GuestAddr& bs) {
    // "== Resolver URLs": plain paths (either separator), file:///C:/...,
    // file://C:\..., file:C:\..., FILE: in any case, %XX escapes in file:
    // URLs, relative paths; "\\?\C:\..." is a network path that fails.
    std::u16string path = url;
    if (starts_ci(path, u"file:")) {
        path = path.substr(5);
        if (path.rfind(u"///", 0) == 0) path = path.substr(3);
        else if (path.rfind(u"//", 0) == 0) path = path.substr(2);
        std::u16string decoded;
        for (usize i = 0; i < path.size(); ++i) {
            if (path[i] == u'%' && i + 2 < path.size() + 0 && hexval(path[i + 1]) >= 0 && hexval(path[i + 2]) >= 0) {
                decoded.push_back(static_cast<char16_t>(hexval(path[i + 1]) * 16 + hexval(path[i + 2])));
                i += 2;
            } else {
                decoded.push_back(path[i]);
            }
        }
        path = decoded;
    }
    if (path.rfind(u"\\\\?\\", 0) == 0) return HRESULT_ERROR_BAD_NETPATH;
    for (auto& c : path)
        if (c == u'/') c = u'\\';
    return m_mgr.byte_streams().open_path(m, kAccessRead, kOpenFailIfNotExist, kFileFlagsNone, path, bs);
}

GuestAddr MfSourceResolution::activate_candidate(Marshaler& m, const MfHandlerRegistry::Candidate& c, bool scheme,
                                                 u32& hr) {
    MfRuntime& rt = m_mgr.runtime();
    const MfGuid iid = scheme ? mfsrc::kIidIMFSchemeHandler : mfsrc::kIidIMFByteStreamHandler;
    Scratch s(rt, 32);
    if (s.at == 0) {
        hr = E_OUTOFMEMORY_;
        return 0;
    }
    (void)MfAttributeStore::write_guid(m, s.at, iid);
    (void)m.write_ptr(s.at + 16, 0);
    if (c.kind == MfHandlerRegistry::Candidate::Kind::Local) {
        // Recorded "aActivate(IID_IMFByteStreamHandler) aDetach".
        const u64 a[3] = {c.activate, s.at, s.at + 16};
        hr = rt.call(m, c.activate, kActivateObject, a, 3);
        const u64 d[1] = {c.activate};
        (void)rt.call(m, c.activate, kDetachObject, d, 1);
    } else {
        // Recorded "cfCreate(IID_IMFByteStreamHandler,outer=null)".
        hr = rt.services.co_create_instance ? rt.services.co_create_instance(m, c.clsid, iid, s.at + 16) : E_NOINTERFACE_;
    }
    const GuestAddr h = failed(hr) ? 0 : static_cast<GuestAddr>(m.read_ptr(s.at + 16).value_or(0));
    if (h == 0 && !failed(hr)) hr = E_NOINTERFACE_;
    return h;
}

u32 MfSourceResolution::call_handler(Marshaler& m, GuestAddr handler, bool scheme, GuestAddr bs, const std::u16string& url,
                                     u32 flags, GuestAddr props, u32& type, GuestAddr& object) {
    MfRuntime& rt = m_mgr.runtime();
    if (!scheme) {
        // Recorded "hQI(IID_IMFAttributes)" before Begin (the second,
        // undocumented QI is not made).
        Scratch q(rt, 32);
        if (q.at != 0) {
            (void)MfAttributeStore::write_guid(m, q.at, mfsrc::kIidIMFAttributes);
            (void)m.write_ptr(q.at + 16, 0);
            if (!failed(rt.query(m, handler, q.at, q.at + 16)))
                (void)rt.release(m, static_cast<GuestAddr>(m.read_ptr(q.at + 16).value_or(0)));
        }
    }
    auto& sv = rt.services;
    if (!sv.create_event || !sv.wait_any) return E_NOTIMPL_;
    const u64 event = sv.create_event();
    auto done = std::make_shared<std::atomic<GuestAddr>>(0);
    auto cb = std::make_shared<MfHostCallbackObject>([&rt, done, event, &sv](Marshaler& wm, GuestAddr result) {
        rt.add_ref(wm, result);
        done->store(result);
        sv.set_event(event);
    });
    const GuestAddr cb_cell = rt.table.create(m, cb, MfIface::AsyncCallback);
    Scratch str(rt, (url.size() + 1) * 2), outs(rt, 32);
    if (cb_cell == 0 || outs.at == 0 || str.at == 0) {
        if (cb_cell) (void)rt.table.release(m, cb_cell);
        sv.close_handle(event);
        return E_OUTOFMEMORY_;
    }
    const GuestAddr purl = put_wstr(m, str, url);
    (void)m.write_ptr(outs.at, 0);  // ppIUnknownCancelCookie
    u32 hr;
    if (scheme) {
        const u64 a[7] = {handler, purl, flags, props, outs.at, cb_cell, 0};
        hr = rt.call(m, handler, kBeginCreateObject, a, 7);
    } else {
        const u64 a[8] = {handler, bs, purl, flags, props, outs.at, cb_cell, 0};
        hr = rt.call(m, handler, kBeginCreateObject, a, 8);
    }
    if (!failed(hr)) {
        while (done->load() == 0) {
            const u32 w = sv.wait_any(m, &event, 1, 0xFFFFFFFFu);
            if (w == 0xFFFFFFFFu) break;  // WAIT_FAILED
        }
        const GuestAddr result = done->load();
        if (result == 0) {
            hr = E_ABORT_;
        } else {
            (void)m.write_u32(outs.at + 8, mfres::kObjectInvalid);
            (void)m.write_ptr(outs.at + 16, 0);
            const u64 e[4] = {handler, result, outs.at + 8, outs.at + 16};
            hr = rt.call(m, handler, kEndCreateObject, e, 4);
            if (!failed(hr)) {
                type = m.read_u32(outs.at + 8).value_or(mfres::kObjectInvalid);
                object = static_cast<GuestAddr>(m.read_ptr(outs.at + 16).value_or(0));
            }
            (void)rt.release(m, result);
        }
        if (const GuestAddr cookie = static_cast<GuestAddr>(m.read_ptr(outs.at).value_or(0)); cookie != 0)
            (void)rt.release(m, cookie);
    }
    (void)rt.table.release(m, cb_cell);
    sv.close_handle(event);
    return hr;
}

u32 MfSourceResolution::byte_stream_resolve(Marshaler& m, GuestAddr bs, const std::u16string& ext_source,
                                            const std::u16string& handler_url, u32 flags, GuestAddr props, u32& type,
                                            GuestAddr& object) {
    MfRuntime& rt = m_mgr.runtime();
    auto fail = [&](u32 hr) {
        // Recorded "stream=closed(c00d36b2)" after every failed resolution,
        // KEEP_BYTE_STREAM_ALIVE_ON_FAIL or not.
        (void)m_mgr.byte_streams().bs_close(m, bs);
        return hr;
    };
    // Recorded "CreateObjectFromByteStream(BYTESTREAM) -> c00d36b2", stream closed.
    if (flags & mfres::kByteStream) return fail(MF_E_INVALIDREQUEST_);
    // The hints that pick a handler: the URL's extension, else the extension
    // of the stream's MF_BYTESTREAM_ORIGIN_NAME, and its
    // MF_BYTESTREAM_CONTENT_TYPE (mf_m5_fix2_probe "== Fix2 resolver hints":
    // "attrs(origin=x.mp4) url=NULL -> 00000000" over MP4 content,
    // "attrs(origin=x.mp4) url=y.mp3 -> c00d36c4", "file origin removed
    // url=NULL -> c00d36c4", "attrs(mime=video/mp4) url=NULL -> 00000000";
    // mf_m5_source_probe "(av.mp4 at 100, url=x) -> 00000000" on a file
    // stream named av.mp4).
    std::u16string origin, hint_mime;
    const auto take_hints = [&](const std::vector<MfAttributeStore::Item>& items) {
        for (const auto& it : items) {
            if (it.key == mfsrc::MF_BYTESTREAM_CONTENT_TYPE) hint_mime = it.str;
            if (it.key == mfsrc::MF_BYTESTREAM_ORIGIN_NAME) origin = it.str;
        }
    };
    // The in-box handlers' first calls on any stream (recorded "probe stream
    // not seekable ... calls=5: caps pos len QI(IID_IMFAttributes) close"):
    // a stream that cannot seek is refused before any read; a failing
    // GetLength is remembered (below).
    u32 length_hr = S_OK_;
    u32 caps = 0;
    if (!rt.table.find_as<MfByteStreamObject>(bs)) {
        auto& b = m_mgr.byte_streams();
        u64 v = 0;
        const u32 caps_hr = b.bs_caps(m, bs, caps);
        (void)b.bs_position(m, bs, v);
        length_hr = b.bs_length(m, bs, v);
        Scratch q(rt, 32);
        if (q.at != 0) {
            (void)MfAttributeStore::write_guid(m, q.at, mfsrc::kIidIMFAttributes);
            (void)m.write_ptr(q.at + 16, 0);
            if (!failed(rt.query(m, bs, q.at, q.at + 16))) {
                const GuestAddr a = static_cast<GuestAddr>(m.read_ptr(q.at + 16).value_or(0));
                u32 ahr = S_OK_;
                if (auto items = MfAttributeStore::read_any(rt, m, a, ahr)) take_hints(*items);
                (void)rt.release(m, a);
            }
        }
        if (failed(caps_hr)) return fail(caps_hr);
    } else {
        // A Vitreo stream the same way, without the guest calls: a closed one
        // has no capabilities (recorded mf_platform_probe "after Close
        // GetCapabilities -> 00000000 0"), so it is not seekable (recorded
        // mf_reader_probe "MFCreateSourceReaderFromByteStream(av.mp4, CONTENT_TYPE
        // video/mp4) -> c00d36ee" on the stream the first reader's source closed).
        const u32 caps_hr = m_mgr.byte_streams().bs_caps(m, bs, caps);
        if (failed(caps_hr)) return fail(caps_hr);
        if (auto own = rt.table.find_as<MfByteStreamObject>(bs)) take_hints(own->attrs.items());
    }
    std::u16string ext = extension_of(ext_source);
    if (ext.empty()) ext = extension_of(origin);
    // A stream that cannot seek: MF_E_BYTESTREAM_NOT_SEEKABLE from the handler
    // a hint names; with none there is no handler to ask (content typing
    // needs a seek), MF_E_UNSUPPORTED_BYTESTREAM_TYPE (mf_m5_fix_probe
    // "av.mp4 non-seekable resolve url=NULL -> c00d36c4", "url=file ->
    // c00d36ee"; mf_m5_fix2_probe "reader non-seekable guest -> c00d36c4").
    if (!(caps & kByteStreamIsSeekable))
        return fail(ext.empty() && hint_mime.empty() ? MF_E_UNSUPPORTED_BYTESTREAM_TYPE_ : MF_E_BYTESTREAM_NOT_SEEKABLE_);
    const std::u16string& mime = hint_mime;
    u32 last = MF_E_UNSUPPORTED_BYTESTREAM_TYPE_;
    auto cands = m_mgr.handlers().byte_stream_candidates(m, ext, mime, (flags & mfres::kDisableLocalPlugins) != 0);
    for (usize i = 0; i < cands.size(); ++i) {
        u32 hr = S_OK_;
        const GuestAddr h = activate_candidate(m, cands[i], false, hr);
        if (h != 0) {
            hr = call_handler(m, h, false, bs, handler_url, flags, props, type, object);
            (void)rt.release(m, h);
        }
        if (!failed(hr) || !passes_on(hr)) {
            for (usize k = i; k < cands.size(); ++k)
                if (cands[k].activate) (void)rt.release(m, cands[k].activate);
            if (!failed(hr)) return hr;
            return fail(hr);
        }
        if (cands[i].activate) (void)rt.release(m, cands[i].activate);
        last = hr;
    }
    auto builtin = [&](ContainerKind kind) {
        // A stream whose GetLength fails: the MPEG-4, ADTS and WAVE handlers
        // return that failure, the MP3 handler MF_E_UNSUPPORTED_BYTESTREAM_TYPE
        // (recorded "probe stream GetLength fails co64.mp4 -> 80004005",
        // "... mp3_44s.mp3 -> c00d36c4").
        if (failed(length_hr)) return kind == ContainerKind::MpegAudio ? MF_E_UNSUPPORTED_BYTESTREAM_TYPE_ : length_hr;
        GuestAddr src = 0;
        const u32 hr = open_builtin(m, bs, kind, src);
        if (!failed(hr)) {
            type = mfres::kObjectMediaSource;
            object = src;
        }
        return hr;
    };
    // The built-in handler the extension names, else the one the MIME type
    // names (Learn "Scheme Handlers and Byte-Stream Handlers": handlers are
    // registered by extension or MIME type; recorded "attrs(mime=video/mp4)
    // url=NULL -> 00000000", "attrs(mime=audio/mpeg) url=NULL" over MP3 content).
    ContainerKind kind = builtin_kind(ext);
    if (kind == ContainerKind::Unknown) kind = builtin_kind_for_mime(mime);
    if (kind != ContainerKind::Unknown) {
        const u32 hr = builtin(kind);
        if (!failed(hr)) return hr;
        if (!passes_on(hr)) return fail(hr);
        last = hr;
    }
    if (flags & mfres::kContentDoesNotHaveToMatch) {
        // Recorded "av_as.mp3 ... CONTENT_DOES_NOT_HAVE_TO_MATCH -> 00000000
        // mime: str=video/mp4": the built-ins by content.
        const u32 hr = builtin(ContainerKind::Unknown);
        if (!failed(hr)) return hr;
        return fail(hr);
    }
    return fail(last == MF_E_UNSUPPORTED_SCHEME_ ? MF_E_UNSUPPORTED_BYTESTREAM_TYPE_ : last);
}

u32 MfSourceResolution::from_byte_stream(Marshaler& m, GuestAddr bs, const std::u16string* url, u32 flags, GuestAddr props,
                                         u32& type, GuestAddr& object) {
    MfRuntime& rt = m_mgr.runtime();
    GuestAddr own_props = 0;
    if (props == 0) {
        own_props = rt.table.create(m, std::make_shared<MfPropertyStoreObject>(rt), MfIface::PropertyStore);
        props = own_props;
    }
    // Byte-stream handlers get the URL with file: prefixed, "" for none
    // (recorded "hBegin(bs,file:x.mp4,...)", "hBegin(bs,,...)").
    const std::u16string handler_url = url ? u"file:" + *url : std::u16string();
    const u32 hr = byte_stream_resolve(m, bs, url ? *url : std::u16string(), handler_url, flags, props, type, object);
    if (own_props) (void)rt.table.release(m, own_props);
    return hr;
}

u32 MfSourceResolution::from_url(Marshaler& m, const std::u16string& url, u32 flags, GuestAddr props, u32& type,
                                 GuestAddr& object, const std::atomic<bool>* cancel) {
    MfRuntime& rt = m_mgr.runtime();
    if (url.empty()) return E_INVALIDARG_;  // recorded "(empty) -> 80070057"
    auto cancelled = [&] { return cancel && cancel->load(); };
    GuestAddr own_props = 0;
    if (props == 0) {
        own_props = rt.table.create(m, std::make_shared<MfPropertyStoreObject>(rt), MfIface::PropertyStore);
        props = own_props;
    }
    struct Release {
        MfRuntime& rt;
        Marshaler& m;
        GuestAddr p;
        ~Release() {
            if (p) (void)rt.table.release(m, p);
        }
    } release_props{rt, m, own_props};

    const std::u16string given = scheme_of(url);
    const std::u16string scheme = given.empty() ? std::u16string(u"file:") : given;
    // A handler gets the URL with the scheme the resolver used (recorded
    // "sBegin(file:av.mp4,...)" for "av.mp4").
    const std::u16string handler_url = given.empty() ? u"file:" + url : url;
    u32 last = MF_E_UNSUPPORTED_SCHEME_;
    auto cands = m_mgr.handlers().scheme_candidates(m, scheme, (flags & mfres::kDisableLocalPlugins) != 0);
    for (usize i = 0; i < cands.size(); ++i) {
        u32 hr = S_OK_;
        const GuestAddr h = cancelled() ? 0 : activate_candidate(m, cands[i], true, hr);
        if (cancelled()) hr = E_ABORT_;
        if (h != 0) {
            hr = call_handler(m, h, true, 0, handler_url, flags, props, type, object);
            (void)rt.release(m, h);
        }
        if (!failed(hr) || !passes_on(hr)) {
            for (usize k = i; k < cands.size(); ++k)
                if (cands[k].activate) (void)rt.release(m, cands[k].activate);
            return hr;
        }
        if (cands[i].activate) (void)rt.release(m, cands[i].activate);
        last = hr;
    }
    if (cancelled()) return E_ABORT_;
    if (scheme != u"file:") {
        // No handler for the scheme. http(s) / rtsp / mms: Windows connects
        // (recorded c00d0035); Vitreo has no network source (decision 11).
        return MF_E_UNSUPPORTED_SCHEME_;
    }
    (void)last;
    // The built-in file: scheme handler.
    GuestAddr bs = 0;
    if (const u32 hr = open_file_url(m, url, bs); failed(hr)) return hr;
    if (flags & mfres::kByteStream) {
        // Recorded "CreateObjectFromURL(av.mp4, BYTESTREAM) -> 00000000 type=1"
        // (MEDIASOURCE|BYTESTREAM too).
        type = mfres::kObjectByteStream;
        object = bs;
        return S_OK_;
    }
    if (cancelled()) {
        (void)rt.table.release(m, bs);
        return E_ABORT_;
    }
    // A URL without an extension is not resolved by content unless asked
    // (recorded "noext -> c00d36c4", "+CONTENT_DOES_NOT_HAVE_TO_MATCH -> 00000000").
    std::u16string path = url;
    if (!given.empty()) path = url.substr(given.size());
    const u32 hr = byte_stream_resolve(m, bs, path, handler_url, flags, props, type, object);
    (void)rt.table.release(m, bs);  // the source holds its own references
    return hr;
}

// ---------------------------------------------------------------- IMFSourceResolver

MfSourceResolverObject::~MfSourceResolverObject() = default;

std::optional<MfIface> MfSourceResolverObject::query(const MfGuid& iid) const {
    if (iid == mfsrc::kIidIMFSourceResolver) return MfIface::SourceResolver;
    return std::nullopt;
}

u32 MfSourceResolverObject::create(MfPlatManager& mgr, Marshaler& m, GuestAddr out) {
    if (out == 0) return E_POINTER_;  // recorded "MFCreateSourceResolver(NULL) -> 80004003"
    return mgr.publish(m, std::make_shared<MfSourceResolverObject>(mgr), MfIface::SourceResolver, out);
}

void MfSourceResolverObject::on_final_release(Marshaler& m) {
    std::map<GuestAddr, std::shared_ptr<Op>> ops;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        ops.swap(m_ops);
    }
    for (auto& [result, op] : ops) {
        if (op->object) (void)m_mgr.runtime().release(m, op->object);
        op->object = 0;
    }
}

u32 MfSourceResolverObject::begin(Marshaler& m, bool byte_stream) {
    MfRuntime& rt = m_mgr.runtime();
    const GuestAddr self = m.arg_ptr(0);
    const GuestAddr bs = byte_stream ? m.arg_ptr(1) : 0;
    const u32 k = byte_stream ? 1 : 0;
    const GuestAddr url_ptr = m.arg_ptr(1 + k);
    const u32 flags = m.arg32(2 + k);
    const GuestAddr props = m.arg_ptr(3 + k);
    const GuestAddr cookie_out = m.arg_ptr(4 + k);
    const GuestAddr cb = m.arg_ptr(5 + k);
    const GuestAddr state = m.arg_ptr(6 + k);
    if (cookie_out) (void)m.write_ptr(cookie_out, 0);
    // Recorded "BeginURL NULL callback -> 80004003 cookie=null".
    if (cb == 0 || (byte_stream ? bs == 0 : url_ptr == 0)) return E_POINTER_;
    const bool has_url = url_ptr != 0;
    const std::u16string url = guest_text::read_u16z(m.memory(), url_ptr, kUrlText).value_or(u"");
    const GuestAddr result = m_mgr.async().new_result(m, 0, cb, state);
    if (result == 0) return E_OUTOFMEMORY_;
    auto op = std::make_shared<Op>();
    op->result = m_mgr.async().find(result);
    (void)live_op(m, 0);  // drop the entries of results already destroyed
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_ops[result] = op;
    }
    // The URL form hands out a cancel cookie (the operation's result,
    // recorded "cookie=set"); the byte-stream form none ("cookie=null").
    if (cookie_out && !byte_stream) {
        rt.add_ref(m, result);
        (void)m.write_ptr(cookie_out, result);
    }
    (void)rt.table.add_ref(self);  // the resolver lives until the operation completes
    rt.add_ref(m, bs);
    rt.add_ref(m, props);
    MfPlatManager& mgr = m_mgr;
    const u32 hr = mgr.queues().put_host(m, MfWorkQueues::kStandard, [=, &mgr, &rt](Marshaler& wm) {
        u32 type = mfres::kObjectInvalid;
        GuestAddr object = 0;
        u32 status = E_ABORT_;  // recorded "URL cancel at once: ... status=80004004"
        if (!op->cancelled.load()) {
            MfSourceResolution res(mgr);
            status = byte_stream ? res.from_byte_stream(wm, bs, has_url ? &url : nullptr, flags, props, type, object)
                                 : res.from_url(wm, url, flags, props, type, object, &op->cancelled);
            if (!failed(status) && op->cancelled.load() && !byte_stream) {
                (void)rt.release(wm, object);
                object = 0;
                status = E_ABORT_;
            }
        }
        op->hr = status;
        op->type = failed(status) ? mfres::kObjectInvalid : type;
        op->object = failed(status) ? 0 : object;
        op->done.store(true);
        rt.release(wm, bs);
        rt.release(wm, props);
        (void)mgr.async().set_status(wm, result, status);
        (void)mgr.queues().put_owned(wm, MfWorkQueues::kStandard, 0, result);
        (void)rt.table.release(wm, self);
    });
    if (failed(hr)) {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_ops.erase(result);
        }
        rt.release(m, bs);
        rt.release(m, props);
        (void)rt.release(m, result);
        (void)rt.table.release(m, self);
    }
    return hr;
}

std::shared_ptr<MfSourceResolverObject::Op> MfSourceResolverObject::live_op(Marshaler& m, GuestAddr result) {
    std::vector<GuestAddr> stale_objects;
    std::shared_ptr<Op> found;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto it = m_ops.begin(); it != m_ops.end();) {
            auto alive = it->second->result.lock();
            if (!alive || alive != m_mgr.async().find(it->first)) {
                if (it->second->done.load() && it->second->object) stale_objects.push_back(it->second->object);
                it = m_ops.erase(it);
                continue;
            }
            if (it->first == result) found = it->second;
            ++it;
        }
    }
    for (GuestAddr o : stale_objects) (void)m_mgr.runtime().release(m, o);
    return found;
}

u32 MfSourceResolverObject::end(Marshaler& m) {
    const GuestAddr result = m.arg_ptr(1);
    const GuestAddr ptype = m.arg_ptr(2);
    const GuestAddr pobj = m.arg_ptr(3);
    if (ptype == 0 || pobj == 0) return E_POINTER_;
    std::shared_ptr<Op> op = live_op(m, result);
    (void)m.write_u32(ptype, mfres::kObjectInvalid);
    (void)m.write_ptr(pobj, 0);
    // Recorded "EndURL with a foreign result -> 80004002 type=INVALID".
    if (!op || !op->done.load()) return E_NOINTERFACE_;
    if (failed(op->hr)) return op->hr;
    // Recorded "End twice -> 00000000": each End hands out a reference.
    m_mgr.runtime().add_ref(m, op->object);
    (void)m.write_u32(ptype, op->type);
    (void)m.write_ptr(pobj, op->object);
    return op->hr;
}

u32 MfSourceResolverObject::cancel(Marshaler& m, GuestAddr cookie) {
    if (cookie == 0) return E_POINTER_;  // recorded "CancelObjectCreation(NULL) -> 80004003"
    auto op = live_op(m, cookie);
    // An unknown cookie faults on Windows ("exception c0000005"); Vitreo
    // refuses it.
    if (!op) return E_INVALIDARG_;
    op->cancelled.store(true);  // after completion: S_OK, nothing changes (recorded)
    return S_OK_;
}

u64 MfSourceResolverObject::call(MfIface iface, u32 slot, Marshaler& m) {
    (void)iface;
    MfRuntime& rt = m_mgr.runtime();
    switch (slot) {
        case 3: {  // CreateObjectFromURL(pwszURL, dwFlags, pProps, pObjectType, ppObject)
            const GuestAddr url = m.arg_ptr(1), ptype = m.arg_ptr(4), pobj = m.arg_ptr(5);
            if (url == 0 || ptype == 0 || pobj == 0) return E_POINTER_;  // recorded NULL url / type / out
            u32 type = mfres::kObjectInvalid;
            GuestAddr obj = 0;
            const u32 hr = m_res.from_url(m, guest_text::read_u16z(m.memory(), url, kUrlText).value_or(u""), m.arg32(2), m.arg_ptr(3), type, obj);
            (void)m.write_ptr(pobj, failed(hr) ? 0 : obj);
            if (!failed(hr)) (void)m.write_u32(ptype, type);  // recorded "type=204": untouched on failure
            return hr;
        }
        case 4: {  // CreateObjectFromByteStream(pByteStream, pwszURL, dwFlags, pProps, pObjectType, ppObject)
            const GuestAddr bs = m.arg_ptr(1), url = m.arg_ptr(2), ptype = m.arg_ptr(5), pobj = m.arg_ptr(6);
            if (bs == 0 || ptype == 0 || pobj == 0) return E_POINTER_;
            u32 type = mfres::kObjectInvalid;
            GuestAddr obj = 0;
            const std::u16string u = guest_text::read_u16z(m.memory(), url, kUrlText).value_or(u"");
            const u32 hr = m_res.from_byte_stream(m, bs, url ? &u : nullptr, m.arg32(3), m.arg_ptr(4), type, obj);
            (void)m.write_ptr(pobj, failed(hr) ? 0 : obj);
            if (!failed(hr)) (void)m.write_u32(ptype, type);
            return hr;
        }
        case 5: return begin(m, false);
        case 6: return end(m);
        case 7: return begin(m, true);
        case 8: return end(m);
        case 9: return cancel(m, m.arg_ptr(1));
        default: (void)rt; return E_NOTIMPL_;
    }
}

// ---------------------------------------------------------------- built-in handlers

std::optional<MfIface> MfByteStreamHandlerObject::query(const MfGuid& iid) const {
    if (iid == mfsrc::kIidIMFByteStreamHandler) return MfIface::ByteStreamHandler;
    return std::nullopt;
}

void MfByteStreamHandlerObject::on_final_release(Marshaler& m) {
    std::map<GuestAddr, std::pair<u32, GuestAddr>> done;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        done.swap(m_done);
    }
    for (auto& [r, v] : done) (void)m_mgr.runtime().release(m, v.second);
}

u64 MfByteStreamHandlerObject::call(MfIface iface, u32 slot, Marshaler& m) {
    (void)iface;
    MfRuntime& rt = m_mgr.runtime();
    switch (slot) {
        case 3: {  // BeginCreateObject(pByteStream, pwszURL, dwFlags, pProps, ppIUnknownCancelCookie, pCallback, punkState)
            const GuestAddr self = m.arg_ptr(0), bs = m.arg_ptr(1), cookie = m.arg_ptr(5), cb = m.arg_ptr(6);
            const u32 flags = m.arg32(3);
            if (cookie) (void)m.write_ptr(cookie, 0);
            if (bs == 0 || cb == 0) return E_POINTER_;
            const GuestAddr result = m_mgr.async().new_result(m, 0, cb, m.arg_ptr(7));
            if (result == 0) return E_OUTOFMEMORY_;
            (void)rt.table.add_ref(self);
            rt.add_ref(m, bs);
            MfPlatManager& mgr = m_mgr;
            const ContainerKind kind = m_kind;
            const u32 hr = mgr.queues().put_host(m, MfWorkQueues::kStandard, [=, &mgr, &rt](Marshaler& wm) {
                GuestAddr src = 0;
                u32 status = MF_E_INVALIDREQUEST_;  // a byte-stream request of a byte-stream handler
                if (!(flags & mfres::kByteStream)) status = MfSourceResolution(mgr).open_builtin(wm, bs, kind, src);
                if (auto me = rt.table.find_as<MfByteStreamHandlerObject>(self)) {
                    std::lock_guard<std::mutex> lock(me->m_mutex);
                    me->m_done[result] = {status, failed(status) ? 0 : src};
                }
                rt.release(wm, bs);
                (void)mgr.async().set_status(wm, result, status);
                (void)mgr.queues().put_owned(wm, MfWorkQueues::kStandard, 0, result);
                (void)rt.table.release(wm, self);
            });
            if (failed(hr)) {
                rt.release(m, bs);
                (void)rt.release(m, result);
                (void)rt.table.release(m, self);
            }
            return hr;
        }
        case 4: {  // EndCreateObject(pResult, pObjectType, ppObject)
            const GuestAddr result = m.arg_ptr(1), ptype = m.arg_ptr(2), pobj = m.arg_ptr(3);
            if (ptype == 0 || pobj == 0) return E_POINTER_;
            (void)m.write_u32(ptype, mfres::kObjectInvalid);
            (void)m.write_ptr(pobj, 0);
            std::pair<u32, GuestAddr> v{E_NOINTERFACE_, 0};
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                auto it = m_done.find(result);
                if (it == m_done.end()) return E_NOINTERFACE_;
                v = it->second;
                m_done.erase(it);
            }
            if (failed(v.first)) return v.first;
            (void)m.write_u32(ptype, mfres::kObjectMediaSource);
            (void)m.write_ptr(pobj, v.second);  // the reference moves to the caller
            return S_OK_;
        }
        case 5: return S_OK_;  // CancelObjectCreation: the parse is not interrupted (no cookie handed out)
        case 6: {  // GetMaxNumberOfBytesRequiredForResolution(QWORD*)
            const GuestAddr p = m.arg_ptr(1);
            if (p == 0) return E_POINTER_;
            return m.write_u64(p, MfSourceResolution::max_bytes_for_resolution(m_kind)).is_ok() ? S_OK_ : E_POINTER_;
        }
        default: return E_NOTIMPL_;
    }
}

std::optional<MfIface> MfFileSchemeHandlerObject::query(const MfGuid& iid) const {
    if (iid == mfsrc::kIidIMFSchemeHandler) return MfIface::SchemeHandler;
    return std::nullopt;
}

void MfFileSchemeHandlerObject::on_final_release(Marshaler& m) {
    std::map<GuestAddr, std::tuple<u32, u32, GuestAddr>> done;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        done.swap(m_done);
    }
    for (auto& [r, v] : done) (void)m_mgr.runtime().release(m, std::get<2>(v));
}

u64 MfFileSchemeHandlerObject::call(MfIface iface, u32 slot, Marshaler& m) {
    (void)iface;
    MfRuntime& rt = m_mgr.runtime();
    switch (slot) {
        case 3: {  // BeginCreateObject(pwszURL, dwFlags, pProps, ppIUnknownCancelCookie, pCallback, punkState)
            const GuestAddr self = m.arg_ptr(0), url_ptr = m.arg_ptr(1), props = m.arg_ptr(3), cookie = m.arg_ptr(4),
                            cb = m.arg_ptr(5);
            const u32 flags = m.arg32(2);
            if (cookie) (void)m.write_ptr(cookie, 0);
            if (url_ptr == 0 || cb == 0) return E_POINTER_;
            const std::u16string url = guest_text::read_u16z(m.memory(), url_ptr, kUrlText).value_or(u"");
            const GuestAddr result = m_mgr.async().new_result(m, 0, cb, m.arg_ptr(6));
            if (result == 0) return E_OUTOFMEMORY_;
            (void)rt.table.add_ref(self);
            rt.add_ref(m, props);
            MfPlatManager& mgr = m_mgr;
            const u32 hr = mgr.queues().put_host(m, MfWorkQueues::kStandard, [=, &mgr, &rt](Marshaler& wm) {
                MfSourceResolution res(mgr);
                u32 type = mfres::kObjectInvalid;
                GuestAddr obj = 0;
                GuestAddr bs = 0;
                u32 status = url.empty() ? E_INVALIDARG_ : res.open_file_url(wm, url, bs);
                if (!failed(status)) {
                    if (flags & mfres::kByteStream) {
                        type = mfres::kObjectByteStream;
                        obj = bs;
                    } else {
                        const std::u16string given = scheme_of(url);
                        const std::u16string path = given.empty() ? url : url.substr(given.size());
                        const std::u16string handler_url = given.empty() ? u"file:" + url : url;
                        status = res.from_byte_stream_for_url(wm, bs, path, handler_url, flags, props, type, obj);
                        (void)rt.table.release(wm, bs);
                    }
                }
                if (auto me = rt.table.find_as<MfFileSchemeHandlerObject>(self)) {
                    std::lock_guard<std::mutex> lock(me->m_mutex);
                    me->m_done[result] = {status, type, failed(status) ? 0 : obj};
                }
                rt.release(wm, props);
                (void)mgr.async().set_status(wm, result, status);
                (void)mgr.queues().put_owned(wm, MfWorkQueues::kStandard, 0, result);
                (void)rt.table.release(wm, self);
            });
            if (failed(hr)) {
                rt.release(m, props);
                (void)rt.release(m, result);
                (void)rt.table.release(m, self);
            }
            return hr;
        }
        case 4: {  // EndCreateObject(pResult, pObjectType, ppObject)
            const GuestAddr result = m.arg_ptr(1), ptype = m.arg_ptr(2), pobj = m.arg_ptr(3);
            if (ptype == 0 || pobj == 0) return E_POINTER_;
            (void)m.write_u32(ptype, mfres::kObjectInvalid);
            (void)m.write_ptr(pobj, 0);
            std::tuple<u32, u32, GuestAddr> v{E_NOINTERFACE_, 0, 0};
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                auto it = m_done.find(result);
                if (it == m_done.end()) return E_NOINTERFACE_;
                v = it->second;
                m_done.erase(it);
            }
            if (failed(std::get<0>(v))) return std::get<0>(v);
            (void)m.write_u32(ptype, std::get<1>(v));
            (void)m.write_ptr(pobj, std::get<2>(v));
            return S_OK_;
        }
        case 5: return S_OK_;  // CancelObjectCreation: no cookie is handed out
        default: return E_NOTIMPL_;
    }
}

}  // namespace vitreo::winapi::mfsrc
