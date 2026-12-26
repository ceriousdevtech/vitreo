#pragma once
/// @file vbs_value.hpp
/// @brief The VBScript engine's value model: an Automation VARIANT held on
/// the host (VARTYPE + payload), SAFEARRAYs of them, and the object
/// interface every scriptable object implements (IDispatch semantics:
/// GetIDsOfNames + Invoke with DISPATCH_* flags, DISPPARAMS in source order,
/// EXCEPINFO).
///
/// Contract sources: wtypes.h / oaidl.h (VARTYPE values, VARIANT_BOOL,
/// CY scale, DATE epoch, DISPID_* and DISPATCH_* constants, DECIMAL),
/// winerror.h (HRESULTs). The engine uses these rather than guest memory;
/// guest VARIANTs are converted at the COM boundary (vbs_com.hpp).

#include <vitreo/common.hpp>
#include <vitreo/guid.hpp>

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace vitreo::winapi::vbscript {

using HRESULT = i32;

/// winerror.h values the engine produces or interprets.
namespace hr {
inline constexpr HRESULT S_OK = 0;
inline constexpr HRESULT S_FALSE = 1;
inline constexpr HRESULT E_NOTIMPL = static_cast<HRESULT>(0x80004001u);
inline constexpr HRESULT E_NOINTERFACE = static_cast<HRESULT>(0x80004002u);
inline constexpr HRESULT E_POINTER = static_cast<HRESULT>(0x80004003u);
inline constexpr HRESULT E_ABORT = static_cast<HRESULT>(0x80004004u);
inline constexpr HRESULT E_FAIL = static_cast<HRESULT>(0x80004005u);
inline constexpr HRESULT E_UNEXPECTED = static_cast<HRESULT>(0x8000FFFFu);
inline constexpr HRESULT E_ACCESSDENIED = static_cast<HRESULT>(0x80070005u);
inline constexpr HRESULT E_OUTOFMEMORY = static_cast<HRESULT>(0x8007000Eu);
inline constexpr HRESULT E_INVALIDARG = static_cast<HRESULT>(0x80070057u);
inline constexpr HRESULT DISP_E_UNKNOWNINTERFACE = static_cast<HRESULT>(0x80020001u);
inline constexpr HRESULT DISP_E_MEMBERNOTFOUND = static_cast<HRESULT>(0x80020003u);
inline constexpr HRESULT DISP_E_PARAMNOTFOUND = static_cast<HRESULT>(0x80020004u);
inline constexpr HRESULT DISP_E_TYPEMISMATCH = static_cast<HRESULT>(0x80020005u);
inline constexpr HRESULT DISP_E_UNKNOWNNAME = static_cast<HRESULT>(0x80020006u);
inline constexpr HRESULT DISP_E_NONAMEDARGS = static_cast<HRESULT>(0x80020007u);
inline constexpr HRESULT DISP_E_BADVARTYPE = static_cast<HRESULT>(0x80020008u);
inline constexpr HRESULT DISP_E_EXCEPTION = static_cast<HRESULT>(0x80020009u);
inline constexpr HRESULT DISP_E_OVERFLOW = static_cast<HRESULT>(0x8002000Au);
inline constexpr HRESULT DISP_E_BADINDEX = static_cast<HRESULT>(0x8002000Bu);
inline constexpr HRESULT DISP_E_ARRAYISLOCKED = static_cast<HRESULT>(0x8002000Du);
inline constexpr HRESULT DISP_E_BADPARAMCOUNT = static_cast<HRESULT>(0x8002000Eu);
inline constexpr HRESULT DISP_E_PARAMNOTOPTIONAL = static_cast<HRESULT>(0x8002000Fu);
inline constexpr HRESULT DISP_E_NOTACOLLECTION = static_cast<HRESULT>(0x80020011u);
inline constexpr HRESULT DISP_E_DIVBYZERO = static_cast<HRESULT>(0x80020012u);
inline constexpr HRESULT CO_E_CLASSSTRING = static_cast<HRESULT>(0x800401F3u);
inline constexpr HRESULT REGDB_E_CLASSNOTREG = static_cast<HRESULT>(0x80040154u);
inline constexpr HRESULT MK_E_SYNTAX = static_cast<HRESULT>(0x800401E4u);
inline constexpr HRESULT MK_E_UNAVAILABLE = static_cast<HRESULT>(0x800401E3u);
inline constexpr HRESULT CLASS_E_NOAGGREGATION = static_cast<HRESULT>(0x80040110u);
/// MAKE_HRESULT(SEVERITY_ERROR, FACILITY_CONTROL, code): how VBScript
/// reports its own error numbers through COM.
[[nodiscard]] constexpr HRESULT control(u32 code) {
    return static_cast<HRESULT>(0x800A0000u | (code & 0xFFFFu));
}
[[nodiscard]] constexpr bool failed(HRESULT h) { return h < 0; }
}  // namespace hr

/// VARTYPE (wtypes.h).
namespace vt {
inline constexpr u16 Empty = 0, Null = 1, I2 = 2, I4 = 3, R4 = 4, R8 = 5, CY = 6, Date = 7, BStr = 8,
                     Dispatch = 9, Error = 10, Bool = 11, Variant = 12, Unknown = 13, Decimal = 14, I1 = 16,
                     UI1 = 17, UI2 = 18, UI4 = 19, I8 = 20, UI8 = 21, Int = 22, UInt = 23, Array = 0x2000,
                     ByRef = 0x4000;
}

/// DISPID_* and DISPATCH_* (oaidl.h).
inline constexpr i32 DISPID_VALUE = 0;
inline constexpr i32 DISPID_UNKNOWN = -1;
inline constexpr i32 DISPID_PROPERTYPUT = -3;
inline constexpr i32 DISPID_NEWENUM = -4;
inline constexpr i32 DISPID_EVALUATE = -5;
inline constexpr u16 DISPATCH_METHOD = 1;
inline constexpr u16 DISPATCH_PROPERTYGET = 2;
inline constexpr u16 DISPATCH_PROPERTYPUT = 4;
inline constexpr u16 DISPATCH_PROPERTYPUTREF = 8;

/// DECIMAL (wtypes.h): a 96-bit unsigned integer scaled by 10^-scale.
struct Decimal {
    u8 scale{0};
    bool negative{false};
    u32 hi{0};
    u64 lo{0};
    [[nodiscard]] double to_double() const;
    [[nodiscard]] static std::optional<Decimal> from_double(double value);
};

class Object;
struct SafeArray;
using ObjectRef = std::shared_ptr<Object>;
using ArrayRef = std::shared_ptr<SafeArray>;

/// One VARIANT. Integers (I1..UI8, BOOL as VARIANT_BOOL, ERROR's SCODE,
/// CY's scaled int64) live in `i`; R8 and DATE in `d`; R4 in `f`.
/// A null object pointer is Nothing. Arrays are shared on copy; the
/// interpreter copies them where VBScript gives value semantics.
struct Value {
    u16 type{vt::Empty};
    union {
        i64 i;
        double d;
        float f;
    };
    std::u16string str;
    ObjectRef obj;
    ArrayRef arr;
    Decimal dec;
    /// The value came straight from a literal constant in the source (the
    /// comparison operators coerce the other operand to a literal's type).
    bool literal{false};
    /// A BSTR of odd byte length (ChrB, LeftB, ...): the last unit holds the
    /// final byte in its low half.
    bool odd_byte{false};

    Value() : i(0) {}
    Value(const Value& o) = default;
    Value(Value&& o) noexcept = default;
    Value& operator=(const Value& o) = default;
    Value& operator=(Value&& o) noexcept = default;

    [[nodiscard]] static Value empty() { return {}; }
    [[nodiscard]] static Value null() { Value v; v.type = vt::Null; return v; }
    [[nodiscard]] static Value i2(i16 x) { Value v; v.type = vt::I2; v.i = x; return v; }
    [[nodiscard]] static Value i4(i32 x) { Value v; v.type = vt::I4; v.i = x; return v; }
    [[nodiscard]] static Value ui1(u8 x) { Value v; v.type = vt::UI1; v.i = x; return v; }
    [[nodiscard]] static Value r4(float x) { Value v; v.type = vt::R4; v.f = x; return v; }
    [[nodiscard]] static Value r8(double x) { Value v; v.type = vt::R8; v.d = x; return v; }
    [[nodiscard]] static Value date(double x) { Value v; v.type = vt::Date; v.d = x; return v; }
    [[nodiscard]] static Value cy(i64 scaled) { Value v; v.type = vt::CY; v.i = scaled; return v; }
    [[nodiscard]] static Value boolean(bool b) { Value v; v.type = vt::Bool; v.i = b ? -1 : 0; return v; }
    [[nodiscard]] static Value error(HRESULT scode) { Value v; v.type = vt::Error; v.i = scode; return v; }
    /// VT_ERROR DISP_E_PARAMNOTFOUND: an omitted optional argument.
    [[nodiscard]] static Value missing() { return error(hr::DISP_E_PARAMNOTFOUND); }
    [[nodiscard]] static Value string(std::u16string s) { Value v; v.type = vt::BStr; v.str = std::move(s); return v; }
    [[nodiscard]] static Value object(ObjectRef o) { Value v; v.type = vt::Dispatch; v.obj = std::move(o); return v; }
    [[nodiscard]] static Value nothing() { Value v; v.type = vt::Dispatch; return v; }
    [[nodiscard]] static Value array(ArrayRef a) {
        Value v;
        v.type = static_cast<u16>(vt::Array | vt::Variant);
        v.arr = std::move(a);
        return v;
    }

    [[nodiscard]] bool is_empty() const { return type == vt::Empty; }
    [[nodiscard]] bool is_null() const { return type == vt::Null; }
    [[nodiscard]] bool is_object() const { return type == vt::Dispatch || type == vt::Unknown; }
    [[nodiscard]] bool is_array() const { return (type & vt::Array) != 0; }
    [[nodiscard]] bool is_string() const { return type == vt::BStr; }
    [[nodiscard]] bool is_missing() const { return type == vt::Error && i == hr::DISP_E_PARAMNOTFOUND; }
    [[nodiscard]] bool is_numeric_type() const;
    /// Drop the literal marker (stored values are never literals).
    [[nodiscard]] Value stored() const { Value v = *this; v.literal = false; return v; }
};

/// SAFEARRAY of VARIANTs (the only element type VBScript creates; arrays
/// of other element types arriving from COM are converted to VARIANT
/// elements and remember their original type). Elements are stored with
/// the first subscript varying fastest, as SAFEARRAY lays them out.
struct SafeArray {
    struct Bound {
        i32 lbound{0};
        u32 count{0};
    };
    std::vector<Bound> dims;   ///< dims[0] is the first (leftmost) subscript
    std::vector<Value> data;
    u16 element_type{vt::Variant};
    bool fixed{false};         ///< Dim a(n): ReDim/Erase-to-unallocated refuse
    int locks{0};              ///< elements passed ByRef or iterated: ReDim refuses

    [[nodiscard]] static ArrayRef make(const std::vector<Bound>& dims);
    [[nodiscard]] static ArrayRef vector(std::vector<Value> items);
    /// Index of an element; nullopt when out of range.
    [[nodiscard]] std::optional<usize> offset(const std::vector<i32>& subscripts) const;
    [[nodiscard]] ArrayRef clone() const;
};

/// EXCEPINFO (oaidl.h) as the engine keeps it.
struct ExcepInfo {
    u16 code{0};
    std::u16string source;
    std::u16string description;
    std::u16string help_file;
    u32 help_context{0};
    HRESULT scode{0};
};

/// The arguments of one Invoke, in source order (DISPPARAMS holds them
/// reversed; the COM boundary reverses). byref[i] marks an argument the
/// callee may write back through.
struct Args {
    std::vector<Value*> values;
    std::vector<bool> byref;
    [[nodiscard]] usize size() const { return values.size(); }
    [[nodiscard]] Value& operator[](usize i) const { return *values[i]; }
};

class Enumerator;
class ClassInstance;

/// A scriptable object (IDispatch). Names are case-insensitive.
class Object : public std::enable_shared_from_this<Object> {
public:
    virtual ~Object() = default;
    /// IDispatch::GetIDsOfNames for one name.
    virtual HRESULT get_dispid(std::u16string_view name, i32& dispid) = 0;
    /// IDispatch::Invoke. A put passes the new value as the last argument.
    virtual HRESULT invoke(i32 dispid, u16 flags, Args& args, Value* result, ExcepInfo& excep) = 0;
    /// TypeName(): the object's ITypeInfo name, "Object" when it has none.
    [[nodiscard]] virtual std::u16string type_name() { return u"Object"; }
    /// The identity `Is` compares (a guest object's IUnknown).
    [[nodiscard]] virtual const void* identity() const { return this; }
    /// VT_UNKNOWN only (no IDispatch).
    [[nodiscard]] virtual bool dispatchless() const { return false; }
    /// IEnumVARIANT behind this object, when it is one.
    [[nodiscard]] virtual Enumerator* as_enumerator() { return nullptr; }
    /// A VBScript Class instance (the interpreter reaches its private
    /// members through Me); null for every other object.
    [[nodiscard]] virtual ClassInstance* as_class_instance() { return nullptr; }
    /// Host components that hand out objects over a native handle (msi.dll's
    /// MSIHANDLE) identify their own objects by a tag of their choosing.
    [[nodiscard]] virtual const void* native_kind() const { return nullptr; }
    [[nodiscard]] virtual u64 native_handle() const { return 0; }
};

/// IEnumVARIANT::Next one element at a time.
class Enumerator : public Object {
public:
    /// S_OK with @p out, S_FALSE at the end, or a failure.
    virtual HRESULT next(Value& out) = 0;
    HRESULT get_dispid(std::u16string_view, i32&) override { return hr::DISP_E_UNKNOWNNAME; }
    HRESULT invoke(i32, u16, Args&, Value*, ExcepInfo&) override { return hr::DISP_E_MEMBERNOTFOUND; }
    [[nodiscard]] bool dispatchless() const override { return true; }
    Enumerator* as_enumerator() override { return this; }
};

/// ASCII/Unicode simple case folding for identifier comparison.
[[nodiscard]] std::u16string fold(std::u16string_view name);
[[nodiscard]] bool iequals(std::u16string_view a, std::u16string_view b);
[[nodiscard]] std::u16string to_u16(std::string_view utf8);
[[nodiscard]] std::string to_utf8(std::u16string_view text);

}  // namespace vitreo::winapi::vbscript
