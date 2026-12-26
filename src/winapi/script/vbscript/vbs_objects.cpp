// SPDX-License-Identifier: LGPL-2.1-only
/// @file vbs_objects.cpp
/// @brief HostObject, and the engine's own objects: Err, the global script
/// object, GetRef function objects.
///
/// Err.Raise argument rules are measured with cscript
/// (tools/oracle_probe/vbscript/scripts/errors.vbs, errtext_*.vbs): an
/// argument left out keeps the Err property's current value, a number of 0
/// or above 65535 is error 5, an HRESULT maps as errtext_hresult records.

#include "winapi/script/vbscript/vbs_hostobj.hpp"
#include "winapi/script/vbscript/vbs_interp.hpp"

namespace vitreo::winapi::vbscript {

// ---- HostObject --------------------------------------------------------------------

void HostObject::member(i32 dispid, std::u16string name, u16 flags, Handler h, i32 max_args) {
    members_.push_back(Member{dispid, std::move(name), flags, std::move(h), max_args});
}

HRESULT HostObject::get_dispid(std::u16string_view name, i32& dispid) {
    for (const Member& m : members_) {
        if (iequals(m.name, name)) {
            dispid = m.dispid;
            return hr::S_OK;
        }
    }
    return hr::DISP_E_UNKNOWNNAME;
}

HRESULT HostObject::invoke(i32 dispid, u16 flags, Args& args, Value* result, ExcepInfo& excep) {
    const Member* found = nullptr;
    for (const Member& m : members_) {
        if (m.dispid != dispid) continue;
        // Properties with separate get and put entries share a DISPID.
        if ((m.flags & flags) != 0) {
            found = &m;
            break;
        }
        if (found == nullptr) found = &m;
    }
    if (found == nullptr) return hr::DISP_E_MEMBERNOTFOUND;
    if ((found->flags & flags) == 0) {
        // A property read through DISPATCH_METHOD (VBScript passes
        // METHOD|PROPERTYGET) is accepted; a put of a read-only property
        // is not.
        return hr::DISP_E_MEMBERNOTFOUND;
    }
    // A put carries the new value as one more argument.
    const usize value_args = (flags & (DISPATCH_PROPERTYPUT | DISPATCH_PROPERTYPUTREF)) != 0 ? 1 : 0;
    if (found->max_args >= 0 && args.size() > static_cast<usize>(found->max_args) + value_args)
        return hr::DISP_E_BADPARAMCOUNT;
    Value local;
    Value& out = result != nullptr ? *result : local;
    try {
        return found->handler(flags, args, out);
    } catch (ScriptError& e) {
        return excep_from(e, excep);
    }
}

std::vector<std::pair<i32, std::u16string>> HostObject::members() const {
    std::vector<std::pair<i32, std::u16string>> out;
    for (const Member& m : members_) {
        bool seen = false;
        for (auto& p : out)
            if (p.first == m.dispid) seen = true;
        if (!seen) out.emplace_back(m.dispid, m.name);
    }
    return out;
}

Value argument_value(const Value& v) {
    if (!v.is_object()) return v;
    if (!v.obj) raise(err::ObjectNotSet);
    Value cur = v;
    for (int guard = 0; cur.is_object() && cur.obj && guard < 8; ++guard) {
        Args none;
        Value r;
        ExcepInfo ex;
        const HRESULT h = cur.obj->invoke(DISPID_VALUE, DISPATCH_PROPERTYGET | DISPATCH_METHOD, none, &r, ex);
        if (hr::failed(h)) {
            if (h == hr::DISP_E_EXCEPTION) raise(com_error(h, &ex));
            raise(err::NoSuchMember);
        }
        cur = std::move(r);
    }
    return cur;
}

// ---- Err ------------------------------------------------------------------------------

namespace {

constexpr u16 kGet = DISPATCH_PROPERTYGET | DISPATCH_METHOD;
constexpr u16 kPut = DISPATCH_PROPERTYPUT;

class ErrObject final : public HostObject {
public:
    explicit ErrObject(Engine::Impl& eng) : HostObject(u"Object"), eng_(eng) {
        // DISPIDs: Number is the default member (Err alone is Err.Number).
        member(DISPID_VALUE, u"Number", kGet, [this](u16, Args&, Value& r) {
            r = Value::i4(eng_.err.number);
            return hr::S_OK;
        });
        member(DISPID_VALUE, u"Number", kPut, [this](u16, Args& a, Value&) {
            eng_.err.number = to_long(argument_value(a[a.size() - 1]), eng_.locale);
            return hr::S_OK;
        });
        string_prop(1, u"Description", &ErrState::description);
        string_prop(2, u"Source", &ErrState::source);
        string_prop(3, u"HelpFile", &ErrState::help_file);
        member(4, u"HelpContext", kGet, [this](u16, Args&, Value& r) {
            r = Value::i4(eng_.err.help_context);
            return hr::S_OK;
        });
        member(4, u"HelpContext", kPut, [this](u16, Args& a, Value&) {
            eng_.err.help_context = to_long(argument_value(a[a.size() - 1]), eng_.locale);
            return hr::S_OK;
        });
        member(5, u"Raise", DISPATCH_METHOD, [this](u16, Args& a, Value&) -> HRESULT {
            raise_impl(a);
        });
        member(6, u"Clear", DISPATCH_METHOD, [this](u16, Args&, Value&) {
            eng_.err.clear();
            return hr::S_OK;
        });
    }

