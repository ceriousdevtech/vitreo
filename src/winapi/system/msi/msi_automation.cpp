// SPDX-License-Identifier: LGPL-2.1-only
/// @file msi_automation.cpp
/// @brief msi.dll's automation objects over the MSIHANDLE API
/// (msi_automation.hpp).
///
/// Calls go through the same export handlers a DLL custom action reaches
/// (msi_handlers, remote handles relayed by msi_remote.cpp), with their
/// arguments staged in scratch guest memory of this process and an x64 call
/// frame, as RelayExecutor does. Built with -fexceptions: handlers report
/// failures as vbscript::ScriptError, which HostObject turns into
/// DISP_E_EXCEPTION.

#include "winapi/system/msi/msi_automation.hpp"
#include "winapi/system/msi/msi.hpp"
#include "winapi/system/msi/msi_customaction.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/script/vbscript/vbs_convert.hpp"
#include "winapi/script/vbscript/vbs_hostobj.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"

#include <cstring>
#include <unordered_map>

namespace vitreo::winapi::inline msi {

using vbscript::Args;
using vbscript::HRESULT;
using vbscript::HostObject;
using vbscript::ObjectRef;
using vbscript::ScriptError;
using vbscript::Value;
namespace hr = vbscript::hr;
namespace vt = vbscript::vt;

namespace {

constexpr u32 kErrorSuccess = 0, kErrorMoreData = 234, kErrorNoMoreItems = 259, kErrorFunctionNotCalled = 1626,
              kErrorInstallUserExit = 1602, kErrorInstallFailure = 1603, kErrorInstallSuspend = 1604,
              kErrorDiskFull = 112, kErrorCallNotImplemented = 120;

struct MemberRow {
    const char* iface;
    i32 dispid;
    int kind;
    const char16_t* name;
    int params;
    int required;  ///< arguments that are neither [optional] nor [retval]
    const char16_t* param_names;
};
const MemberRow kMembers[] = {
#include "winapi/system/msi/msi_automation_members.inc"
};

[[nodiscard]] std::u16string w16(std::string_view s) { return vbscript::to_u16(s); }

/// "Msi API Error" with "<Member>,<Parameter names>" (measured).
[[noreturn]] void api_fail(const MemberRow& row) {
    ScriptError e;
    e.number = hr::E_FAIL;
    e.source = u"Msi API Error";
    e.description = row.name;
    // The typelib names a put's indexes only, never its value parameter,
    // so a put reads "Property,Name" like the get.
    const std::u16string params = row.param_names;
    if (!params.empty()) e.description += u"," + params;
    throw e;
}

}  // namespace

// ---- API caller ---------------------------------------------------------------------

class AutomationApi {
public:
    AutomationApi(MsiManager& mgr, CustomActionProcess& host)
        : mgr_(mgr), host_(host), handlers_(std::make_shared<HandlerMap>(msi_handlers(mgr))) {
        base_ = host_.alloc_scratch(kArena);
    }
    ~AutomationApi() {
        if (base_ != 0) host_.free_scratch(base_);
    }
    AutomationApi(const AutomationApi&) = delete;
    AutomationApi& operator=(const AutomationApi&) = delete;

    MsiManager& manager() { return mgr_; }

    /// Arguments staged by one top-level call; released in stack order.
    class Scope {
    public:
        explicit Scope(AutomationApi& a) : a_(a), saved_(a.used_) {}
        ~Scope() { a_.used_ = saved_; }
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;

    private:
        AutomationApi& a_;
        u32 saved_;
    };

    GuestAddr take(u32 bytes) {
        const u32 size = (bytes + 15u) & ~15u;
        if (base_ == 0 || used_ + size > kArena) raise_oom();
        const GuestAddr at = base_ + used_;
        used_ += size;
        return at;
    }
    GuestAddr wstr(std::u16string_view s) {
        const GuestAddr at = take(static_cast<u32>((s.size() + 1) * 2));
        for (usize i = 0; i <= s.size(); ++i)
            (void)mem().write_u16(at + static_cast<GuestAddr>(i * 2), i < s.size() ? static_cast<u16>(s[i]) : 0);
        return at;
    }
    GuestAddr dword(u32 v = 0) {
        const GuestAddr at = take(8);
        (void)mem().write_u32(at, v);
        return at;
    }
    u32 rd(GuestAddr at) { return mem().read_u32(at).value_or(0); }
    u8 rd8(GuestAddr at) { return mem().read_u8(at).value_or(0); }
    u64 rd64(GuestAddr at) { return mem().read_u64(at).value_or(0); }
    void wr64(GuestAddr at, u64 v) { (void)mem().write_u64(at, v); }
    std::u16string read_wstr(GuestAddr at, u32 max) {
        std::u16string s;
        for (u32 i = 0; i < max; ++i) {
            const u16 c = mem().read_u16(at + i * 2).value_or(0);
            if (c == 0) break;
            s.push_back(static_cast<char16_t>(c));
        }
        return s;
    }

    [[nodiscard]] bool has(const std::string& name) const { return handlers_->count(name) != 0; }

    /// Run export @p name's handler with @p args (x64 ABI frame).
    u64 call(const std::string& name, const std::vector<u64>& args) {
        auto it = handlers_->find(name);
        if (it == handlers_->end()) {
            log_unimplemented(name, "automation call of an export without a handler");
            return kErrorCallNotImplemented;
        }
        Scope scope(*this);
        const GuestAddr stack = take(0x200 + static_cast<u32>(args.size()) * 8);
        cpu::CpuState cpu;
        cpu.init_long_mode();
        cpu.gpr.rsp = stack + 0x100;
        (void)mem().write_u64(cpu.gpr.rsp, 0);
        u64* regs[4] = {&cpu.gpr.rcx, &cpu.gpr.rdx, &cpu.gpr.r8, &cpu.gpr.r9};
        for (usize i = 0; i < args.size(); ++i) {
            if (i < 4) *regs[i] = args[i];
            else (void)mem().write_u64(cpu.gpr.rsp + 8 + i * 8, args[i]);
        }
        Marshaler m(mem());
        m.attach_cpu(cpu);
        it->second(m);
        return cpu.gpr.rax;
    }
    u32 call32(const std::string& name, const std::vector<u64>& args) { return static_cast<u32>(call(name, args)); }

