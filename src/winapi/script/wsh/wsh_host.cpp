// SPDX-License-Identifier: LGPL-2.1-only
/// @file wsh_host.cpp
/// @brief cscript / wscript over the VBScript engine (wsh_host.hpp).

#include "winapi/script/wsh/wsh_host.hpp"
#include "winapi/script/vbscript/vbs_hostobj.hpp"
#include "winapi/system/ntdll/nls/codepage_convert.hpp"

#include <algorithm>

namespace vitreo::winapi::wsh {

using namespace vitreo::winapi::vbscript;

namespace {

constexpr u16 kGet = DISPATCH_PROPERTYGET | DISPATCH_METHOD;
constexpr const char16_t* kName = u"Windows Script Host";
constexpr const char16_t* kVersion = u"5.812";

[[nodiscard]] bool istarts(std::u16string_view s, std::u16string_view p) {
    return s.size() >= p.size() && iequals(s.substr(0, p.size()), p);
}

/// WScript.Echo's argument text (VariantChangeType to VT_BSTR, with
/// Boolean as -1/0 and Null as "null").
std::u16string echo_text(const Value& v0) {
    Value v = v0.is_object() ? argument_value(v0) : v0;
    if (v.is_null()) return u"null";
    if (v.type == vt::Bool) return v.i != 0 ? u"-1" : u"0";
    if (v.is_array()) raise(err::TypeMismatch);
    return default_string(v, LocaleInfo::en_us());
}

ObjectRef make_args_collection(std::vector<std::u16string> all) {
    auto unnamed = std::make_shared<std::vector<std::u16string>>();
    auto named = std::make_shared<std::vector<std::pair<std::u16string, std::u16string>>>();
    for (const std::u16string& a : all) {
        if (a.size() >= 2 && a[0] == u'/' && a[1] != u'/') {
            // /name, /name:value, /name+ /name-
            std::u16string body = a.substr(1);
            std::u16string value;
            const usize colon = body.find(u':');
            if (colon != std::u16string::npos) {
                value = body.substr(colon + 1);
                body = body.substr(0, colon);
            }
            named->emplace_back(body, value);
        } else {
            unnamed->push_back(a);
        }
    }
    auto list = std::make_shared<std::vector<std::u16string>>(std::move(all));
    auto index = [](const std::vector<std::u16string>& l, Args& a, Value& r) {
        if (a.size() != 1) return hr::DISP_E_BADPARAMCOUNT;
        const i32 i = to_long(argument_value(a[0]), LocaleInfo::en_us());
        if (i < 0 || static_cast<usize>(i) >= l.size()) raise(err::Subscript);
        r = Value::string(l[static_cast<usize>(i)]);
        return hr::S_OK;
    };
    auto enumerate = [](const std::vector<std::u16string>& l, Value& r) {
        class E final : public Enumerator {
        public:
            explicit E(std::vector<std::u16string> v) : v_(std::move(v)) {}
            HRESULT next(Value& out) override {
                if (i_ >= v_.size()) return hr::S_FALSE;
                out = Value::string(v_[i_++]);
                return hr::S_OK;
            }

        private:
            std::vector<std::u16string> v_;
            usize i_{0};
        };
        r.type = vt::Unknown;
        r.obj = std::make_shared<E>(l);
        return hr::S_OK;
    };
    auto un = std::make_shared<HostObject>(u"Object");
    un->member(DISPID_VALUE, u"Item", kGet, [unnamed, index](u16, Args& a, Value& r) { return index(*unnamed, a, r); });
    un->member(1, u"Count", kGet, [unnamed](u16, Args&, Value& r) { r = Value::i4(static_cast<i32>(unnamed->size())); return hr::S_OK; });
    un->member(2, u"Length", kGet, [unnamed](u16, Args&, Value& r) { r = Value::i4(static_cast<i32>(unnamed->size())); return hr::S_OK; });
    un->member(DISPID_NEWENUM, u"_NewEnum", kGet, [unnamed, enumerate](u16, Args&, Value& r) { return enumerate(*unnamed, r); });
    auto nm = std::make_shared<HostObject>(u"Object");
    nm->member(DISPID_VALUE, u"Item", kGet, [named](u16, Args& a, Value& r) {
        if (a.size() != 1) return hr::DISP_E_BADPARAMCOUNT;
        const std::u16string key = to_bstr(argument_value(a[0]), LocaleInfo::en_us());
        for (auto& [k, v] : *named)
            if (iequals(k, key)) {
                r = Value::string(v);
                return hr::S_OK;
            }
        r = Value::empty();
        return hr::S_OK;
    });
    nm->member(1, u"Count", kGet, [named](u16, Args&, Value& r) { r = Value::i4(static_cast<i32>(named->size())); return hr::S_OK; });
    nm->member(2, u"Length", kGet, [named](u16, Args&, Value& r) { r = Value::i4(static_cast<i32>(named->size())); return hr::S_OK; });
    nm->member(3, u"Exists", DISPATCH_METHOD, [named](u16, Args& a, Value& r) {
        if (a.size() != 1) return hr::DISP_E_BADPARAMCOUNT;
        const std::u16string key = to_bstr(argument_value(a[0]), LocaleInfo::en_us());
        bool found = false;
        for (auto& [k, v] : *named) found = found || iequals(k, key);
        r = Value::boolean(found);
        return hr::S_OK;
    });
    nm->member(DISPID_NEWENUM, u"_NewEnum", kGet, [named, enumerate](u16, Args&, Value& r) {
        std::vector<std::u16string> keys;
        for (auto& p : *named) keys.push_back(p.first);
        return enumerate(keys, r);
    });
    auto o = std::make_shared<HostObject>(u"Object");
    o->member(DISPID_VALUE, u"Item", kGet, [list, index](u16, Args& a, Value& r) { return index(*list, a, r); });
    o->member(1, u"Count", kGet, [list](u16, Args&, Value& r) { r = Value::i4(static_cast<i32>(list->size())); return hr::S_OK; });
    o->member(2, u"Length", kGet, [list](u16, Args&, Value& r) { r = Value::i4(static_cast<i32>(list->size())); return hr::S_OK; });
    o->member(3, u"Named", kGet, [nm](u16, Args&, Value& r) { r = Value::object(nm); return hr::S_OK; });
    o->member(4, u"Unnamed", kGet, [un](u16, Args&, Value& r) { r = Value::object(un); return hr::S_OK; });
    o->member(5, u"ShowUsage", DISPATCH_METHOD, [](u16, Args&, Value&) { return hr::S_OK; });
    o->member(DISPID_NEWENUM, u"_NewEnum", kGet, [list, enumerate](u16, Args&, Value& r) { return enumerate(*list, r); });
    return o;
}

struct Session {
    WshHost& host;
    bool windowed;
    std::u16string script_path;
    Engine* engine{nullptr};
    bool quit{false};
    u32 exit_code{0};
    std::u16string pending_line;  ///< StdIn: the rest of a partly read line
    bool have_pending{false};