    // Err.Raise throws the error itself (not DISP_E_EXCEPTION), so it keeps
    // its number and position like any raised error.
    HRESULT invoke(i32 dispid, u16 flags, Args& args, Value* result, ExcepInfo& excep) override {
        if (dispid == 5) {
            if (args.size() < 1 || args.size() > 5) return hr::DISP_E_BADPARAMCOUNT;
            raise_impl(args);
        }
        return HostObject::invoke(dispid, flags, args, result, excep);
    }

private:
    void string_prop(i32 id, const char16_t* name, std::u16string ErrState::*field) {
        member(id, name, kGet, [this, field](u16, Args&, Value& r) {
            r = Value::string(eng_.err.*field);
            return hr::S_OK;
        });
        member(id, name, kPut, [this, field](u16, Args& a, Value&) {
            eng_.err.*field = to_bstr(argument_value(a[a.size() - 1]), eng_.locale);
            return hr::S_OK;
        });
    }

    [[noreturn]] void raise_impl(Args& a) {
        const LocaleInfo& loc = eng_.locale;
        if (!HostObject::present(a, 0)) raise(err::ArgNotOptional);
        const Value nv = argument_value(a[0]);
        const double d = to_r8(nv, loc);
        if (!(d >= -2147483648.0 && d <= 4294967295.0)) raise(err::Overflow);
        i64 n = static_cast<i64>(round_even(d));
        if (n > 0x7FFFFFFF) n -= 0x100000000LL;  // &H8xxxxxxx written as a positive Double
        i32 number = static_cast<i32>(n);
        if (number == 0 || number > 65535) raise(err::InvalidCall);
        bool vb_range = number > 0;
        if (number < 0) {
            if (auto m = hresult_to_number(number)) {
                number = *m;
                vb_range = number >= 0 && number <= 65535;
            }
        }
        ErrState& st = eng_.err;
        ScriptError e;
        e.number = number;
        if (HostObject::present(a, 1)) e.source = to_bstr(argument_value(a[1]), loc);
        else if (!st.source.empty()) e.source = st.source;
        else if (vb_range) e.source = std::u16string(kRuntimeSource);
        if (HostObject::present(a, 2)) e.description = to_bstr(argument_value(a[2]), loc);
        else if (!st.description.empty()) e.description = st.description;
        else if (vb_range) e.description = error_message(number);
        if (HostObject::present(a, 3)) e.help_file = to_bstr(argument_value(a[3]), loc);
        else e.help_file = st.help_file;
        if (HostObject::present(a, 4)) e.help_context = static_cast<u32>(to_long(argument_value(a[4]), loc));
        else e.help_context = static_cast<u32>(st.help_context);
        throw e;
    }

    Engine::Impl& eng_;
};

/// GetScriptDispatch / Me at script level ("VBScriptTypeInfo").
class GlobalObject final : public Object {
public:
    explicit GlobalObject(Engine::Impl& eng) : eng_(eng) {}

