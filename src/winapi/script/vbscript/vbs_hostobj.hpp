#pragma once
/// @file vbs_hostobj.hpp
/// @brief A table-driven IDispatch for objects implemented on the host
/// (VBScript's own Err/RegExp/Match objects, the Windows Installer
/// automation objects, scrrun's Dictionary and FileSystemObject).
///
/// Each member has the DISPID its type library gives it and a handler for
/// the DISPATCH_* flags it supports. A handler reports a failure by
/// throwing ScriptError (Invoke then answers DISP_E_EXCEPTION with that
/// EXCEPINFO) or by returning a failure HRESULT.

#include "winapi/script/vbscript/vbs_error.hpp"
#include "winapi/script/vbscript/vbs_value.hpp"

#include <functional>
#include <string>
#include <vector>

namespace vitreo::winapi::vbscript {

class HostObject : public Object {
public:
    using Handler = std::function<HRESULT(u16 flags, Args& args, Value& result)>;

    explicit HostObject(std::u16string type_name) : type_name_(std::move(type_name)) {}

    /// Add a member. @p flags is the set of DISPATCH_* kinds it accepts
    /// (DISPATCH_METHOD alone for a method; GET and/or PUT/PUTREF for a
    /// property).
    /// @p max_args: how many arguments the member takes (-1: any); an
    /// Invoke with more is DISP_E_BADPARAMCOUNT, as DispInvoke answers.
    void member(i32 dispid, std::u16string name, u16 flags, Handler h, i32 max_args = -1);

    HRESULT get_dispid(std::u16string_view name, i32& dispid) override;
    HRESULT invoke(i32 dispid, u16 flags, Args& args, Value* result, ExcepInfo& excep) override;
    [[nodiscard]] std::u16string type_name() override { return type_name_; }

    /// The member names in DISPID order (IDispatchEx::GetNextDispID).
    [[nodiscard]] std::vector<std::pair<i32, std::u16string>> members() const;

    /// Argument helpers for handlers: an omitted argument is VT_ERROR
    /// DISP_E_PARAMNOTFOUND or absent.
    [[nodiscard]] static bool present(const Args& a, usize i) { return i < a.size() && !a[i].is_missing(); }

private:
    struct Member {
        i32 dispid;
        std::u16string name;
        u16 flags;
        Handler handler;
        i32 max_args;
    };
    std::u16string type_name_;
    std::vector<Member> members_;
};

/// The default value of an argument that may be an object (its DISPID_VALUE
/// property), for host objects that take values.
[[nodiscard]] Value argument_value(const Value& v);

}  // namespace vitreo::winapi::vbscript
