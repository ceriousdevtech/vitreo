#pragma once
/// @file vbs_error.hpp
/// @brief VBScript error numbers, their messages, and how HRESULTs map onto
/// them.
///
/// Every message and every HRESULT mapping is measured with the real
/// vbscript.dll (cscript on winoracle, x64 and x86 identical):
/// tools/oracle_probe/vbscript/scripts/errors.vbs (runtime numbers),
/// errtext_compile.vbs (compilation numbers 1001-1058, the 5016-5021 regular
/// expression numbers, 32766-32770 and 32811), errtext_hresult.vbs (Err.Raise
/// of HRESULTs) with tests/oracle_data/vbscript/*.expected.

#include "winapi/script/vbscript/vbs_value.hpp"

#include <string>

namespace vitreo::winapi::vbscript {

/// Runtime error numbers the engine raises (VBScript Language Reference
/// "VBScript Run-time Errors").
namespace err {
inline constexpr i32 InvalidCall = 5, Overflow = 6, OutOfMemory = 7, Subscript = 9, ArrayLocked = 10,
                     DivByZero = 11, TypeMismatch = 13, OutOfStringSpace = 14, OutOfStack = 28,
                     SubNotDefined = 35, BadFileNameOrNumber = 52, FileNotFound = 53, BadFileMode = 54,
                     FileAlreadyOpen = 55, DeviceIO = 57, FileExists = 58, DiskFull = 61, InputPastEnd = 62,
                     PermissionDenied = 70, DiskNotReady = 71, RenameDifferentDrive = 74, PathFileAccess = 75,
                     PathNotFound = 76, ObjectNotSet = 91, ForNotInitialized = 92, InvalidNull = 94,
                     ObjectRequired = 424, CantCreateObject = 429, NoAutomation = 430, FileClassNotFound = 432,
                     NoSuchMember = 438, NoSuchAction = 445, NoNamedArgs = 446, NamedArgNotFound = 448,
                     ArgNotOptional = 449, WrongArgs = 450, NotACollection = 451, KeyExists = 457,
                     UnsupportedType = 458, VariableUndefined = 500, IllegalAssignment = 501,
                     NotSafeScripting = 502, NotSafeInit = 503, NotSafeCreate = 504, InvalidReference = 505,
                     ClassNotDefined = 506, Exception = 507, RegExpExpected = 5016, RegExpSyntax = 5017,
                     RegExpQuantifier = 5018, RegExpBracket = 5019, RegExpParen = 5020, RegExpRange = 5021,
                     ElementNotFound = 32811;
}

/// Compilation error numbers (raised by the parser; Execute/Eval report
/// them as runtime errors with the compilation source).
namespace cerr {
inline constexpr i32 Syntax = 1002, ExpectedColon = 1003, ExpectedLParen = 1005, ExpectedRParen = 1006,
                     ExpectedRBracket = 1007, ExpectedIdentifier = 1010, ExpectedEquals = 1011,
                     ExpectedIf = 1012, ExpectedTo = 1013, ExpectedEnd = 1014, ExpectedFunction = 1015,
                     ExpectedSub = 1016, ExpectedThen = 1017, ExpectedWend = 1018, ExpectedLoop = 1019,
                     ExpectedNext = 1020, ExpectedCase = 1021, ExpectedSelect = 1022,
                     ExpectedExpression = 1023, ExpectedStatement = 1024, ExpectedEndOfStatement = 1025,
                     ExpectedInteger = 1026, ExpectedWhileUntil = 1027, ExpectedWhileUntilEos = 1028,
                     ExpectedWith = 1029, IdentifierTooLong = 1030, InvalidNumber = 1031,
                     InvalidCharacter = 1032, UnterminatedString = 1033, UnterminatedComment = 1034,
                     InvalidMe = 1037, LoopWithoutDo = 1038, InvalidExit = 1039, InvalidForVariable = 1040,
                     NameRedefined = 1041, MustBeFirst = 1042, AssignNonByVal = 1043, ParenSub = 1044,
                     ExpectedLiteral = 1045, ExpectedIn = 1046, ExpectedClass = 1047, InsideClass = 1048,
                     ExpectedLetSetGet = 1049, ExpectedProperty = 1050, PropertyArgCount = 1051,
                     MultipleDefault = 1052, InitTerminateArgs = 1053, PropertyNeedsArg = 1054,
                     UnexpectedNext = 1055, DefaultOnlyOn = 1056, DefaultNeedsPublic = 1057,
                     DefaultOnlyGet = 1058;
}

/// "Microsoft VBScript runtime error" / "Microsoft VBScript compilation error".
inline constexpr std::u16string_view kRuntimeSource = u"Microsoft VBScript runtime error";
inline constexpr std::u16string_view kCompileSource = u"Microsoft VBScript compilation error";

/// A raised error on its way to the nearest On Error Resume Next or the
/// host. `number` is what Err.Number shows: a VBScript number, or the HRESULT
/// (as a signed long) when it does not map to one.
struct ScriptError {
    i32 number{0};
    std::u16string description;
    std::u16string source;
    std::u16string help_file;
    u32 help_context{0};
    /// What the host's error report appends: "Type mismatch: 'CInt'".
    std::u16string detail;
    bool compile{false};
    /// 1-based position of the statement (runtime) or token (compilation);
    /// 0 until the statement runner fills it.
    u32 line{0};
    u32 column{0};
    /// The line's text (IActiveScriptError::GetSourceLineText).
    std::u16string line_text;
    /// The script block's cookie (IActiveScriptError::GetSourcePosition).
    u64 context{0};

    /// The HRESULT this error is reported as through COM (EXCEPINFO.scode).
    [[nodiscard]] HRESULT hresult() const;
    /// description + ": 'detail'" as the error report shows it.
    [[nodiscard]] std::u16string report_description() const;
};

/// The message of a runtime or compilation error number; "Unknown runtime
/// error" for numbers it has none for, "" outside 1..65535.
[[nodiscard]] std::u16string error_message(i32 number);

/// Err.Raise / a COM failure: the VBScript number an HRESULT maps to (a
/// FACILITY_CONTROL code's low word, the measured table of system
/// HRESULTs), or nullopt when it stays the HRESULT itself.
[[nodiscard]] std::optional<i32> hresult_to_number(HRESULT h);

/// Build a runtime error of @p number with its message, source and detail.
[[nodiscard]] ScriptError runtime_error(i32 number, std::u16string detail = {});
/// Build a compilation error at a position.
[[nodiscard]] ScriptError compile_error(i32 number, u32 line, u32 column);
/// A COM call failed with @p h (and @p ex when it was DISP_E_EXCEPTION).
[[nodiscard]] ScriptError com_error(HRESULT h, const ExcepInfo* ex, std::u16string detail = {});

[[noreturn]] void raise(i32 number, std::u16string detail = {});
[[noreturn]] void raise(ScriptError error);

/// "[number: 5]" / "[string: "a"]" detail for a value in an error message.
[[nodiscard]] std::u16string value_detail(const Value& v);

}  // namespace vitreo::winapi::vbscript