    void out(std::u16string_view s) {
        if (windowed) host.message_window(std::u16string(s), kName);
        else host.write_stdout(s);
    }
};

ObjectRef make_text_stream(Session& s, int which) {
    // which: 0 StdIn, 1 StdOut, 2 StdErr (TextStream members, scrrun).
    auto o = std::make_shared<HostObject>(u"TextStream");
    auto write = [&s, which](std::u16string_view text) {
        if (which == 1) s.host.write_stdout(text);
        else s.host.write_stderr(text);
    };
    auto text_arg = [](Args& a, usize i) { return to_bstr(argument_value(a[i]), LocaleInfo::en_us()); };
    if (which != 0) {
        o->member(10001, u"Write", DISPATCH_METHOD, [write, text_arg](u16, Args& a, Value&) {
            if (a.size() != 1) return hr::DISP_E_BADPARAMCOUNT;
            write(text_arg(a, 0));
            return hr::S_OK;
        });
        o->member(10002, u"WriteLine", DISPATCH_METHOD, [write, text_arg](u16, Args& a, Value&) {
            if (a.size() > 1) return hr::DISP_E_BADPARAMCOUNT;
            write((a.size() == 1 ? text_arg(a, 0) : std::u16string()) + u"\r\n");
            return hr::S_OK;
        });
        o->member(10003, u"WriteBlankLines", DISPATCH_METHOD, [write](u16, Args& a, Value&) {
            if (a.size() != 1) return hr::DISP_E_BADPARAMCOUNT;
            const i32 n = to_long(argument_value(a[0]), LocaleInfo::en_us());
            std::u16string t;
            for (i32 k = 0; k < n; ++k) t += u"\r\n";
            write(t);
            return hr::S_OK;
        });
    } else {
        auto line = [&s]() -> std::optional<std::u16string> {
            if (s.have_pending) {
                s.have_pending = false;
                return s.pending_line;
            }
            return s.host.read_stdin_line();
        };
        o->member(10004, u"ReadLine", DISPATCH_METHOD | DISPATCH_PROPERTYGET, [line](u16, Args&, Value& r) {
            auto l = line();
            if (!l) raise(err::InputPastEnd);
            r = Value::string(*l);
            return hr::S_OK;
        });
        o->member(10005, u"ReadAll", DISPATCH_METHOD | DISPATCH_PROPERTYGET, [line](u16, Args&, Value& r) {
            std::u16string all;
            bool first = true;
            while (auto l = line()) {
                if (!first) all += u"\r\n";
                all += *l;
                first = false;
            }
            r = Value::string(all);
            return hr::S_OK;
        });
        o->member(10006, u"Read", DISPATCH_METHOD, [&s, line](u16, Args& a, Value& r) {
            if (a.size() != 1) return hr::DISP_E_BADPARAMCOUNT;
            const i32 n = to_long(argument_value(a[0]), LocaleInfo::en_us());
            std::u16string got;
            while (static_cast<i32>(got.size()) < n) {
                auto l = line();
                if (!l) break;
                std::u16string full = *l + u"\r\n";
                const usize need = static_cast<usize>(n) - got.size();
                got += full.substr(0, need);
                if (need < full.size()) {
                    std::u16string rest = full.substr(need);
                    if (rest.size() >= 2) rest.resize(rest.size() - 2);
                    s.pending_line = rest;
                    s.have_pending = true;
                }
            }
            r = Value::string(got);
            return hr::S_OK;
        });
        o->member(10007, u"SkipLine", DISPATCH_METHOD, [line](u16, Args&, Value&) {
            (void)line();
            return hr::S_OK;
        });
        o->member(10008, u"AtEndOfStream", kGet, [&s](u16, Args&, Value& r) {
            r = Value::boolean(!s.have_pending && s.host.stdin_at_end());
            return hr::S_OK;
        });
    }
    o->member(10009, u"Close", DISPATCH_METHOD, [](u16, Args&, Value&) { return hr::S_OK; });
    return o;
}

ObjectRef make_wscript(Session& s, const std::vector<std::u16string>& script_args) {
    auto o = std::make_shared<HostObject>(u"Object");
    auto str = [](const std::u16string& v) {
        return [v](u16, Args&, Value& r) {
            r = Value::string(v);
            return hr::S_OK;
        };
    };
    const std::u16string exe = s.host.executable_path();
    const usize slash = exe.find_last_of(u"\\/");
    std::u16string script_name = s.script_path;
    if (const usize p = script_name.find_last_of(u"\\/"); p != std::u16string::npos) script_name = script_name.substr(p + 1);
    o->member(DISPID_VALUE, u"Name", kGet, str(kName));
    o->member(1, u"Echo", DISPATCH_METHOD, [&s](u16, Args& a, Value&) {
        std::u16string line;
        for (usize i = 0; i < a.size(); ++i) {
            if (i != 0) line += u" ";
            if (!a[i].is_missing()) line += echo_text(a[i]);
        }
        // cscript writes the text as a C string (measured: it stops at
        // the first NUL) and a lone LF as CR LF (constants.vbs).
        if (const usize nul = line.find(u'\0'); nul != std::u16string::npos) line.resize(nul);
        std::u16string text;
        for (usize k = 0; k < line.size(); ++k) {
            if (line[k] == u'\n' && (k == 0 || line[k - 1] != u'\r')) text += u"\r\n";
            else text.push_back(line[k]);
        }
        if (s.windowed) s.host.message_window(text, kName);
        else s.host.write_stdout(text + u"\r\n");
        return hr::S_OK;
    });
    o->member(2, u"Quit", DISPATCH_METHOD, [&s](u16, Args& a, Value&) {
        s.exit_code = a.size() > 0 && !a[0].is_missing() ? static_cast<u32>(to_long(argument_value(a[0]), LocaleInfo::en_us())) : 0;
        s.quit = true;
        if (s.engine) s.engine->interrupt();
        return hr::S_OK;
    });
    o->member(3, u"FullName", kGet, str(exe));
    o->member(4, u"Path", kGet, str(slash == std::u16string::npos ? std::u16string() : exe.substr(0, slash)));
    o->member(5, u"Version", kGet, str(kVersion));
    o->member(6, u"BuildVersion", kGet, [](u16, Args&, Value& r) { r = Value::i4(0); return hr::S_OK; });
    o->member(7, u"ScriptName", kGet, str(script_name));
    o->member(8, u"ScriptFullName", kGet, str(s.script_path));
    o->member(9, u"Interactive", kGet, [](u16, Args&, Value& r) { r = Value::boolean(true); return hr::S_OK; });
    o->member(10, u"Interactive", DISPATCH_PROPERTYPUT, [](u16, Args&, Value&) { return hr::S_OK; });
    auto args_obj = make_args_collection(script_args);
    o->member(11, u"Arguments", kGet, [args_obj](u16, Args&, Value& r) { r = Value::object(args_obj); return hr::S_OK; });
    o->member(12, u"Sleep", DISPATCH_METHOD, [&s](u16, Args& a, Value&) {
        if (a.size() != 1) return hr::DISP_E_BADPARAMCOUNT;
        const i32 ms = to_long(argument_value(a[0]), LocaleInfo::en_us());
        if (ms > 0) s.host.sleep(static_cast<u32>(ms));
        return hr::S_OK;
    });
    auto in = make_text_stream(s, 0), outs = make_text_stream(s, 1), errs = make_text_stream(s, 2);
    auto stream = [&s](ObjectRef st) {
        return [&s, st](u16, Args&, Value& r) {
            // wscript has no console: "The handle is invalid".
            if (s.windowed) return static_cast<HRESULT>(0x80070006u);
            r = Value::object(st);
            return hr::S_OK;
        };
    };
    o->member(13, u"StdIn", kGet, stream(in));
    o->member(14, u"StdOut", kGet, stream(outs));
    o->member(15, u"StdErr", kGet, stream(errs));
    o->member(16, u"CreateObject", DISPATCH_METHOD, [&s](u16, Args& a, Value& r) {
        if (a.size() < 1 || a.size() > 2) return hr::DISP_E_BADPARAMCOUNT;
        const std::u16string progid = to_bstr(argument_value(a[0]), LocaleInfo::en_us());
        if (a.size() == 2 && !a[1].is_missing()) {
            // Event sinks (the prefix argument) need IConnectionPoint wiring.
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED wscript!CreateObject: event prefix argument\n");
            return hr::E_NOTIMPL;
        }
        return s.host.engine_host().create_object(progid, u"", r);
    });
    o->member(17, u"GetObject", DISPATCH_METHOD, [&s](u16, Args& a, Value& r) {
        if (a.size() < 1 || a.size() > 3) return hr::DISP_E_BADPARAMCOUNT;
        const std::u16string path = to_bstr(argument_value(a[0]), LocaleInfo::en_us());
        std::u16string cls;
        const bool has_cls = a.size() >= 2 && !a[1].is_missing();
        if (has_cls) cls = to_bstr(argument_value(a[1]), LocaleInfo::en_us());
        return s.host.engine_host().get_object(&path, has_cls ? &cls : nullptr, r);
    });
    o->member(18, u"Timeout", kGet, [](u16, Args&, Value& r) { r = Value::i4(0); return hr::S_OK; });
    o->member(18, u"Timeout", DISPATCH_PROPERTYPUT, [](u16, Args&, Value&) { return hr::S_OK; });
    return o;
}

std::u16string error_report(Session& s, const ScriptError& e) {
    std::u16string source = e.source.empty() ? u"(null)" : e.source;
    std::u16string desc = e.report_description();
    if (e.description.empty()) {
        desc = s.host.system_message(e.hresult());
        // FormatMessage ends the text with CRLF; cscript shows it as a space.
        while (!desc.empty() && (desc.back() == u'\n' || desc.back() == u'\r')) desc.pop_back();
        if (!desc.empty()) desc += u" ";
    }
    return s.script_path + u"(" + to_u16(std::to_string(e.line)) + u", " + to_u16(std::to_string(e.column)) + u") " +
           source + u": " + desc;
}

}  // namespace

std::u16string decode_script(const std::vector<u8>& bytes) {
    if (bytes.size() >= 2 && bytes[0] == 0xFF && bytes[1] == 0xFE) {
        std::u16string out;
        for (usize i = 2; i + 1 < bytes.size(); i += 2) out.push_back(static_cast<char16_t>(bytes[i] | (bytes[i + 1] << 8)));
        return out;
    }
    std::u16string out(bytes.size() + 1, u'\0');
    auto r = codepage::multi_byte_to_wide(codepage::ansi_code_page(), 0, bytes.data(), bytes.size(),
                                          reinterpret_cast<u16*>(out.data()), out.size());
    out.resize(r.count);
    return out;
}

u32 run_script_host(WshHost& host, const std::vector<std::u16string>& args, bool windowed) {
    bool logo = true;
    std::optional<std::u16string> engine_name;
    std::u16string script;
    std::vector<std::u16string> script_args;
    for (const std::u16string& a : args) {
        if (script.empty() && istarts(a, u"//")) {
            const std::u16string opt = a.substr(2);
            if (iequals(opt, u"nologo")) logo = false;
            else if (iequals(opt, u"logo")) logo = true;
            else if (istarts(opt, u"e:")) engine_name = opt.substr(2);
            // //B //I //D //X //S //T:nn //U //Job: //H: are accepted.
            continue;
        }
        if (script.empty()) script = a;
        else script_args.push_back(a);
    }
    Session s{host, windowed, {}, nullptr};
    if (!windowed && logo) {
        // The banner's first line; Microsoft's copyright line is not
        // reproduced (as cmd.exe's banner).
        host.write_stdout(u"Windows Script Host Version 5.812\r\nVitreo script host (not Microsoft Windows Script Host).\r\n\r\n");
    }
    if (script.empty()) {
        // cscript with no script prints its usage (wscript shows a dialog).
        s.out(u"Usage: CScript scriptname.extension [option...] [arguments...]\r\n");
        return 0;
    }
    s.script_path = host.full_path(script);
    const bool is_js = engine_name ? !(iequals(*engine_name, u"VBScript") || iequals(*engine_name, u"VBS"))
                                   : !(s.script_path.size() >= 4 &&
                                       (iequals(s.script_path.substr(s.script_path.size() - 4), u".vbs") ||
                                        iequals(s.script_path.substr(s.script_path.size() - 4), u".vbe")));
    auto bytes = host.read_file(s.script_path);
    if (!bytes) {
        const std::u16string msg = u"Input Error: Can not find script file \"" + s.script_path + u"\".\r\n";
        if (windowed) host.message_window(msg, kName);
        else host.write_stderr(msg);
        return 1;
    }
    if (is_js) {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED wscript: script engine for %s (only VBScript exists)\n",
                     to_utf8(s.script_path).c_str());
        const std::u16string msg = u"Input Error: There is no script engine for file extension \"" +
                                   s.script_path.substr(std::min(s.script_path.size(), s.script_path.find_last_of(u'.'))) +
                                   u"\".\r\n";
        if (windowed) host.message_window(msg, kName);
        else host.write_stderr(msg);
        return 1;
    }
    Engine engine(host.engine_host());
    s.engine = &engine;
    ObjectRef wscript = make_wscript(s, script_args);
    engine.add_named_item(u"WScript", SCRIPTITEM_ISVISIBLE, [wscript] { return wscript; });
    engine.add_named_item(u"WSH", SCRIPTITEM_ISVISIBLE, [wscript] { return wscript; });
    const std::u16string code = decode_script(*bytes);
    std::optional<ScriptError> err = engine.execute(code, 1, 0);
    u32 rc = s.quit ? s.exit_code : 0;
    if (err && !s.quit) {
        const std::u16string report = error_report(s, *err);
        if (windowed) host.message_window(report, kName);
        else host.write_stderr(report + u"\r\n\r\n");
        rc = err->compile ? 1 : 0;
    }
    engine.close();
    return rc;
}

}  // namespace vitreo::winapi::wsh
