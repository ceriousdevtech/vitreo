#pragma once
/// @file vbs_com.hpp
/// @brief The COM boundary of the script engine: guest COM objects as
/// engine objects (IDispatch / IEnumVARIANT called through their guest
/// vtables), engine objects as guest IDispatchEx / IEnumVARIANT interfaces,
/// VARIANT / SAFEARRAY / BSTR conversion for both guest bitnesses, and the
/// EngineHost that creates objects through the guest's ole32
/// (CLSIDFromProgID + CoCreateInstance, GetObject's monikers).
///
/// Layouts: oaidl.h / wtypes.h (VARIANT 16 bytes on x86 and 24 on x64,
/// DISPPARAMS, EXCEPINFO, SAFEARRAY, DECIMAL), vtable orders: oaidl.h
/// (IDispatch, IEnumVARIANT, ITypeInfo), DispEx.h (IDispatchEx).

#include "winapi/script/vbscript/vbs_engine.hpp"

#include <functional>
#include <memory>
#include <string_view>
#include <vector>

namespace vitreo { class GuestMemory; }
namespace vitreo::winapi { class Marshaler; }

namespace vitreo::winapi::vbscript {

/// What the boundary needs from the guest process.
class GuestComPort {
public:
    virtual ~GuestComPort() = default;
    virtual GuestMemory& memory() = 0;
    [[nodiscard]] virtual bool is_64bit() const = 0;
    /// Call guest code at @p fn (a vtable method gets `this` as args[0]).
    virtual u64 call(GuestAddr fn, const std::vector<u64>& args) = 0;
    /// A Vitreo DLL export as a guest address (0 when absent).
    [[nodiscard]] virtual GuestAddr export_address(std::string_view dll, std::string_view name) = 0;
    /// The thread's user default LCID for Invoke.
    [[nodiscard]] virtual u32 lcid() { return 0x0400; }  // LOCALE_USER_DEFAULT
};

/// The thunk names of the exported interfaces (registered as vbscript.dll
/// exports by the DLL registry, see com_thunk_exports()).
struct ThunkExport {
    const char* name;
    u16 stack_bytes;   ///< x86 stdcall argument bytes, `this` included
    u32 (*fn)(Marshaler& m);
};
[[nodiscard]] const std::vector<ThunkExport>& com_thunk_exports();

/// Install the process's port (one per guest process).
void set_guest_com_port(GuestComPort* port);
[[nodiscard]] GuestComPort* guest_com_port();

/// An AddRef'd guest interface pointer as an engine object (an exported
/// engine object comes back as itself). @p dispatch: it is an IDispatch.
[[nodiscard]] ObjectRef wrap_guest(GuestComPort& port, GuestAddr punk, bool dispatch);
/// An engine object as an AddRef'd guest IDispatch (or IEnumVARIANT for an
/// enumerator); 0 on failure.
[[nodiscard]] GuestAddr export_object(GuestComPort& port, const ObjectRef& obj);

/// An IClassFactory whose CreateInstance hands out @p create's object
/// (aggregation refused: CLASS_E_NOAGGREGATION); AddRef'd, 0 on failure.
[[nodiscard]] GuestAddr export_class_factory(GuestComPort& port, std::function<ObjectRef()> create);
/// The same for a class whose instances are guest interfaces of their own
/// (@p create returns an AddRef'd IUnknown, 0 on failure).
[[nodiscard]] GuestAddr export_raw_class_factory(GuestComPort& port, std::function<GuestAddr()> create);
/// IID_IClassFactory {00000001-0000-0000-C000-000000000046} (unknwn.h).
inline constexpr Guid kIidIClassFactory{0x00000001, 0x0000, 0x0000, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
/// DllGetClassObject for @p factories (CLSID -> creator): a factory for a
/// known CLSID, CLASS_E_CLASSNOTAVAILABLE otherwise.
[[nodiscard]] HRESULT get_class_object(GuestComPort& port, GuestAddr rclsid, GuestAddr riid, GuestAddr ppv,
                                       const std::vector<std::pair<Guid, std::function<ObjectRef()>>>& factories);

/// VARIANT conversion. read_variant copies (ownership stays with the
/// guest); write_variant fills a VARIANT the guest then owns.
[[nodiscard]] Value read_variant(GuestComPort& port, GuestAddr var);
void write_variant(GuestComPort& port, const Value& v, GuestAddr var);
/// VariantClear through the guest's oleaut32.
void clear_variant(GuestComPort& port, GuestAddr var);
[[nodiscard]] u32 variant_size(const GuestComPort& port);

/// Guest BSTRs (SysAllocStringLen / SysFreeString through oleaut32).
[[nodiscard]] GuestAddr alloc_bstr(GuestComPort& port, std::u16string_view s);
[[nodiscard]] std::u16string read_bstr(GuestComPort& port, GuestAddr bstr);
void free_bstr(GuestComPort& port, GuestAddr bstr);
/// CoTaskMemAlloc'd zeroed guest memory / CoTaskMemFree.
[[nodiscard]] GuestAddr task_alloc(GuestComPort& port, u32 bytes);
void task_free(GuestComPort& port, GuestAddr at);

/// EngineHost over the guest's COM (CreateObject, GetObject) and user32
/// (MsgBox, InputBox: the dialog's owner window from @p owner_window).
class GuestEngineHost final : public EngineHost {
public:
    GuestEngineHost(GuestComPort& port, std::function<u64()> owner_window = {}, std::u16string default_title = u"VBScript");
    HRESULT create_object(const std::u16string& progid, const std::u16string& server, Value& out) override;
    HRESULT get_object(const std::u16string* path, const std::u16string* progid, Value& out) override;
    HRESULT message_box(const std::u16string& prompt, i32 buttons, const std::u16string& title, i32& result) override;
    HRESULT input_box(const std::u16string& prompt, const std::u16string& title, const std::u16string& default_text,
                      std::optional<std::u16string>& result) override;

private:
    GuestComPort& port_;
    std::function<u64()> owner_;
    std::u16string title_;
};

}  // namespace vitreo::winapi::vbscript