    HRESULT get_dispid(std::u16string_view name, i32& dispid) override {
        const std::u16string key = fold(name);
        const bool known = eng_.globals.vars.count(key) != 0 || eng_.procs.count(key) != 0 ||
                           eng_.find_item(key) != nullptr;
        if (!known) return hr::DISP_E_UNKNOWNNAME;
        for (usize i = 0; i < names_.size(); ++i) {
            if (names_[i] == key) {
                dispid = static_cast<i32>(i + 1);
                return hr::S_OK;
            }
        }
        names_.push_back(key);
        dispid = static_cast<i32>(names_.size());
        return hr::S_OK;
    }

    HRESULT invoke(i32 dispid, u16 flags, Args& args, Value* result, ExcepInfo& excep) override {
        (void)excep;
        if (dispid < 1 || static_cast<usize>(dispid) > names_.size()) return hr::DISP_E_MEMBERNOTFOUND;
        const std::u16string& key = names_[static_cast<usize>(dispid) - 1];
        if (auto it = eng_.globals.vars.find(key); it != eng_.globals.vars.end()) {
            Value* v = it->second.v;
            if ((flags & (DISPATCH_PROPERTYPUT | DISPATCH_PROPERTYPUTREF)) != 0) {
                if (it->second.is_const) return hr::control(err::IllegalAssignment);
                if (args.size() < 1) return hr::DISP_E_BADPARAMCOUNT;
                Value nv = *args.values.back();
                nv.literal = false;
                *v = std::move(nv);
                return hr::S_OK;
            }
            if (args.size() == 0) {
                if (result) *result = *v;
                return hr::S_OK;
            }
            if (v->is_array()) {
                if (result) *result = *eng_.array_slot(v->arr, args);
                return hr::S_OK;
            }
            if (v->is_object() && v->obj) return v->obj->invoke(DISPID_VALUE, flags, args, result, excep);
            return hr::DISP_E_TYPEMISMATCH;
        }
        if (auto it = eng_.procs.find(key); it != eng_.procs.end()) {
            auto proc = it->second;
            if (args.size() != proc->params.size()) return hr::DISP_E_BADPARAMCOUNT;
            Value r = eng_.call_proc(*proc, nullptr, args);
            if (result) *result = std::move(r);
            return hr::S_OK;
        }
        if (NamedItem* item = eng_.find_item(key)) {
            if (result) *result = Value::object(item->get());
            return hr::S_OK;
        }
        return hr::DISP_E_MEMBERNOTFOUND;
    }

    [[nodiscard]] std::u16string type_name() override { return u"VBScriptTypeInfo"; }

private:
    Engine::Impl& eng_;
    std::vector<std::u16string> names_;
};

/// GetRef(name): calling the object (its default member) calls the
/// procedure.
class ProcRef final : public Object {
public:
    ProcRef(Engine::Impl& eng, std::shared_ptr<Proc> proc) : eng_(eng), proc_(std::move(proc)) {}
    HRESULT get_dispid(std::u16string_view, i32&) override { return hr::DISP_E_UNKNOWNNAME; }
    HRESULT invoke(i32 dispid, u16 flags, Args& args, Value* result, ExcepInfo&) override {
        if (dispid != DISPID_VALUE || (flags & (DISPATCH_METHOD | DISPATCH_PROPERTYGET)) == 0)
            return hr::DISP_E_MEMBERNOTFOUND;
        if (args.size() != proc_->params.size()) return hr::DISP_E_BADPARAMCOUNT;
        Value r = eng_.call_proc(*proc_, nullptr, args);
        if (result) *result = std::move(r);
        return hr::S_OK;
    }

private:
    Engine::Impl& eng_;
    std::shared_ptr<Proc> proc_;
};

}  // namespace

ObjectRef make_err_object(Engine::Impl& eng) { return std::make_shared<ErrObject>(eng); }
ObjectRef make_global_object(Engine::Impl& eng) { return std::make_shared<GlobalObject>(eng); }
ObjectRef make_proc_ref(Engine::Impl& eng, std::shared_ptr<Proc> proc) {
    return std::make_shared<ProcRef>(eng, std::move(proc));
}

}  // namespace vitreo::winapi::vbscript
