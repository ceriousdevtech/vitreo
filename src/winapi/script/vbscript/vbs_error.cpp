// SPDX-License-Identifier: LGPL-2.1-only
/// @file vbs_error.cpp
/// @brief VBScript error messages and HRESULT mapping (vbs_error.hpp).

#include "winapi/script/vbscript/vbs_error.hpp"
#include "winapi/script/vbscript/vbs_convert.hpp"

namespace vitreo::winapi::vbscript {

namespace {

struct ErrorText {
    i32 number;
    const char16_t* text;
};
struct HresultMap {
    u32 hresult;
    i32 number;
};
#include "winapi/script/vbscript/vbs_error_table.inc"

}  // namespace

std::u16string error_message(i32 number) {
    if (number <= 0 || number > 65535) return number == 0 ? u"Unknown runtime error" : u"";
    for (const ErrorText& e : kErrorTexts)
        if (e.number == number) return e.text;
    return u"Unknown runtime error";
}

std::optional<i32> hresult_to_number(HRESULT h) {
    const u32 u = static_cast<u32>(h);
    if ((u & 0xFFFF0000u) == 0x800A0000u) return static_cast<i32>(u & 0xFFFFu);
    for (const HresultMap& m : kHresultMap)
        if (m.hresult == u) return m.number;
    return std::nullopt;
}

HRESULT ScriptError::hresult() const {
    if (number > 0 && number <= 65535) return hr::control(static_cast<u32>(number));
    return number;
}

std::u16string ScriptError::report_description() const {
    if (detail.empty()) return description;
    return description + u": '" + detail + u"'";
}

ScriptError runtime_error(i32 number, std::u16string detail) {
    ScriptError e;
    e.number = number;
    e.description = error_message(number);
    e.source = std::u16string(kRuntimeSource);
    e.detail = std::move(detail);
    return e;
}

ScriptError compile_error(i32 number, u32 line, u32 column) {
    ScriptError e;
    e.number = number;
    e.description = error_message(number);
    e.source = std::u16string(kCompileSource);
    e.compile = true;
    e.line = line;
    e.column = column;
    return e;
}

ScriptError com_error(HRESULT h, const ExcepInfo* ex, std::u16string detail) {
    ScriptError e;
    if (h == hr::DISP_E_EXCEPTION && ex != nullptr) {
        // The object described its own failure (EXCEPINFO): wCode is a
        // VBScript-style number when non-zero, else scode.
        HRESULT code = ex->scode;
        if (ex->code != 0) code = hr::control(ex->code);
        if (auto n = hresult_to_number(code)) e.number = *n;
        else e.number = code;
        e.description = ex->description;
        e.source = ex->source;
        e.help_file = ex->help_file;
        e.help_context = ex->help_context;
        if (e.description.empty() && e.number > 0 && e.number <= 65535) e.description = error_message(e.number);
        if (e.source.empty() && e.number > 0 && e.number <= 65535) e.source = std::u16string(kRuntimeSource);
        return e;
    }
    if (auto n = hresult_to_number(h)) {
        e = runtime_error(*n, std::move(detail));
        return e;
    }
    e.number = h;
    e.detail = std::move(detail);
    return e;
}

void raise(i32 number, std::u16string detail) { throw runtime_error(number, std::move(detail)); }
void raise(ScriptError error) { throw std::move(error); }

std::u16string value_detail(const Value& v) {
    switch (v.type) {
    case vt::BStr: return u"[string: \"" + v.str + u"\"]";
    case vt::Empty: return u"[empty]";
    case vt::Null: return u"[null]";
    case vt::Bool: return v.i != 0 ? u"[boolean: True]" : u"[boolean: False]";
    case vt::Date: return u"[date: " + default_string(v, LocaleInfo::en_us()) + u"]";
    default: break;
    }
    if (v.is_numeric_type()) return u"[number: " + default_string(v, LocaleInfo::en_us()) + u"]";
    return {};
}

}  // namespace vitreo::winapi::vbscript
