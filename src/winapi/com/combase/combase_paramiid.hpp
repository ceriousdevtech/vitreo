// SPDX-License-Identifier: LGPL-2.1-only
/// @file combase_paramiid.hpp
/// @brief RoGetParameterizedTypeInstanceIID and its extra-handle accessors
///        (combase.dll, api-ms-win-core-winrt-roparameterizediid-l1-1-0).
///
/// Sources: Windows SDK winrt\roparameterizediid.h (the two interfaces and
/// three functions), the Windows Runtime type system spec on Learn
/// ("Guid generation for parameterized types": the signature grammar and
/// the RFC 4122 version 5 SHA-1 UUID over namespace
/// 11f47ad5-7b73-42c0-abae-878b1e16adee), and the probe
/// tools/oracle_probe/roparamiid/roparamiid_probe.cpp ->
/// roparamiid_probe.expected for what the spec leaves open:
///  - base type names (resolved without the locator): UInt8 u1, Int16 i2,
///    UInt16 u2, Int32 i4, UInt32 u4, Int64 i8, UInt64 u8, Single f4,
///    Double f8, Boolean b1, Char16 c2, String string, Guid g16, Object
///    cinterface(IInspectable); every other name is located;
///  - a parameterized delegate is "pinterface(...)" too;
///  - SetRuntimeClass/InterfaceGroupSimpleDefault with no IID locates the
///    default interface's name; the Set* name parameter names the type;
///  - an enum's base type maps through the same table;
///  - the locator not calling the builder, or calling it twice: E_INVALIDARG;
///    a locator failure: its HRESULT; too few or too many name elements:
///    E_INVALIDARG; zero elements: E_UNEXPECTED;
///  - on failure *iid is all zero and *pExtra still receives a handle the
///    caller frees; RoFreeParameterizedTypeExtra(NULL) is a no-op;
///  - a non-parameterized name (an interface, a base type) succeeds: the
///    IID of its own signature.
/// No cache: each call locates every non-base name it meets.
#pragma once

#include <vitreo/common.hpp>

#include <array>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace vitreo::winapi {

struct DllExports;

namespace paramiid {

constexpr u32 kS_OK = 0;
constexpr u32 kE_INVALIDARG = 0x80070057u;
constexpr u32 kE_UNEXPECTED = 0x8000FFFFu;
constexpr u32 kE_POINTER = 0x80004003u;
constexpr u32 kE_OUTOFMEMORY = 0x8007000Eu;

/// A name element: the guest pointer it came from (handed back to the
/// locator as is) and its text.
struct Name {
    u64 guest = 0;
    std::string text;   // UTF-8
};

/// What one IRoMetaDataLocator::Locate call told the builder.
struct Record {
    enum class Kind : u8 {
        None, Interface, Delegate, InterfaceGroupSimple, InterfaceGroupParameterized,
        RuntimeClassSimple, RuntimeClassParameterized, Struct, Enum,
        ParameterizedInterface, ParameterizedDelegate,
    };
    Kind kind = Kind::None;
    u32 calls = 0;
    std::array<u8, 16> guid{};          // GUID in memory layout
    bool has_guid = false;
    std::string name;
    Name default_name;                   // the *Simple* forms
    std::vector<Name> elements;          // the *Parameterized* forms, struct fields, enum base
    u32 num_args = 0;
};

/// Calls the guest locator for @p name; the builder methods it invokes fill
/// @p out. Returns the locator's HRESULT.
using Locate = std::function<u32(const Name& name, Record& out)>;

/// "{xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx}" (lower case) of a GUID in
/// memory layout.
[[nodiscard]] std::string guid_text(const std::array<u8, 16>& guid);

/// The base-type signature of @p name, if it is a base type.
[[nodiscard]] std::optional<std::string> base_signature(const std::string& name);

/// UUID version 5 of @p signature in the WinRT pinterface namespace, in
/// memory layout.
[[nodiscard]] std::array<u8, 16> signature_iid(const std::string& signature);

struct Result {
    u32 hr = kS_OK;
    std::array<u8, 16> iid{};
    std::string signature;   // complete on success, the part built so far on failure
};

/// RoGetParameterizedTypeInstanceIID's computation.
[[nodiscard]] Result compute(const std::vector<Name>& names, const Locate& locate);

/// Guest bindings: RoGetParameterizedTypeInstanceIID,
/// RoFreeParameterizedTypeExtra, RoParameterizedTypeExtraGetTypeSignature
/// and the internal IRoSimpleMetaDataBuilder methods.
struct GuestServices {
    /// Call a guest function (this-call / stdcall) with integer arguments.
    std::function<u64(u64 function, const u64* args, usize count, bool is_64bit)> call;
    /// Allocate / free guest memory for the builder object and extra handles.
    std::function<u64(u64 bytes)> alloc;
    std::function<void(u64 address)> free;
    /// Address of an internal export of combase.dll registered by
    /// add_exports (resolved after registration).
    std::function<u64(const char* name)> thunk;
};

void add_exports(DllExports& exports, GuestServices services);

}  // namespace paramiid
}  // namespace vitreo::winapi
