#pragma once
/// @file vbs_engine.hpp
/// @brief The VBScript language engine: script blocks, named items, the
/// global script object, and the services it needs from its host
/// (CreateObject/GetObject through COM, MsgBox/InputBox, the locale).
///
/// This is the language half of vbscript.dll. The Active Scripting COM
/// surface (IActiveScript, IActiveScriptParse, ...) wraps it in
/// vbs_activescript.hpp; Windows Installer and cscript/wscript host it
/// directly in-process through the same API.
///
/// Contract: VBScript Language Reference (Microsoft Learn), activscp.h
/// (SCRIPTITEM_* and SCRIPTTEXT_* flags), and the cscript measurements in
/// tools/oracle_probe/vbscript (tests/oracle_data/vbscript).

#include "winapi/script/vbscript/vbs_convert.hpp"
#include "winapi/script/vbscript/vbs_error.hpp"
#include "winapi/script/vbscript/vbs_value.hpp"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace vitreo::winapi::vbscript {

/// SCRIPTITEM_* (activscp.h).
inline constexpr u32 SCRIPTITEM_ISVISIBLE = 0x00000002;
inline constexpr u32 SCRIPTITEM_ISSOURCE = 0x00000004;
inline constexpr u32 SCRIPTITEM_GLOBALMEMBERS = 0x00000008;
inline constexpr u32 SCRIPTITEM_ISPERSISTENT = 0x00000040;
inline constexpr u32 SCRIPTITEM_CODEONLY = 0x00000200;
inline constexpr u32 SCRIPTITEM_NOCODE = 0x00000400;

/// What the engine asks of the process it runs in.
class EngineHost {
public:
    virtual ~EngineHost() = default;
    /// CreateObject(progid[, server]): CLSIDFromProgID + CoCreateInstance(Ex)
    /// for IDispatch (IObjectSafety checks are the Active Scripting layer's).
    virtual HRESULT create_object(const std::u16string& progid, const std::u16string& server, Value& out) = 0;
    /// GetObject([path][, progid]).
    virtual HRESULT get_object(const std::u16string* path, const std::u16string* progid, Value& out) = 0;
    /// MsgBox: the button the user chose (vbOK..vbNo); a failure HRESULT
    /// when no window can be shown.
    virtual HRESULT message_box(const std::u16string& prompt, i32 buttons, const std::u16string& title,
                                i32& result) = 0;
    /// InputBox: nullopt when the user cancelled.
    virtual HRESULT input_box(const std::u16string& prompt, const std::u16string& title,
                              const std::u16string& default_text, std::optional<std::u16string>& result) = 0;
    /// The process's user default LCID (GetLocale's initial value).
    [[nodiscard]] virtual u32 user_lcid() { return user_default_lcid(); }
    /// The locale data of an LCID (SetLocale).
    [[nodiscard]] virtual LocaleInfo locale(u32 lcid) { return locale_info(lcid); }
};

/// The language engine. One per IActiveScript instance; not thread-safe
/// (Active Scripting engines are apartment threaded).
class Engine {
public:
    explicit Engine(EngineHost& host);
    ~Engine();
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    /// IActiveScript::AddNamedItem. The object is fetched through
    /// @p resolve (IActiveScriptSite::GetItemInfo) on first use.
    void add_named_item(const std::u16string& name, u32 flags, std::function<ObjectRef()> resolve);
    [[nodiscard]] bool has_named_item(const std::u16string& name) const;

    /// Compile a script block and queue it to run (ParseScriptText without
    /// SCRIPTTEXT_ISEXPRESSION). Its procedures and classes are visible at
    /// once. A compilation error is returned and nothing is queued.
    [[nodiscard]] std::optional<ScriptError> add_code(std::u16string_view code, u32 first_line, u64 context);
    /// Run every queued block in order (SCRIPTSTATE_STARTED). Stops at the
    /// first uncaught runtime error, which is returned.
    [[nodiscard]] std::optional<ScriptError> run_pending();
    /// Evaluate an expression in the global scope (SCRIPTTEXT_ISEXPRESSION).
    [[nodiscard]] std::optional<ScriptError> evaluate(std::u16string_view code, u32 first_line, u64 context,
                                                      Value& out);
    /// Compile and run a block now (SCRIPTTEXT_ISEXPRESSION unset while
    /// started, cscript's whole file).
    [[nodiscard]] std::optional<ScriptError> execute(std::u16string_view code, u32 first_line, u64 context);
    /// IActiveScriptParseProcedure: compile @p code as the body of an
    /// anonymous function whose result is returned through the object.
    [[nodiscard]] std::optional<ScriptError> parse_procedure(std::u16string_view code, std::u16string_view params,
                                                             std::u16string_view name, u32 first_line,
                                                             u64 context, ObjectRef& out);

    /// The global script object (GetScriptDispatch(NULL)): its public
    /// variables, procedures and named items by name.
    [[nodiscard]] ObjectRef global_object();
    /// Call a global procedure by name (the Windows Installer entry point).
    [[nodiscard]] std::optional<ScriptError> call(const std::u16string& name, Args& args, Value& result,
                                                  bool& found);

    /// Call a global function with no arguments the way a host calls a
    /// script's entry point through IDispatch (Windows Installer's script
    /// custom actions): NotFound when no procedure has the name, BadArgs
    /// when it takes arguments, Error with @p error when it raised. Never
    /// throws.
    enum class CallStatus : u8 { Ok, NotFound, BadArgs, Error };
    [[nodiscard]] CallStatus call_entry(const std::u16string& name, Value& result, ScriptError& error);
    /// The value as a Long (CLng rules), nullopt when it does not convert.
    /// Never throws.
    [[nodiscard]] static std::optional<i32> long_value(const Value& v);

    /// InterruptScriptThread: the running script stops at its next statement
    /// with E_ABORT-like termination (no error is reported).
    void interrupt();
    /// Release every global (Class_Terminate runs) and named item.
    void close();

    [[nodiscard]] EngineHost& host();

    struct Impl;

private:
    std::unique_ptr<Impl> m_;
};

/// The objects the engine implements (vbs_objects.cpp): TypeName and the
/// IDispatch members documented for them.
[[nodiscard]] ObjectRef make_regexp();

}  // namespace vitreo::winapi::vbscript
