// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file ole_picture.hpp
/// @brief The OLE standard picture object (CLSID_StdPicture: IPicture,
///        IPicture2, IPictureDisp, IPersistStream, IConnectionPointContainer)
///        and the oleaut32 functions that make or use one:
///        OleCreatePictureIndirect (#419), OleLoadPicture (#418),
///        OleLoadPictureEx (#401), OleLoadPicturePath (#424),
///        OleLoadPictureFile (#422), OleLoadPictureFileEx (#402),
///        OleSavePictureFile (#423), OleIconToCursor (#415),
///        OleTranslateColor (#421), and DllGetClassObject for StdPicture.
///
/// Contract: Learn olectl.h / ocidl.h, and everything Learn leaves open
/// measured by tools/oracle_probe/ole_picture_probe.c (tests/oracle_data
/// ole_picture_probe.{x64,x86}.expected; the two agree apart from handle
/// values). The formats are ole_picture_codec.hpp's. The object:
///  - answers IUnknown, IPicture, IPicture2, IPictureDisp (= IDispatch),
///    IPersistStream, IConnectionPointContainer; E_NOINTERFACE otherwise
///    (IPersist included);
///  - get_hPal / set_hPal / get_CurDC / SelectPicture work on bitmaps only,
///    E_FAIL (outputs untouched) for every other type;
///  - put_KeepOriginalFormat is E_FAIL unless the picture kept its source
///    bytes (fRunmode FALSE, OleLoadPicturePath);
///  - SaveAsFile(fSaveMemCopy=FALSE) writes the kept source bytes or fails
///    with E_FAIL; an empty picture writes nothing and leaves *pcbSize;
///  - Render: an empty picture is CTL_E_INVALIDPROPERTYVALUE; a NULL DC is
///    E_INVALIDARG; a zero cx, cy, cxSrc or cySrc is
///    CTL_E_INVALIDPROPERTYVALUE;
///  - PictureChanged sends OnChanged(DISPID_UNKNOWN) to each advised
///    IPropertyNotifySink; other changes notify nothing;
///  - the last Release destroys an owned icon; owned bitmaps and metafiles
///    are left alone (cpi_bitmap_owned_plain, owned_emf_alive,
///    loaded_bitmap_alive_after_release);
///  - IDispatch: Handle 0, hPal 2 (writable on bitmaps), Type 3 (VT_I2),
///    Width 4, Height 5, Render 6 (a method), and DISPID 7 the handle as a
///    sign-extended VT_I8; names case-insensitive, Render's parameters 0-9.
/// Known gaps (fail loudly, documented):
///  - IPictureDisp::GetTypeInfo needs stdole2.tlb's Picture type info;
///    Vitreo ships no stdole type library, so it is TYPE_E_CANTLOADLIBRARY;
///  - IMarshal (Windows answers it, for cross-apartment handle marshaling)
///    is E_NOINTERFACE;
///  - OleLoadPicturePath supports file paths, file:, http: and https:; other
///    URL schemes are INET_E_UNKNOWN_PROTOCOL;
///  - Render into a metafile DC with prcWBounds is E_NOTIMPL;
///  - a WMF picture draws only as far as gdi32's PlayMetaFile does.

#include <vitreo/common.hpp>
#include <vitreo/guid.hpp>

#include "winapi/core/thunk_registry.hpp"

#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline ole32 { using Guid = vitreo::Guid; }
namespace vitreo::winapi::olepic { struct Decoded; }

namespace vitreo::winapi::inline oleaut32 {

class OleAut32Manager;

class OlePictureManager {
public:
    explicit OlePictureManager(OleAut32Manager& mgr) : m_mgr(mgr) {}

    /// The exports above plus the method thunks the objects' vtables use.
    void add_exports(DllExports& exports);

    [[nodiscard]] static bool is_std_picture_clsid(const Guid& clsid);
    [[nodiscard]] static bool is_std_font_clsid(const Guid& clsid);

    /// oleaut32!DllGetClassObject / CoGetClassObject for CLSID_StdPicture.
    [[nodiscard]] u32 get_class_object(Marshaler& m, const Guid& clsid, const Guid& iid, GuestAddr out);
    /// CoCreateInstance(CLSID_StdPicture).
    [[nodiscard]] u32 create_instance(Marshaler& m, GuestAddr outer, const Guid& iid, GuestAddr out);

