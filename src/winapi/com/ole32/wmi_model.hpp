#pragma once
/// @file wmi_model.hpp
/// @brief WMI's data model as an in-process client observes it: class schema,
/// CIM values, instances and the objects IWbemClassObject exposes (including
/// the ten system properties), object paths, and WQL data queries.
///
/// Guest-independent so it can be tested directly; wmi_provider.cpp puts the
/// COM surface on top of it. Contract sources:
///   * the class schema (property names, CIMTYPEs, key qualifiers, local vs
///     inherited) is generated from tests/oracle_data/wmi_contract_probe.expected
///     (wmi_schema_generated.inc, tools/gen_wmi_schema.py);
///   * the system properties of full, projected and class objects, the error
///     HRESULTs, and the property orders are the same recording;
///   * WQL: Learn "WQL (SQL for WMI)", "WQL Operators", "LIKE Operator",
///     "SELECT Statement for Data Queries", "ASSOCIATORS OF Statement",
///     "REFERENCES OF Statement"; object paths: Learn "Describing an Instance
///     Object Path"; CIMTYPE -> VARIANT: Learn "CIMTYPE_ENUMERATION" and
///     "Numbers" (64-bit integers travel as VT_BSTR, 16-bit unsigned as VT_I4).

#include <vitreo/common.hpp>

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>
#include "vitreo/case_fold.hpp"