    /// A string output with the (buffer, pcch) protocol at argument
    /// position @p at of @p args; other args as given.
    u32 get_string(const std::string& name, std::vector<u64> args, usize at, std::u16string& out) {
        u32 cap = 256;
        for (int attempt = 0; attempt < 3; ++attempt) {
            Scope scope(*this);
            const GuestAddr buf = take((cap + 1) * 2);
            const GuestAddr pcch = dword(cap + 1);
            std::vector<u64> a = args;
            a.insert(a.begin() + static_cast<std::ptrdiff_t>(at), {buf, pcch});
            const u32 r = call32(name, a);
            if (r == kErrorMoreData) {
                cap = rd(pcch) + 1;
                continue;
            }
            if (r == kErrorSuccess) out = read_wstr(buf, cap + 1);
            return r;
        }
        return kErrorMoreData;
    }

    u32 new_record(u32 fields) { return call32("MsiCreateRecord", {fields}); }
    void close(u32 h) {
        if (h != 0) (void)call32("MsiCloseHandle", {h});
    }

private:
    [[noreturn]] static void raise_oom() { vbscript::raise(vbscript::err::OutOfMemory); }
    GuestMemory& mem() { return host_.guest_memory(); }

    static constexpr u32 kArena = 0x100000;
    MsiManager& mgr_;
    CustomActionProcess& host_;
    std::shared_ptr<HandlerMap> handlers_;
    GuestAddr base_{0};
    u32 used_{0};
};

std::shared_ptr<AutomationApi> make_automation_api(MsiManager& mgr, CustomActionProcess& host) {
    return std::make_shared<AutomationApi>(mgr, host);
}

namespace {

using ApiRef = std::shared_ptr<AutomationApi>;
using Impl = std::function<HRESULT(const MemberRow&, Args&, Value&)>;

const vbscript::LocaleInfo& loc() { return vbscript::LocaleInfo::en_us(); }
std::u16string sarg(Args& a, usize i) { return vbscript::to_bstr(vbscript::argument_value(a[i]), loc()); }
i32 iarg(Args& a, usize i) { return vbscript::to_long(vbscript::argument_value(a[i]), loc()); }
bool opt(Args& a, usize i) { return HostObject::present(a, i); }

const char kMsiKind = 0;

/// An object with an MSIHANDLE it closes when released.
class MsiObject : public HostObject {
public:
    MsiObject(ApiRef api, u32 handle, bool owned) : HostObject(u"Object"), api_(std::move(api)), handle_(handle), owned_(owned) {}
    ~MsiObject() override {
        if (owned_ && api_) api_->close(handle_);
    }
    [[nodiscard]] u32 handle() const { return handle_; }
    [[nodiscard]] const void* native_kind() const override { return &kMsiKind; }
    [[nodiscard]] u64 native_handle() const override { return handle_; }
    /// Members of @p iface from the type library, with @p impl's handlers
    /// ("Name/kind" keys); a member without one fails loudly.
    void bind(const char* iface, const std::unordered_map<std::u16string, Impl>& impl) {
        for (const MemberRow& row : kMembers) {
            if (std::strcmp(row.iface, iface) != 0) continue;
            const std::u16string key = std::u16string(row.name) + u"/" + w16(std::to_string(row.kind));
            auto it = impl.find(key);
            const u16 flags = row.kind == 1 ? vbscript::DISPATCH_METHOD
                              : row.kind == 2 ? static_cast<u16>(vbscript::DISPATCH_PROPERTYGET | vbscript::DISPATCH_METHOD)
                                              : static_cast<u16>(row.kind);
            const i32 max = (row.kind == 4 || row.kind == 8) ? row.params - 1 : row.params;
            const MemberRow* r = &row;
            if (it == impl.end()) {
                std::string what = std::string(iface) + "." + vbscript::to_utf8(row.name);
                member(row.dispid, row.name, flags, [what](u16, Args&, Value&) -> HRESULT {
                    log_unimplemented("Automation", what);
                    return hr::E_NOTIMPL;
                }, max);
                continue;
            }
            Impl fn = it->second;
            member(row.dispid, row.name, flags, [fn, r](u16 f, Args& a, Value& out) {
                (void)f;
                if (a.size() < static_cast<usize>(r->required)) return hr::DISP_E_BADPARAMCOUNT;
                return fn(*r, a, out);
            }, max);
        }
    }

protected:
    ApiRef api_;
    u32 handle_;
    bool owned_;
};

Value obj(ObjectRef o) { return o ? Value::object(std::move(o)) : Value::nothing(); }

/// The MSIHANDLE of a Record/Database argument (0 for anything else).
u32 handle_of(const Value& v) {
    if (!v.is_object() || !v.obj || v.obj->native_kind() != &kMsiKind) return 0;
    return static_cast<u32>(v.obj->native_handle());
}

void with(std::unordered_map<std::u16string, Impl>& m, const char16_t* key, Impl fn) { m[key] = std::move(fn); }

/// MsiDoAction / MsiSequence result as msiDoActionStatus.
i32 action_status(u32 r, const MemberRow& row) {
    switch (r) {
    case kErrorSuccess: return 1;
    case kErrorFunctionNotCalled: return 0;
    case kErrorInstallUserExit: return 2;
    case kErrorInstallFailure: return 3;
    case kErrorInstallSuspend: return 4;
    case kErrorNoMoreItems: return 5;
    default: api_fail(row);
    }
}

u64 ftime_of(double date) {
    // DATE (days since 1899-12-30) as a FILETIME (100 ns since 1601-01-01).
    return static_cast<u64>((date + 109205.0) * 864000000000.0 + 0.5);
}
double date_of(u64 ft) { return static_cast<double>(ft) / 864000000000.0 - 109205.0; }

ObjectRef make_record(ApiRef api, u32 h);
ObjectRef make_string_list(std::vector<std::u16string> items);
ObjectRef make_record_list(std::vector<ObjectRef> items);

// ---- Record --------------------------------------------------------------------------

ObjectRef make_record(ApiRef api, u32 h) {
    if (h == 0) return nullptr;
    auto o = std::make_shared<MsiObject>(api, h, true);
    std::unordered_map<std::u16string, Impl> m;
    AutomationApi* A = api.get();
    with(m, u"StringData/2", [A, h](const MemberRow& r, Args& a, Value& out) {
        std::u16string s;
        if (A->get_string("MsiRecordGetStringW", {h, static_cast<u64>(iarg(a, 0))}, 2, s) != kErrorSuccess) api_fail(r);
        out = Value::string(s);
        return hr::S_OK;
    });
    with(m, u"StringData/4", [A, h](const MemberRow& r, Args& a, Value&) {
        AutomationApi::Scope sc(*A);
        const Value v = vbscript::argument_value(a[1]);
        const GuestAddr s = v.is_null() || v.is_empty() ? 0 : A->wstr(vbscript::to_bstr(v, loc()));
        if (A->call32("MsiRecordSetStringW", {h, static_cast<u64>(iarg(a, 0)), s}) != kErrorSuccess) api_fail(r);
        return hr::S_OK;
    });
    with(m, u"IntegerData/2", [A, h](const MemberRow&, Args& a, Value& out) {
        out = Value::i4(static_cast<i32>(A->call32("MsiRecordGetInteger", {h, static_cast<u64>(iarg(a, 0))})));
        return hr::S_OK;
    });
    with(m, u"IntegerData/4", [A, h](const MemberRow& r, Args& a, Value&) {
        if (A->call32("MsiRecordSetInteger", {h, static_cast<u64>(iarg(a, 0)), static_cast<u32>(iarg(a, 1))}) != kErrorSuccess)
            api_fail(r);
        return hr::S_OK;
    });
    with(m, u"SetStream/1", [A, h](const MemberRow& r, Args& a, Value&) {
        AutomationApi::Scope sc(*A);
        const Value v = vbscript::argument_value(a[1]);
        const GuestAddr p = v.is_null() || v.is_empty() ? 0 : A->wstr(vbscript::to_bstr(v, loc()));
        if (A->call32("MsiRecordSetStreamW", {h, static_cast<u64>(iarg(a, 0)), p}) != kErrorSuccess) api_fail(r);
        return hr::S_OK;
    });
    with(m, u"ReadStream/1", [A, h](const MemberRow& r, Args& a, Value& out) {
        // ReadStream(Field, Length, Format): msiReadStreamInteger 0,
        // msiReadStreamBytes 1, msiReadStreamAnsi 2, msiReadStreamDirect 3.
        const i32 field = iarg(a, 0), length = iarg(a, 1), format = iarg(a, 2);
        if (length < 0 || format < 0 || format > 3) api_fail(r);
        AutomationApi::Scope sc(*A);
        const GuestAddr buf = A->take(static_cast<u32>(length) + 2);
        const GuestAddr pcb = A->dword(static_cast<u32>(length));
        if (A->call32("MsiRecordReadStream", {h, static_cast<u64>(field), buf, pcb}) != kErrorSuccess) api_fail(r);
        const u32 got = A->rd(pcb);
        std::vector<u8> bytes(got);
        for (u32 k = 0; k < got; ++k) bytes[k] = A->rd8(buf + k);
        std::u16string s;
        if (format == 2) {
            for (u8 b : bytes) s.push_back(static_cast<char16_t>(b));
        } else {
            for (usize k = 0; k < bytes.size(); k += 2)
                s.push_back(static_cast<char16_t>(bytes[k] | (k + 1 < bytes.size() ? bytes[k + 1] << 8 : 0)));
        }
        out = Value::string(s);
        return hr::S_OK;
    });
    with(m, u"FieldCount/2", [A, h](const MemberRow&, Args&, Value& out) {
        out = Value::i4(static_cast<i32>(A->call32("MsiRecordGetFieldCount", {h})));
        return hr::S_OK;
    });
    with(m, u"IsNull/2", [A, h](const MemberRow&, Args& a, Value& out) {
        out = Value::boolean(A->call32("MsiRecordIsNull", {h, static_cast<u64>(iarg(a, 0))}) != 0);
        return hr::S_OK;
    });
    with(m, u"DataSize/2", [A, h](const MemberRow&, Args& a, Value& out) {
        out = Value::i4(static_cast<i32>(A->call32("MsiRecordDataSize", {h, static_cast<u64>(iarg(a, 0))})));
        return hr::S_OK;
    });
    with(m, u"ClearData/1", [A, h](const MemberRow& r, Args&, Value&) {
        if (A->call32("MsiRecordClearData", {h}) != kErrorSuccess) api_fail(r);
        return hr::S_OK;
    });
    with(m, u"FormatText/1", [A, h](const MemberRow& r, Args&, Value& out) {
        std::u16string s;
        if (A->get_string("MsiFormatRecordW", {0, h}, 2, s) != kErrorSuccess) api_fail(r);
        out = Value::string(s);
        return hr::S_OK;
    });
    o->bind("Record", m);
    return o;
}

// ---- collections --------------------------------------------------------------------

class ListEnum final : public vbscript::Enumerator {
public:
    explicit ListEnum(std::vector<Value> v) : v_(std::move(v)) {}
    HRESULT next(Value& out) override {
        if (i_ >= v_.size()) return hr::S_FALSE;
        out = v_[i_++];
        return hr::S_OK;
    }

private:
    std::vector<Value> v_;
    usize i_{0};
};

ObjectRef make_list(const char* iface, std::vector<Value> items) {
    auto o = std::make_shared<MsiObject>(nullptr, 0, false);
    auto shared = std::make_shared<std::vector<Value>>(std::move(items));
    std::unordered_map<std::u16string, Impl> m;
    with(m, u"_NewEnum/1", [shared](const MemberRow&, Args&, Value& out) {
        out.type = vt::Unknown;
        out.obj = std::make_shared<ListEnum>(*shared);
        return hr::S_OK;
    });
    with(m, u"Item/2", [shared](const MemberRow&, Args& a, Value& out) {
        const i32 i = iarg(a, 0);
        if (i < 0 || static_cast<usize>(i) >= shared->size()) vbscript::raise(vbscript::err::Subscript);
        out = (*shared)[static_cast<usize>(i)];
        return hr::S_OK;
    });
    with(m, u"Count/2", [shared](const MemberRow&, Args&, Value& out) {
        out = Value::i4(static_cast<i32>(shared->size()));
        return hr::S_OK;
    });
    o->bind(iface, m);
    return o;
}

ObjectRef make_string_list(std::vector<std::u16string> items) {
    std::vector<Value> v;
    for (auto& s : items) v.push_back(Value::string(s));
    return make_list("StringList", std::move(v));
}

ObjectRef make_record_list(std::vector<ObjectRef> items) {
    std::vector<Value> v;
    for (auto& r : items) v.push_back(obj(r));
    return make_list("RecordList", std::move(v));
}

// ---- View / SummaryInfo / Database ------------------------------------------------

ObjectRef make_view(ApiRef api, u32 h) {
    if (h == 0) return nullptr;
    auto o = std::make_shared<MsiObject>(api, h, true);
    AutomationApi* A = api.get();
    std::unordered_map<std::u16string, Impl> m;
    with(m, u"Execute/1", [A, h](const MemberRow& r, Args& a, Value&) {
        const u32 rec = opt(a, 0) ? handle_of(a[0]) : 0;
        if (A->call32("MsiViewExecute", {h, rec}) != kErrorSuccess) api_fail(r);
        return hr::S_OK;
    });
    with(m, u"Fetch/1", [api, A, h](const MemberRow& r, Args&, Value& out) {
        AutomationApi::Scope sc(*A);
        const GuestAddr ph = A->dword(0);
        const u32 rc = A->call32("MsiViewFetch", {h, ph});
        if (rc == kErrorNoMoreItems) {
            out = Value::nothing();
            return hr::S_OK;
        }
        if (rc != kErrorSuccess) api_fail(r);
        out = obj(make_record(api, A->rd(ph)));
        return hr::S_OK;
    });
    with(m, u"Modify/1", [A, h](const MemberRow& r, Args& a, Value&) {
        if (A->call32("MsiViewModify", {h, static_cast<u32>(iarg(a, 0)), handle_of(a[1])}) != kErrorSuccess) api_fail(r);
        return hr::S_OK;
    });
    with(m, u"ColumnInfo/2", [api, A, h](const MemberRow& r, Args& a, Value& out) {
        AutomationApi::Scope sc(*A);
        const GuestAddr ph = A->dword(0);
        if (A->call32("MsiViewGetColumnInfo", {h, static_cast<u32>(iarg(a, 0)), ph}) != kErrorSuccess) api_fail(r);
        out = obj(make_record(api, A->rd(ph)));
        return hr::S_OK;
    });
    with(m, u"Close/1", [A, h](const MemberRow& r, Args&, Value&) {
        if (A->call32("MsiViewClose", {h}) != kErrorSuccess) api_fail(r);
        return hr::S_OK;
    });
    with(m, u"GetError/1", [A, h](const MemberRow&, Args&, Value& out) {
        // MsiViewGetError: an MSIDBERROR and the column name it applies to.
        AutomationApi::Scope sc(*A);
        const GuestAddr buf = A->take(1024);
        const GuestAddr pcch = A->dword(511);
        const i32 err = static_cast<i32>(A->call32("MsiViewGetErrorW", {h, buf, pcch}));
        const std::u16string col = A->read_wstr(buf, 511);
        out = Value::string(err == 0 ? std::u16string() : col + w16(std::to_string(err)));
        return hr::S_OK;
    });
    o->bind("View", m);
    return o;
}

ObjectRef make_summary(ApiRef api, u32 h) {
    if (h == 0) return nullptr;
    auto o = std::make_shared<MsiObject>(api, h, true);
    AutomationApi* A = api.get();
    std::unordered_map<std::u16string, Impl> m;
    with(m, u"Property/2", [A, h](const MemberRow& r, Args& a, Value& out) {
        u32 cap = 256;
        for (int attempt = 0; attempt < 3; ++attempt) {
            AutomationApi::Scope sc(*A);
            const GuestAddr type = A->dword(0), ival = A->dword(0), ft = A->take(8), buf = A->take((cap + 1) * 2),
                            pcch = A->dword(cap + 1);
            const u32 rc =
                A->call32("MsiSummaryInfoGetPropertyW", {h, static_cast<u32>(iarg(a, 0)), type, ival, ft, buf, pcch});
            if (rc == kErrorMoreData) {
                cap = A->rd(pcch) + 1;
                continue;
            }
            if (rc != kErrorSuccess) api_fail(r);
            const u32 t = A->rd(type);
            if (t == vt::I2 || t == vt::I4) out = Value::i4(static_cast<i32>(A->rd(ival)));
            else if (t == 30 /* VT_LPSTR */) out = Value::string(A->read_wstr(buf, cap + 1));
            else if (t == 64 /* VT_FILETIME */) out = Value::date(date_of(A->rd64(ft)));
            else out = Value::empty();
            return hr::S_OK;
        }
        api_fail(r);
    });
    with(m, u"Property/4", [A, h](const MemberRow& r, Args& a, Value&) {
        AutomationApi::Scope sc(*A);
        const u32 pid = static_cast<u32>(iarg(a, 0));
        const Value v = vbscript::argument_value(a[1]);
        const GuestAddr ft = A->take(8);
        u32 type = 0, ival = 0;
        GuestAddr str = 0, ftp = 0;
        if (v.type == vt::I2 || v.type == vt::I4 || v.type == vt::UI1 || v.type == vt::Bool) {
            type = vt::I4;
            ival = static_cast<u32>(vbscript::to_long(v, loc()));
        } else if (v.type == vt::Date) {
            type = 64;
            A->wr64(ft, ftime_of(v.d));
            ftp = ft;
        } else if (v.type != vt::Empty) {
            type = 30;
            str = A->wstr(vbscript::to_bstr(v, loc()));
        }
        if (A->call32("MsiSummaryInfoSetPropertyW", {h, pid, type, ival, ftp, str}) != kErrorSuccess) api_fail(r);
        return hr::S_OK;
    });
    with(m, u"PropertyCount/2", [A, h](const MemberRow& r, Args&, Value& out) {
        AutomationApi::Scope sc(*A);
        const GuestAddr n = A->dword(0);
        if (A->call32("MsiSummaryInfoGetPropertyCount", {h, n}) != kErrorSuccess) api_fail(r);
        out = Value::i4(static_cast<i32>(A->rd(n)));
        return hr::S_OK;
    });
    with(m, u"Persist/1", [A, h](const MemberRow& r, Args&, Value&) {
        if (A->call32("MsiSummaryInfoPersist", {h}) != kErrorSuccess) api_fail(r);
        return hr::S_OK;
    });
    o->bind("SummaryInfo", m);
    return o;
}

ObjectRef make_ui_preview(ApiRef api, u32 h) {
    if (h == 0) return nullptr;
    auto o = std::make_shared<MsiObject>(api, h, true);
    AutomationApi* A = api.get();
    std::unordered_map<std::u16string, Impl> m;
    with(m, u"Property/2", [A, h](const MemberRow& r, Args& a, Value& out) {
        AutomationApi::Scope sc(*A);
        std::u16string s;
        if (A->get_string("MsiGetPropertyW", {h, A->wstr(sarg(a, 0))}, 2, s) != kErrorSuccess) api_fail(r);
        out = Value::string(s);
        return hr::S_OK;
    });
    with(m, u"Property/4", [A, h](const MemberRow& r, Args& a, Value&) {
        AutomationApi::Scope sc(*A);
        if (A->call32("MsiSetPropertyW", {h, A->wstr(sarg(a, 0)), A->wstr(sarg(a, 1))}) != kErrorSuccess) api_fail(r);
        return hr::S_OK;
    });
    with(m, u"ViewDialog/1", [A, h](const MemberRow& r, Args& a, Value&) {
        AutomationApi::Scope sc(*A);
        if (A->call32("MsiPreviewDialogW", {h, A->wstr(sarg(a, 0))}) != kErrorSuccess) api_fail(r);
        return hr::S_OK;
    });
    with(m, u"ViewBillboard/1", [A, h](const MemberRow& r, Args& a, Value&) {
        AutomationApi::Scope sc(*A);
        if (A->call32("MsiPreviewBillboardW", {h, A->wstr(sarg(a, 0)), A->wstr(sarg(a, 1))}) != kErrorSuccess) api_fail(r);
        return hr::S_OK;
    });
    o->bind("UIPreview", m);
    return o;
}

ObjectRef make_database(ApiRef api, u32 h) {
    if (h == 0) return nullptr;
    auto o = std::make_shared<MsiObject>(api, h, true);
    AutomationApi* A = api.get();
    std::unordered_map<std::u16string, Impl> m;
    // A call whose last argument is an MSIHANDLE* output.
    auto handle_out = [A](const MemberRow& r, const std::string& fn, std::vector<u64> args) {
        const GuestAddr ph = A->dword(0);
        args.push_back(ph);
        if (A->call32(fn, args) != kErrorSuccess) api_fail(r);
        return A->rd(ph);
    };
    with(m, u"DatabaseState/2", [A, h](const MemberRow&, Args&, Value& out) {
        out = Value::i4(static_cast<i32>(A->call32("MsiGetDatabaseState", {h})));
        return hr::S_OK;
    });
    with(m, u"SummaryInformation/2", [api, A, h, handle_out](const MemberRow& r, Args& a, Value& out) {
        AutomationApi::Scope sc(*A);
        const u32 x = handle_out(r, "MsiGetSummaryInformationW", {h, 0, static_cast<u64>(opt(a, 0) ? iarg(a, 0) : 0)});
        out = obj(make_summary(api, x));
        return hr::S_OK;
    });
    with(m, u"OpenView/1", [api, A, h, handle_out](const MemberRow& r, Args& a, Value& out) {
        AutomationApi::Scope sc(*A);
        const u32 x = handle_out(r, "MsiDatabaseOpenViewW", {h, A->wstr(sarg(a, 0))});
        out = obj(make_view(api, x));
        return hr::S_OK;
    });
    with(m, u"Commit/1", [A, h](const MemberRow& r, Args&, Value&) {
        if (A->call32("MsiDatabaseCommit", {h}) != kErrorSuccess) api_fail(r);
        return hr::S_OK;
    });
    with(m, u"PrimaryKeys/2", [api, A, h, handle_out](const MemberRow& r, Args& a, Value& out) {
        AutomationApi::Scope sc(*A);
        const u32 x = handle_out(r, "MsiDatabaseGetPrimaryKeysW", {h, A->wstr(sarg(a, 0))});
        out = obj(make_record(api, x));
        return hr::S_OK;
    });
    with(m, u"Import/1", [A, h](const MemberRow& r, Args& a, Value&) {
        AutomationApi::Scope sc(*A);
        if (A->call32("MsiDatabaseImportW", {h, A->wstr(sarg(a, 0)), A->wstr(sarg(a, 1))}) != kErrorSuccess) api_fail(r);
        return hr::S_OK;
    });
    with(m, u"Export/1", [A, h](const MemberRow& r, Args& a, Value&) {
        AutomationApi::Scope sc(*A);
        if (A->call32("MsiDatabaseExportW", {h, A->wstr(sarg(a, 0)), A->wstr(sarg(a, 1)), A->wstr(sarg(a, 2))}) !=
            kErrorSuccess)
            api_fail(r);
        return hr::S_OK;
    });
    with(m, u"Merge/1", [A, h](const MemberRow& r, Args& a, Value& out) {
        AutomationApi::Scope sc(*A);
        const GuestAddr t = opt(a, 1) ? A->wstr(sarg(a, 1)) : 0;
        const u32 rc = A->call32("MsiDatabaseMergeW", {h, handle_of(a[0]), t});
        // ERROR_FUNCTION_FAILED reports merge conflicts: the result is True.
        if (rc != kErrorSuccess && rc != 1627) api_fail(r);
        out = Value::boolean(rc != kErrorSuccess);
        return hr::S_OK;
    });
    with(m, u"GenerateTransform/1", [A, h](const MemberRow& r, Args& a, Value& out) {
        AutomationApi::Scope sc(*A);
        const GuestAddr f = opt(a, 1) ? A->wstr(sarg(a, 1)) : 0;
        const u32 rc = A->call32("MsiDatabaseGenerateTransformW", {h, handle_of(a[0]), f, 0, 0});
        // ERROR_NO_DATA: the databases are identical (no transform).
        if (rc != kErrorSuccess && rc != 232) api_fail(r);
        out = Value::boolean(rc == kErrorSuccess);
        return hr::S_OK;
    });
    with(m, u"ApplyTransform/1", [A, h](const MemberRow& r, Args& a, Value&) {
        AutomationApi::Scope sc(*A);
        if (A->call32("MsiDatabaseApplyTransformW", {h, A->wstr(sarg(a, 0)), static_cast<u32>(iarg(a, 1))}) != kErrorSuccess)
            api_fail(r);
        return hr::S_OK;
    });
    with(m, u"EnableUIPreview/1", [api, A, h, handle_out](const MemberRow& r, Args&, Value& out) {
        AutomationApi::Scope sc(*A);
        out = obj(make_ui_preview(api, handle_out(r, "MsiEnableUIPreview", {h})));
        return hr::S_OK;
    });
    with(m, u"TablePersistent/2", [A, h](const MemberRow&, Args& a, Value& out) {
        AutomationApi::Scope sc(*A);
        out = Value::i4(static_cast<i32>(A->call32("MsiDatabaseIsTablePersistentW", {h, A->wstr(sarg(a, 0))})));
        return hr::S_OK;
    });
    with(m, u"CreateTransformSummaryInfo/1", [A, h](const MemberRow& r, Args& a, Value&) {
        AutomationApi::Scope sc(*A);
        if (A->call32("MsiCreateTransformSummaryInfoW", {h, handle_of(a[0]), A->wstr(sarg(a, 1)),
                                                         static_cast<u32>(iarg(a, 2)), static_cast<u32>(iarg(a, 3))}) !=
            kErrorSuccess)
            api_fail(r);
        return hr::S_OK;
    });
    o->bind("Database", m);
    return o;
}

ObjectRef make_feature_info(ApiRef api, u32 hinstall, std::u16string feature) {
    auto o = std::make_shared<MsiObject>(api, 0, false);
    AutomationApi* A = api.get();
    auto read = [A, hinstall, feature](const MemberRow& r, u32& attrs, std::u16string& title, std::u16string& help) {
        AutomationApi::Scope sc(*A);
        const GuestAddr f = A->wstr(feature);
        const GuestAddr pa = A->dword(0), tb = A->take(1024), pt = A->dword(511), hb = A->take(4096), ph = A->dword(2047);
        if (A->call32("MsiGetFeatureInfoW", {hinstall, f, pa, tb, pt, hb, ph}) != kErrorSuccess) api_fail(r);
        attrs = A->rd(pa);
        title = A->read_wstr(tb, 511);
        help = A->read_wstr(hb, 2047);
    };
    std::unordered_map<std::u16string, Impl> m;
    with(m, u"Title/2", [read](const MemberRow& r, Args&, Value& out) {
        u32 at;
        std::u16string t, hp;
        read(r, at, t, hp);
        out = Value::string(t);
        return hr::S_OK;
    });
    with(m, u"Description/2", [read](const MemberRow& r, Args&, Value& out) {
        u32 at;
        std::u16string t, hp;
        read(r, at, t, hp);
        out = Value::string(hp);
        return hr::S_OK;
    });
    with(m, u"Attributes/2", [read](const MemberRow& r, Args&, Value& out) {
        u32 at;
        std::u16string t, hp;
        read(r, at, t, hp);
        out = Value::i4(static_cast<i32>(at));
        return hr::S_OK;
    });
    with(m, u"Attributes/4", [A, hinstall, feature](const MemberRow& r, Args& a, Value&) {
        AutomationApi::Scope sc(*A);
        if (A->call32("MsiSetFeatureAttributesW", {hinstall, A->wstr(feature), static_cast<u32>(iarg(a, 0))}) != kErrorSuccess)
            api_fail(r);
        return hr::S_OK;
    });
    o->bind("FeatureInfo", m);
    return o;
}

// ---- Installer ------------------------------------------------------------------------

ObjectRef installer_object(ApiRef api) {
    auto o = std::make_shared<MsiObject>(api, 0, false);
    AutomationApi* A = api.get();
    std::unordered_map<std::u16string, Impl> m;
    with(m, u"CreateRecord/1", [api, A](const MemberRow& r, Args& a, Value& out) {
        const u32 h = A->new_record(static_cast<u32>(iarg(a, 0)));
        if (h == 0) api_fail(r);
        out = obj(make_record(api, h));
        return hr::S_OK;
    });
    with(m, u"OpenDatabase/1", [api, A](const MemberRow& r, Args& a, Value& out) {
        AutomationApi::Scope sc(*A);
        const GuestAddr path = A->wstr(sarg(a, 0));
        // OpenMode: a msiOpenDatabaseMode value (MSIDBOPEN_* is a pointer
        // value) or an output path.
        const Value mode = vbscript::argument_value(a[1]);
        const GuestAddr persist =
            mode.is_string() ? A->wstr(mode.str) : static_cast<GuestAddr>(static_cast<u32>(vbscript::to_long(mode, loc())));
        const GuestAddr ph = A->dword(0);
        if (A->call32("MsiOpenDatabaseW", {path, persist, ph}) != kErrorSuccess) api_fail(r);
        out = obj(make_database(api, A->rd(ph)));
        return hr::S_OK;
    });
    with(m, u"SummaryInformation/2", [api, A](const MemberRow& r, Args& a, Value& out) {
        AutomationApi::Scope sc(*A);
        const GuestAddr path = A->wstr(sarg(a, 0));
        const GuestAddr ph = A->dword(0);
        if (A->call32("MsiGetSummaryInformationW", {0, path, static_cast<u64>(opt(a, 1) ? iarg(a, 1) : 0), ph}) !=
            kErrorSuccess)
            api_fail(r);
        out = obj(make_summary(api, A->rd(ph)));
        return hr::S_OK;
    });
    with(m, u"Version/2", [A](const MemberRow& r, Args&, Value& out) {
        // The version of msi.dll itself (MsiGetFileVersion of the module).
        std::u16string s;
        AutomationApi::Scope sc(*A);
        const GuestAddr path = A->wstr(u"msi.dll");
        // MsiGetFileVersionW(path, version, pcch, language, pcch).
        if (A->get_string("MsiGetFileVersionW", {path, 0, 0}, 1, s) != kErrorSuccess) api_fail(r);
        out = Value::string(s);
        return hr::S_OK;
    });
    with(m, u"LastErrorRecord/1", [api, A](const MemberRow&, Args&, Value& out) {
        out = obj(make_record(api, A->call32("MsiGetLastErrorRecord", {})));
        return hr::S_OK;
    });
    with(m, u"ProductState/2", [A](const MemberRow&, Args& a, Value& out) {
        AutomationApi::Scope sc(*A);
        out = Value::i4(static_cast<i32>(A->call32("MsiQueryProductStateW", {A->wstr(sarg(a, 0))})));
        return hr::S_OK;
    });
    with(m, u"ProductInfo/2", [A](const MemberRow& r, Args& a, Value& out) {
        AutomationApi::Scope sc(*A);
        std::u16string s;
        if (A->get_string("MsiGetProductInfoW", {A->wstr(sarg(a, 0)), A->wstr(sarg(a, 1))}, 2, s) != kErrorSuccess) api_fail(r);
        out = Value::string(s);
        return hr::S_OK;
    });
    with(m, u"Products/2", [A](const MemberRow&, Args&, Value& out) {
        std::vector<std::u16string> list;
        for (u32 i = 0;; ++i) {
            AutomationApi::Scope sc(*A);
            const GuestAddr buf = A->take(80);
            if (A->call32("MsiEnumProductsW", {i, buf}) != kErrorSuccess) break;
            list.push_back(A->read_wstr(buf, 39));
        }
        out = obj(make_string_list(std::move(list)));
        return hr::S_OK;
    });
    with(m, u"RelatedProducts/2", [A](const MemberRow&, Args& a, Value& out) {
        std::vector<std::u16string> list;
        const std::u16string upgrade = sarg(a, 0);
        for (u32 i = 0;; ++i) {
            AutomationApi::Scope sc(*A);
            const GuestAddr buf = A->take(80);
            if (A->call32("MsiEnumRelatedProductsW", {A->wstr(upgrade), 0, i, buf}) != kErrorSuccess) break;
            list.push_back(A->read_wstr(buf, 39));
        }
        out = obj(make_string_list(std::move(list)));
        return hr::S_OK;
    });
    with(m, u"ComponentPath/2", [A](const MemberRow&, Args& a, Value& out) {
        AutomationApi::Scope sc(*A);
        const GuestAddr buf = A->take(2 * 1024);
        const GuestAddr pcch = A->dword(1023);
        (void)A->call32("MsiGetComponentPathW", {A->wstr(sarg(a, 0)), A->wstr(sarg(a, 1)), buf, pcch});
        out = Value::string(A->read_wstr(buf, 1023));
        return hr::S_OK;
    });
    with(m, u"FeatureState/2", [A](const MemberRow&, Args& a, Value& out) {
        AutomationApi::Scope sc(*A);
        out = Value::i4(static_cast<i32>(A->call32("MsiQueryFeatureStateW", {A->wstr(sarg(a, 0)), A->wstr(sarg(a, 1))})));
        return hr::S_OK;
    });
    with(m, u"UILevel/2", [A](const MemberRow&, Args&, Value& out) {
        // MsiSetInternalUI(INSTALLUILEVEL_NOCHANGE) returns the level.
        out = Value::i4(static_cast<i32>(A->call32("MsiSetInternalUI", {0, 0})));
        return hr::S_OK;
    });
    with(m, u"UILevel/4", [A](const MemberRow& r, Args& a, Value&) {
        if (A->call32("MsiSetInternalUI", {static_cast<u32>(iarg(a, 0)), 0}) == 0) api_fail(r);
        return hr::S_OK;
    });
    o->bind("Installer", m);
    return o;
}

// ---- Session ---------------------------------------------------------------------------

ObjectRef session_object(ApiRef api, u32 h) {
    auto o = std::make_shared<MsiObject>(api, h, false);
    AutomationApi* A = api.get();
    std::unordered_map<std::u16string, Impl> m;
    with(m, u"Installer/2", [api](const MemberRow&, Args&, Value& out) {
        out = obj(installer_object(api));
        return hr::S_OK;
    });
    with(m, u"Property/2", [A, h](const MemberRow& r, Args& a, Value& out) {
        AutomationApi::Scope sc(*A);
        std::u16string s;
        if (A->get_string("MsiGetPropertyW", {h, A->wstr(sarg(a, 0))}, 2, s) != kErrorSuccess) api_fail(r);
        out = Value::string(s);
        return hr::S_OK;
    });
    with(m, u"Property/4", [A, h](const MemberRow& r, Args& a, Value&) {
        AutomationApi::Scope sc(*A);
        const Value v = vbscript::argument_value(a[a.size() - 1]);
        const GuestAddr val = A->wstr(v.is_null() || v.is_empty() ? std::u16string() : vbscript::to_bstr(v, loc()));
        if (A->call32("MsiSetPropertyW", {h, A->wstr(sarg(a, 0)), val}) != kErrorSuccess) api_fail(r);
        return hr::S_OK;
    });
    with(m, u"Language/2", [A, h](const MemberRow&, Args&, Value& out) {
        out = Value::i4(static_cast<i32>(A->call32("MsiGetLanguage", {h}) & 0xFFFF));
        return hr::S_OK;
    });
    with(m, u"Mode/2", [A, h](const MemberRow&, Args& a, Value& out) {
        out = Value::boolean(A->call32("MsiGetMode", {h, static_cast<u32>(iarg(a, 0))}) != 0);
        return hr::S_OK;
    });
    with(m, u"Mode/4", [A, h](const MemberRow& r, Args& a, Value&) {
        const bool on = vbscript::to_bool(vbscript::argument_value(a[1]), loc());
        if (A->call32("MsiSetMode", {h, static_cast<u32>(iarg(a, 0)), on ? 1u : 0u}) != kErrorSuccess) api_fail(r);
        return hr::S_OK;
    });
    with(m, u"Database/2", [api, A, h](const MemberRow& r, Args&, Value& out) {
        const u32 db = A->call32("MsiGetActiveDatabase", {h});
        if (db == 0) api_fail(r);
        out = obj(make_database(api, db));
        return hr::S_OK;
    });
    auto path_get = [A, h](const char* fn) {
        return [A, h, fn](const MemberRow& r, Args& a, Value& out) {
            AutomationApi::Scope sc(*A);
            std::u16string s;
            if (A->get_string(fn, {h, A->wstr(sarg(a, 0))}, 2, s) != kErrorSuccess) api_fail(r);
            out = Value::string(s);
            return hr::S_OK;
        };
    };
    with(m, u"SourcePath/2", path_get("MsiGetSourcePathW"));
    with(m, u"TargetPath/2", path_get("MsiGetTargetPathW"));
    with(m, u"ProductProperty/2", path_get("MsiGetProductPropertyW"));
    with(m, u"TargetPath/4", [A, h](const MemberRow& r, Args& a, Value&) {
        AutomationApi::Scope sc(*A);
        if (A->call32("MsiSetTargetPathW", {h, A->wstr(sarg(a, 0)), A->wstr(sarg(a, 1))}) != kErrorSuccess) api_fail(r);
        return hr::S_OK;
    });
    with(m, u"DoAction/1", [A, h](const MemberRow& r, Args& a, Value& out) {
        AutomationApi::Scope sc(*A);
        out = Value::i4(action_status(A->call32("MsiDoActionW", {h, A->wstr(sarg(a, 0))}), r));
        return hr::S_OK;
    });
    with(m, u"Sequence/1", [A, h](const MemberRow& r, Args& a, Value& out) {
        AutomationApi::Scope sc(*A);
        const u32 mode = opt(a, 1) ? static_cast<u32>(iarg(a, 1)) : 0;
        out = Value::i4(action_status(A->call32("MsiSequenceW", {h, A->wstr(sarg(a, 0)), mode}), r));
        return hr::S_OK;
    });
    with(m, u"EvaluateCondition/1", [A, h](const MemberRow&, Args& a, Value& out) {
        AutomationApi::Scope sc(*A);
        out = Value::i4(static_cast<i32>(A->call32("MsiEvaluateConditionW", {h, A->wstr(sarg(a, 0))})));
        return hr::S_OK;
    });
    with(m, u"FormatRecord/1", [A, h](const MemberRow& r, Args& a, Value& out) {
        std::u16string s;
        if (A->get_string("MsiFormatRecordW", {h, handle_of(a[0])}, 2, s) != kErrorSuccess) api_fail(r);
        out = Value::string(s);
        return hr::S_OK;
    });
    with(m, u"Message/1", [A, h](const MemberRow& r, Args& a, Value& out) {
        const i32 rc = static_cast<i32>(A->call32("MsiProcessMessage", {h, static_cast<u32>(iarg(a, 0)), handle_of(a[1])}));
        if (rc == -1) api_fail(r);
        out = Value::i4(rc);
        return hr::S_OK;
    });
    auto state_of = [A, h](const MemberRow& r, const char* fn, const std::u16string& name, bool action) {
        AutomationApi::Scope sc(*A);
        const GuestAddr inst = A->dword(0), act = A->dword(0);
        if (A->call32(fn, {h, A->wstr(name), inst, act}) != kErrorSuccess) api_fail(r);
        return static_cast<i32>(A->rd(action ? act : inst));
    };
    with(m, u"FeatureCurrentState/2", [state_of](const MemberRow& r, Args& a, Value& out) {
        out = Value::i4(state_of(r, "MsiGetFeatureStateW", sarg(a, 0), false));
        return hr::S_OK;
    });
    with(m, u"FeatureRequestState/2", [state_of](const MemberRow& r, Args& a, Value& out) {
        out = Value::i4(state_of(r, "MsiGetFeatureStateW", sarg(a, 0), true));
        return hr::S_OK;
    });
    with(m, u"ComponentCurrentState/2", [state_of](const MemberRow& r, Args& a, Value& out) {
        out = Value::i4(state_of(r, "MsiGetComponentStateW", sarg(a, 0), false));
        return hr::S_OK;
    });
    with(m, u"ComponentRequestState/2", [state_of](const MemberRow& r, Args& a, Value& out) {
        out = Value::i4(state_of(r, "MsiGetComponentStateW", sarg(a, 0), true));
        return hr::S_OK;
    });
    auto state_set = [A, h](const char* fn) {
        return [A, h, fn](const MemberRow& r, Args& a, Value&) {
            AutomationApi::Scope sc(*A);
            if (A->call32(fn, {h, A->wstr(sarg(a, 0)), static_cast<u32>(iarg(a, 1))}) != kErrorSuccess) api_fail(r);
            return hr::S_OK;
        };
    };
    with(m, u"FeatureRequestState/4", state_set("MsiSetFeatureStateW"));
    with(m, u"ComponentRequestState/4", state_set("MsiSetComponentStateW"));
    with(m, u"FeatureValidStates/2", [A, h](const MemberRow& r, Args& a, Value& out) {
        AutomationApi::Scope sc(*A);
        const GuestAddr p = A->dword(0);
        if (A->call32("MsiGetFeatureValidStatesW", {h, A->wstr(sarg(a, 0)), p}) != kErrorSuccess) api_fail(r);
        out = Value::i4(static_cast<i32>(A->rd(p)));
        return hr::S_OK;
    });
    with(m, u"FeatureCost/2", [A, h](const MemberRow& r, Args& a, Value& out) {
        AutomationApi::Scope sc(*A);
        const GuestAddr p = A->dword(0);
        if (A->call32("MsiGetFeatureCostW", {h, A->wstr(sarg(a, 0)), static_cast<u32>(iarg(a, 1)),
                                             static_cast<u32>(iarg(a, 2)), p}) != kErrorSuccess)
            api_fail(r);
        out = Value::i4(static_cast<i32>(A->rd(p)));
        return hr::S_OK;
    });
    with(m, u"SetInstallLevel/1", [A, h](const MemberRow& r, Args& a, Value&) {
        if (A->call32("MsiSetInstallLevel", {h, static_cast<u32>(iarg(a, 0))}) != kErrorSuccess) api_fail(r);
        return hr::S_OK;
    });
    with(m, u"VerifyDiskSpace/2", [A, h](const MemberRow& r, Args&, Value& out) {
        const u32 rc = A->call32("MsiVerifyDiskSpace", {h});
        if (rc != kErrorSuccess && rc != kErrorDiskFull) api_fail(r);
        out = Value::boolean(rc == kErrorSuccess);
        return hr::S_OK;
    });
    with(m, u"FeatureInfo/2", [api, h](const MemberRow&, Args& a, Value& out) {
        out = obj(make_feature_info(api, h, sarg(a, 0)));
        return hr::S_OK;
    });
    with(m, u"ComponentCosts/2", [api, A, h](const MemberRow& r, Args& a, Value& out) {
        std::vector<ObjectRef> recs;
        const std::u16string comp = sarg(a, 0);
        const u32 state = static_cast<u32>(iarg(a, 1));
        for (u32 i = 0;; ++i) {
            AutomationApi::Scope sc(*A);
            const GuestAddr drive = A->take(64), pcch = A->dword(31), cost = A->dword(0), temp = A->dword(0);
            const u32 rc = A->call32("MsiEnumComponentCostsW", {h, A->wstr(comp), i, state, drive, pcch, cost, temp});
            if (rc == kErrorNoMoreItems) break;
            if (rc != kErrorSuccess) api_fail(r);
            const u32 rh = A->new_record(3);
            (void)A->call32("MsiRecordSetStringW", {rh, 1, A->wstr(A->read_wstr(drive, 31))});
            (void)A->call32("MsiRecordSetInteger", {rh, 2, A->rd(cost)});
            (void)A->call32("MsiRecordSetInteger", {rh, 3, A->rd(temp)});
            recs.push_back(make_record(api, rh));
        }
        out = obj(make_record_list(std::move(recs)));
        return hr::S_OK;
    });
    o->bind("Session", m);
    return o;
}

}  // namespace

ObjectRef make_session_object(std::shared_ptr<AutomationApi> api, u32 hinstall) {
    return session_object(std::move(api), hinstall);
}
ObjectRef make_installer_object(std::shared_ptr<AutomationApi> api) { return installer_object(std::move(api)); }

}  // namespace vitreo::winapi::msi