    /// Exported for tests: the API entry points (arguments as the guest passes them).
    [[nodiscard]] u32 ole_create_picture_indirect(Marshaler& m);
    [[nodiscard]] u32 ole_load_picture(Marshaler& m, bool ex);
    [[nodiscard]] u32 ole_load_picture_path(Marshaler& m);
    [[nodiscard]] u32 ole_load_picture_file(Marshaler& m, bool ex);
    [[nodiscard]] u32 ole_save_picture_file(Marshaler& m);
    [[nodiscard]] u64 ole_icon_to_cursor(Marshaler& m);
    [[nodiscard]] u32 ole_translate_color(Marshaler& m);

private:
    struct Sink {
        u32 cookie;
        GuestAddr sink;   ///< IPropertyNotifySink*, holding our reference
    };
    struct Picture {
        std::atomic<u32> refs{1};
        GuestAddr base{0};          ///< five vtable pointers (see kSlot*)
        GuestAddr cp{0};            ///< the connection point (shares refs)
        i16 type{-1};
        u64 handle{0};
        u64 hpal{0};
        bool own{false};
        i32 himetric_x{0}, himetric_y{0};
        u32 attributes{0};
        i32 wmf_ext_x{0}, wmf_ext_y{0};     ///< 1440ths of an inch
        i32 wmf_logical_x{0}, wmf_logical_y{0};
        std::vector<u8> original;
        bool keep_original{false};
        u64 mask_bitmap{0};          ///< transparent GIF: 1 bpp, 1 = transparent
        u64 masked_color{0};         ///< ... and its colours with those pixels black
        u64 cur_dc{0};
        u64 stashed_object{0};       ///< what SelectPicture replaced in cur_dc
        std::vector<Sink> sinks;
        u32 next_cookie{1};
    };
    struct Enumerator {
        std::atomic<u32> refs{1};
        std::vector<Sink> items;     ///< each sink AddRef'd for the enumerator
        usize position{0};
    };

    // Guest plumbing.
    u64 call(Marshaler& m, const char* dll, const char* function, std::initializer_list<u64> args);
    u64 vcall(Marshaler& m, GuestAddr object, u32 slot, std::initializer_list<u64> args);
    GuestAddr alloc(Marshaler& m, u32 bytes);
    void release_alloc(GuestAddr address);
    GuestAddr guest_bytes(Marshaler& m, const std::vector<u8>& bytes);
    bool ensure_vtables(Marshaler& m);
    [[nodiscard]] GuestAddr enum_vtable(Marshaler& m) const;
    [[nodiscard]] i32 screen_dpi(Marshaler& m, bool vertical);

    // Objects.
    std::shared_ptr<Picture> new_picture(Marshaler& m);
    std::shared_ptr<Picture> picture_of(GuestAddr iface, u32* slot = nullptr);
    std::shared_ptr<Picture> picture_of_cp(GuestAddr cp);
    u32 query(Marshaler& m, const std::shared_ptr<Picture>& p, const Guid& iid, GuestAddr out);
    u32 release(Marshaler& m, const std::shared_ptr<Picture>& p);
    void destroy(Marshaler& m, Picture& p);
    u32 adopt(Marshaler& m, Picture& p, const olepic::Decoded& d);
    u32 serialize(Marshaler& m, Picture& p, bool mem_copy, std::vector<u8>& out);
    u32 render(Marshaler& m, Picture& p, u64 hdc, i32 x, i32 y, i32 cx, i32 cy, i32 xs, i32 ys, i32 cxs, i32 cys,
               GuestAddr bounds);
    void notify_changed(Marshaler& m, Picture& p);

    // Streams.
    u32 read_stream(Marshaler& m, GuestAddr stream, u32 limit, std::vector<u8>& out, u64& start);
    u32 seek_stream(Marshaler& m, GuestAddr stream, u64 position);
    u32 write_stream(Marshaler& m, GuestAddr stream, const std::vector<u8>& bytes);
    u32 load_bytes(Marshaler& m, std::vector<u8> bytes, i32 cx, i32 cy, u32 flags, bool keep,
                   std::shared_ptr<Picture>& out, usize& consumed);

    // Method handlers (`this` is argument 0).
    u32 method(Marshaler& m, const std::string& name);
    u32 dispatch_invoke(Marshaler& m, const std::shared_ptr<Picture>& p);
    u32 dispatch_ids(Marshaler& m);
    u32 cp_method(Marshaler& m, const std::string& name);
    u32 enum_method(Marshaler& m, const std::string& name);
    u32 factory_method(Marshaler& m, const std::string& name);

    OleAut32Manager& m_mgr;
    std::mutex m_mutex;
    std::unordered_map<GuestAddr, std::shared_ptr<Picture>> m_by_base;
    std::unordered_map<GuestAddr, std::shared_ptr<Picture>> m_by_cp;
    std::unordered_map<GuestAddr, std::shared_ptr<Enumerator>> m_enums;
    std::unordered_map<std::string, GuestAddr> m_thunk_cache;
    GuestAddr m_vtables{0};          ///< picture vtables, then CP, enumerator, factory
    GuestAddr m_factory{0};
    bool m_vtables_64{false};
};

} // namespace vitreo::winapi::oleaut32