namespace vitreo::winapi::wmi {

// --- schema ------------------------------------------------------------------

struct WmiPropSpec {
    const char16_t* name;
    u16 cimtype;
    bool key;
    bool local;  ///< defined by this class (flavor 0) rather than inherited
};

struct WmiClassSpec {
    const char16_t* ns;
    const char16_t* name;
    const char16_t* superclass;  ///< empty for a root class
    const char16_t* dynasty;
    const char16_t* const* derivation;
    u32 derivation_count;
    const WmiPropSpec* props;
    u32 prop_count;
};

/// CIMTYPE_ENUMERATION (wbemcli.h).
enum CimType : u16 {
    CIM_ILLEGAL = 0xFFF, CIM_EMPTY = 0, CIM_SINT8 = 16, CIM_UINT8 = 17, CIM_SINT16 = 2,
    CIM_UINT16 = 18, CIM_SINT32 = 3, CIM_UINT32 = 19, CIM_SINT64 = 20, CIM_UINT64 = 21,
    CIM_REAL32 = 4, CIM_REAL64 = 5, CIM_BOOLEAN = 11, CIM_STRING = 8, CIM_DATETIME = 101,
    CIM_REFERENCE = 102, CIM_CHAR16 = 103, CIM_OBJECT = 13, CIM_FLAG_ARRAY = 0x2000,
};

/// The VARTYPE a property of @p cimtype travels as (Learn "Numbers").
[[nodiscard]] u16 variant_type_for(u16 cimtype);
[[nodiscard]] bool cim_is_integer(u16 cimtype);

/// Case-insensitive lookups (WMI names are case-insensitive).
[[nodiscard]] bool namespace_exists(std::u16string_view ns);
[[nodiscard]] const WmiClassSpec* find_class(std::u16string_view ns, std::u16string_view name);
[[nodiscard]] std::vector<const WmiClassSpec*> classes_in(std::u16string_view ns);
[[nodiscard]] int find_property(const WmiClassSpec& cls, std::u16string_view name);
/// @p cls is @p ancestor or derives from it.
[[nodiscard]] bool class_is_a(const WmiClassSpec& cls, std::u16string_view ancestor);

// --- values ------------------------------------------------------------------

/// A non-NULL CIM value. Integers of every width (including the 64-bit ones,
/// which a VARIANT carries as a decimal string) hold their value in `i`;
/// strings, datetimes and references in `s`.
struct CimValue {
    std::variant<bool, i64, u64, double, std::u16string, std::vector<std::u16string>,
                 std::vector<i64>>
        v;
    static CimValue boolean(bool b) { return {b}; }
    static CimValue integer(i64 i) { return {i}; }
    static CimValue unsigned_integer(u64 u) { return {u}; }
    static CimValue real(double d) { return {d}; }
    static CimValue string(std::u16string s) { return {std::move(s)}; }
    static CimValue strings(std::vector<std::u16string> s) { return {std::move(s)}; }
    static CimValue integers(std::vector<i64> s) { return {std::move(s)}; }
};

/// One instance as a provider produces it: a value (or NULL) per property of
/// its class, in schema order.
struct WmiInstance {
    const WmiClassSpec* cls = nullptr;
    std::vector<std::optional<CimValue>> values;
};

[[nodiscard]] WmiInstance make_instance(const WmiClassSpec& cls);
/// Set a property by name; false when the class has no such property.
bool set_value(WmiInstance& inst, std::u16string_view name, CimValue value);

// --- objects -------------------------------------------------------------------

/// What one IWbemClassObject holds.
struct WmiObject {
    const WmiClassSpec* cls = nullptr;  ///< null for GetObject(NULL)'s empty class
    bool is_class = false;              ///< __GENUS 1
    /// The object carries __SUPERCLASS, __DYNASTY, __DERIVATION, __SERVER,
    /// __NAMESPACE and __PATH: false for a projection of named properties.
    bool full = true;
    /// The object carries __SERVER, __NAMESPACE and __PATH: a full object, or
    /// a projection that names a system property (recording "proj-system").
    bool locatable = true;
    std::u16string server;  ///< the computer name (__SERVER)
    std::vector<std::optional<CimValue>> values;  ///< per class property
    std::vector<bool> present;                    ///< property is part of the object
};

/// The system property names in GetNames(WBEM_FLAG_ALWAYS) order.
inline constexpr std::u16string_view kSystemProperties[] = {
    u"__GENUS", u"__CLASS", u"__SUPERCLASS", u"__DYNASTY", u"__RELPATH",
    u"__PROPERTY_COUNT", u"__DERIVATION", u"__SERVER", u"__NAMESPACE", u"__PATH"};
[[nodiscard]] bool is_system_property(std::u16string_view name);
/// A system property's value on @p obj (nullopt is NULL), and its CIMTYPE.
[[nodiscard]] std::optional<CimValue> system_value(const WmiObject& obj, std::u16string_view name);
[[nodiscard]] u16 system_cimtype(std::u16string_view name);

[[nodiscard]] WmiObject object_from_instance(const WmiInstance& inst, std::u16string server);
[[nodiscard]] WmiObject class_object(const WmiClassSpec& cls, std::u16string server);

/// __RELPATH (nullopt when the object lacks a key value).
[[nodiscard]] std::optional<std::u16string> relative_path(const WmiObject& obj);
[[nodiscard]] std::u16string full_path(const WmiObject& obj, std::u16string_view relpath);
/// The decimal / quoted text a key or a MOF property value is written with.
[[nodiscard]] std::u16string value_text(const CimValue& value, u16 cimtype);

/// IWbemClassObject::GetObjectText(0): the object as MOF.
[[nodiscard]] std::u16string object_text(const WmiObject& obj);

// --- object paths ----------------------------------------------------------------

struct ObjectPath {
    std::u16string server;     ///< empty when absent
    std::u16string ns;         ///< empty when absent
    std::u16string class_name;
    bool singleton = false;    ///< Class=@
    std::vector<std::pair<std::u16string, std::u16string>> keys;  ///< name (may be empty), raw value text
};
[[nodiscard]] std::optional<ObjectPath> parse_object_path(std::u16string_view text);
/// The instance of @p instances the path names, or null.
[[nodiscard]] const WmiInstance* resolve_path(const ObjectPath& path,
                                              const std::vector<WmiInstance>& instances);
[[nodiscard]] bool path_names(const ObjectPath& path, const WmiInstance& inst);

// --- WQL -------------------------------------------------------------------------

/// HRESULTs the recording measured (winerror.h WBEM_E_*).
inline constexpr u32 kWBEM_S_NO_ERROR = 0;
inline constexpr u32 kWBEM_S_FALSE = 1;
inline constexpr u32 kWBEM_S_NO_MORE_DATA = 0x00040005u;
inline constexpr u32 kWBEM_E_FAILED = 0x80041001u;
inline constexpr u32 kWBEM_E_NOT_FOUND = 0x80041002u;
inline constexpr u32 kWBEM_E_ACCESS_DENIED = 0x80041003u;
inline constexpr u32 kWBEM_E_OUT_OF_MEMORY = 0x80041006u;
inline constexpr u32 kWBEM_E_INVALID_PARAMETER = 0x80041008u;
inline constexpr u32 kWBEM_E_NOT_SUPPORTED = 0x8004100Cu;
inline constexpr u32 kWBEM_E_INVALID_NAMESPACE = 0x8004100Eu;
inline constexpr u32 kWBEM_E_INVALID_CLASS = 0x80041010u;
inline constexpr u32 kWBEM_E_TYPE_MISMATCH = 0x80041005u;
inline constexpr u32 kWBEM_E_INVALID_OPERATION = 0x80041016u;
inline constexpr u32 kWBEM_E_INVALID_QUERY = 0x80041017u;
inline constexpr u32 kWBEM_E_INVALID_QUERY_TYPE = 0x80041018u;
inline constexpr u32 kWBEM_E_UNEXPECTED = 0x8004101Du;
inline constexpr u32 kWBEM_E_LOCAL_CREDENTIALS = 0x80041064u;

struct WqlExpr;

struct WqlQuery {
    enum class Kind : u8 { Select, Associators, References } kind = Kind::Select;
    // SELECT
    bool select_all = true;
    std::vector<std::u16string> select;  ///< as written (validated against the class)
    std::u16string from;
    bool meta_class = false;             ///< FROM meta_class
    std::shared_ptr<WqlExpr> where;
    // ASSOCIATORS OF / REFERENCES OF
    ObjectPath source;
    std::u16string assoc_class, result_class, role, result_role, required_qualifier,
        required_assoc_qualifier;
    bool class_defs_only = false;
    bool keys_only = false;
};

struct WqlParseResult {
    u32 hr = kWBEM_S_NO_ERROR;
    WqlQuery query;
    std::string unimplemented;  ///< a valid WQL form Vitreo does not evaluate
};
/// Parse and validate @p text against namespace @p ns (class and property
/// names). hr is WBEM_E_INVALID_QUERY / WBEM_E_INVALID_CLASS as Windows reports.
[[nodiscard]] WqlParseResult parse_wql(std::u16string_view text, std::u16string_view ns);

/// The WHERE clause holds for @p obj (a full object of the class or a subclass).
[[nodiscard]] bool wql_matches(const WqlExpr* where, const WmiObject& obj);
/// WQL LIKE (Learn "LIKE Operator"): %, _, [set], [^set], [a-z]; case-insensitive.
[[nodiscard]] bool wql_like(std::u16string_view text, std::u16string_view pattern);

/// Run a parsed query over @p instances (every instance of the namespace) and
/// produce the result objects in order. hr reports a failure that surfaces
/// while evaluating (an ASSOCIATORS OF source that does not exist).
struct WqlResult {
    u32 hr = kWBEM_S_NO_ERROR;
    std::vector<WmiObject> objects;
};
[[nodiscard]] WqlResult run_wql(const WqlQuery& q, std::u16string_view ns,
                                const std::vector<WmiInstance>& instances,
                                const std::u16string& server);

/// Lowercase-ASCII helpers shared with the provider.
[[nodiscard]] std::u16string widen(std::string_view utf8);
[[nodiscard]] std::string narrow(std::u16string_view text);

} // namespace vitreo::winapi::wmi
