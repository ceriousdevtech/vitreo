// SPDX-License-Identifier: LGPL-2.1-only
/// @file vbs_com.cpp
/// @brief The engine's COM boundary (vbs_com.hpp).

#include "winapi/script/vbscript/vbs_com.hpp"
#include "winapi/script/vbscript/vbs_interp.hpp"
#include "winapi/core/marshaler.hpp"
#include "core/memory/guest_memory.hpp"

#include <vitreo/com_iids.hpp>

#include <atomic>
#include <cstring>
#include <map>
#include <mutex>

namespace vitreo::winapi::vbscript {

namespace {

// oaidl.h / DispEx.h IIDs.
constexpr Guid kIidIUnknown{0x00000000, 0x0000, 0x0000, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr Guid kIidIDispatch{0x00020400, 0x0000, 0x0000, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr Guid kIidIEnumVARIANT{0x00020404, 0x0000, 0x0000, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr Guid kIidIDispatchEx{0xA6EF9860, 0xC720, 0x11D0, {0x93, 0x37, 0x00, 0xA0, 0xC9, 0x0D, 0xCA, 0xA9}};

// Vtable slots.
constexpr usize kQI = 0, kAddRef = 1, kRelease = 2, kGetTypeInfo = 4, kGetIDsOfNames = 5, kInvoke = 6;
constexpr usize kEnumNext = 3;
constexpr usize kTypeInfoGetDocumentation = 12;

std::atomic<GuestComPort*> g_port{nullptr};

u32 ptr_size(const GuestComPort& p) { return p.is_64bit() ? 8u : 4u; }

u64 read_ptr(GuestComPort& p, GuestAddr at) {
    return p.is_64bit() ? p.memory().read_u64(at).value_or(0) : p.memory().read_u32(at).value_or(0);
}
void write_ptr(GuestComPort& p, GuestAddr at, u64 v) {
    if (p.is_64bit()) (void)p.memory().write_u64(at, v);
    else (void)p.memory().write_u32(at, static_cast<u32>(v));
}

GuestAddr method(GuestComPort& p, GuestAddr iface, usize slot) {
    const GuestAddr vtbl = static_cast<GuestAddr>(read_ptr(p, iface));
    if (vtbl == 0) return 0;
    return static_cast<GuestAddr>(read_ptr(p, vtbl + static_cast<GuestAddr>(slot * ptr_size(p))));
}

HRESULT vcall(GuestComPort& p, GuestAddr iface, usize slot, std::vector<u64> args) {
    const GuestAddr fn = method(p, iface, slot);
    if (fn == 0) return hr::E_POINTER;
    args.insert(args.begin(), iface);
    return static_cast<HRESULT>(static_cast<u32>(p.call(fn, args)));
}

u64 call_export(GuestComPort& p, std::string_view dll, std::string_view name, const std::vector<u64>& args) {
    const GuestAddr fn = p.export_address(dll, name);
    if (fn == 0) return 0;
    return p.call(fn, args);
}

void write_guid(GuestComPort& p, GuestAddr at, const Guid& g) {
    (void)p.memory().write_u32(at, g.data1);
    (void)p.memory().write_u16(at + 4, g.data2);
    (void)p.memory().write_u16(at + 6, g.data3);
    for (usize i = 0; i < 8; ++i) (void)p.memory().write_u8(at + 8 + static_cast<GuestAddr>(i), g.data4[i]);
}
Guid read_guid(GuestMemory& m, GuestAddr at) {
    Guid g;
    g.data1 = m.read_u32(at).value_or(0);
    g.data2 = m.read_u16(at + 4).value_or(0);
    g.data3 = m.read_u16(at + 6).value_or(0);
    for (usize i = 0; i < 8; ++i) g.data4[i] = m.read_u8(at + 8 + static_cast<GuestAddr>(i)).value_or(0);
    return g;
}

/// Zeroed guest scratch released at scope end (CoTaskMem).
class Scratch {
public:
    explicit Scratch(GuestComPort& p) : p_(p) {}
    ~Scratch() {
        for (GuestAddr a : blocks_) task_free(p_, a);
    }
    Scratch(const Scratch&) = delete;
    Scratch& operator=(const Scratch&) = delete;
    GuestAddr take(u32 bytes) {
        const GuestAddr a = task_alloc(p_, std::max<u32>(bytes, 8));
        if (a == 0) raise(err::OutOfMemory);
        blocks_.push_back(a);
        return a;
    }
    GuestAddr wstr(std::u16string_view s) {
        const GuestAddr a = take(static_cast<u32>((s.size() + 1) * 2));
        for (usize i = 0; i < s.size(); ++i) (void)p_.memory().write_u16(a + static_cast<GuestAddr>(i * 2), s[i]);
        return a;
    }

private:
    GuestComPort& p_;
    std::vector<GuestAddr> blocks_;
};

// ---- exported engine objects --------------------------------------------------------

struct Export {
    ObjectRef obj;
    u32 refs{0};
    bool enumerator{false};
};

struct ExportTable {
    std::mutex mutex;
    std::map<GuestAddr, Export> objects;
    std::map<const Object*, GuestAddr> by_object;  ///< one interface per object (identity)
    GuestAddr dispatch_vtbl{0};
    GuestAddr enum_vtbl{0};
};
ExportTable& exports() {
    static ExportTable t;
    return t;
}

std::shared_ptr<Export> find_export(GuestAddr iface) {
    ExportTable& t = exports();
    std::lock_guard lock(t.mutex);
    auto it = t.objects.find(iface);
    if (it == t.objects.end()) return nullptr;
    return std::make_shared<Export>(it->second);
}

// ---- guest objects ------------------------------------------------------------------

class GuestEnum final : public Enumerator {
public:
    GuestEnum(GuestComPort& p, GuestAddr punk) : p_(p), punk_(punk) {}
    ~GuestEnum() override {
        if (punk_ != 0) (void)vcall(p_, punk_, kRelease, {});
    }
    HRESULT next(Value& out) override {
        Scratch s(p_);
        const GuestAddr var = s.take(variant_size(p_));
        const GuestAddr fetched = s.take(4);
        const HRESULT h = vcall(p_, punk_, kEnumNext, {1, var, fetched});
        if (h != hr::S_OK) return h == hr::S_FALSE ? hr::S_FALSE : h;
        if (p_.memory().read_u32(fetched).value_or(0) == 0) return hr::S_FALSE;
        out = read_variant(p_, var);
        clear_variant(p_, var);
        return hr::S_OK;
    }
    [[nodiscard]] const void* identity() const override { return reinterpret_cast<const void*>(static_cast<uintptr_t>(punk_)); }

private:
    GuestComPort& p_;
    GuestAddr punk_;
};

const char kGuestKind = 0;

class GuestObject final : public Object {
public:
    GuestObject(GuestComPort& p, GuestAddr punk, bool dispatch) : p_(p), punk_(punk), dispatch_(dispatch) {
        // Identity: the IUnknown pointer.
        Scratch s(p_);
        const GuestAddr iid = s.take(16), out = s.take(8);
        write_guid(p_, iid, kIidIUnknown);
        if (vcall(p_, punk_, kQI, {iid, out}) == hr::S_OK) {
            identity_ = static_cast<GuestAddr>(read_ptr(p_, out));
            if (identity_ != 0) (void)vcall(p_, identity_, kRelease, {});
        }
        if (identity_ == 0) identity_ = punk_;
    }
    ~GuestObject() override {
        if (punk_ != 0) (void)vcall(p_, punk_, kRelease, {});
    }
    [[nodiscard]] GuestAddr pointer() const { return punk_; }

    HRESULT get_dispid(std::u16string_view name, i32& dispid) override {
        if (!dispatch_) return hr::DISP_E_UNKNOWNNAME;
        Scratch s(p_);
        const GuestAddr str = s.wstr(name);
        const GuestAddr names = s.take(8);
        write_ptr(p_, names, str);
        const GuestAddr iid = s.take(16);
        const GuestAddr id = s.take(4);
        const HRESULT h = vcall(p_, punk_, kGetIDsOfNames, {iid, names, 1, p_.lcid(), id});
        if (hr::failed(h)) return h;
        dispid = static_cast<i32>(p_.memory().read_u32(id).value_or(0));
        return hr::S_OK;
    }

    HRESULT invoke(i32 dispid, u16 flags, Args& args, Value* result, ExcepInfo& ex) override {
        if (!dispatch_) return hr::DISP_E_MEMBERNOTFOUND;
        Scratch s(p_);
        const u32 vs = variant_size(p_);
        const u32 ps = ptr_size(p_);
        const usize n = args.size();
        // rgvarg holds the arguments last first; a variable is passed as
        // VT_BYREF|VT_VARIANT so the callee can write it back.
        const GuestAddr rg = n != 0 ? s.take(static_cast<u32>(n) * vs) : 0;
        std::vector<GuestAddr> refs(n, 0);
        for (usize i = 0; i < n; ++i) {
            const GuestAddr slot = rg + static_cast<GuestAddr>((n - 1 - i) * vs);
            const bool put_value = (flags & (DISPATCH_PROPERTYPUT | DISPATCH_PROPERTYPUTREF)) != 0 && i == n - 1;
            if (args.byref[i] && !put_value) {
                refs[i] = s.take(vs);
                write_variant(p_, args[i], refs[i]);
                (void)p_.memory().write_u16(slot, static_cast<u16>(vt::ByRef | vt::Variant));
                write_ptr(p_, slot + 8, refs[i]);
            } else {
                write_variant(p_, args[i], slot);
            }
        }
        const GuestAddr dp = s.take(4 * ps);
        write_ptr(p_, dp, rg);
        const bool put = (flags & (DISPATCH_PROPERTYPUT | DISPATCH_PROPERTYPUTREF)) != 0;
        GuestAddr named = 0;
        if (put) {
            named = s.take(4);
            (void)p_.memory().write_u32(named, static_cast<u32>(DISPID_PROPERTYPUT));
        }
        write_ptr(p_, dp + ps, named);
        (void)p_.memory().write_u32(dp + 2 * ps, static_cast<u32>(n));
        (void)p_.memory().write_u32(dp + 2 * ps + 4, put ? 1u : 0u);
        const GuestAddr res = put ? 0 : s.take(vs);
        const u32 exsize = p_.is_64bit() ? 64u : 32u;
        const GuestAddr exc = s.take(exsize);
        const GuestAddr argerr = s.take(4);
        const GuestAddr iid = s.take(16);
        const HRESULT h = vcall(p_, punk_, kInvoke, {static_cast<u32>(dispid), iid, p_.lcid(), flags, dp, res, exc, argerr});
        // Arguments the callee received by reference come back.
        for (usize i = 0; i < n; ++i) {
            if (refs[i] != 0) {
                *args.values[i] = read_variant(p_, refs[i]);
                clear_variant(p_, refs[i]);
            } else {
                clear_variant(p_, rg + static_cast<GuestAddr>((n - 1 - i) * vs));
            }
        }
        if (h == hr::DISP_E_EXCEPTION) {
            // pfnDeferredFillIn first (oaidl.h EXCEPINFO).
            const GuestAddr fill = static_cast<GuestAddr>(read_ptr(p_, exc + (p_.is_64bit() ? 48 : 24)));
            if (fill != 0) (void)p_.call(fill, {exc});
            ex.code = p_.memory().read_u16(exc).value_or(0);
            const u32 off_src = p_.is_64bit() ? 8 : 4, off_desc = p_.is_64bit() ? 16 : 8, off_help = p_.is_64bit() ? 24 : 12,
                      off_ctx = p_.is_64bit() ? 32 : 16, off_scode = p_.is_64bit() ? 56 : 28;
            const GuestAddr bs = static_cast<GuestAddr>(read_ptr(p_, exc + off_src));
            const GuestAddr bd = static_cast<GuestAddr>(read_ptr(p_, exc + off_desc));
            const GuestAddr bh = static_cast<GuestAddr>(read_ptr(p_, exc + off_help));
            ex.source = read_bstr(p_, bs);
            ex.description = read_bstr(p_, bd);
            ex.help_file = read_bstr(p_, bh);
            ex.help_context = p_.memory().read_u32(exc + off_ctx).value_or(0);
            ex.scode = static_cast<HRESULT>(p_.memory().read_u32(exc + off_scode).value_or(0));
            free_bstr(p_, bs);
            free_bstr(p_, bd);
            free_bstr(p_, bh);
            return h;
        }
        if (hr::failed(h)) return h;
        if (result != nullptr && res != 0) *result = read_variant(p_, res);
        if (res != 0) clear_variant(p_, res);
        return h;
    }

    [[nodiscard]] std::u16string type_name() override {
        if (!dispatch_) return u"Unknown";
        Scratch s(p_);
        const GuestAddr out = s.take(8);
        if (hr::failed(vcall(p_, punk_, kGetTypeInfo, {0, p_.lcid(), out}))) return u"Object";
        const GuestAddr ti = static_cast<GuestAddr>(read_ptr(p_, out));
        if (ti == 0) return u"Object";
        const GuestAddr name = s.take(8);
        std::u16string result = u"Object";
        if (!hr::failed(vcall(p_, ti, kTypeInfoGetDocumentation, {0xFFFFFFFFull, name, 0, 0, 0}))) {
            const GuestAddr b = static_cast<GuestAddr>(read_ptr(p_, name));
            result = read_bstr(p_, b);
            free_bstr(p_, b);
        }
        (void)vcall(p_, ti, kRelease, {});
        return result;
    }

    [[nodiscard]] const void* identity() const override { return reinterpret_cast<const void*>(static_cast<uintptr_t>(identity_)); }
    [[nodiscard]] bool dispatchless() const override { return !dispatch_; }
    [[nodiscard]] const void* native_kind() const override { return &kGuestKind; }
    [[nodiscard]] u64 native_handle() const override { return punk_; }

    /// IEnumVARIANT behind this object (an IUnknown returned by _NewEnum).
    Enumerator* as_enumerator() override {
        if (!enum_tried_) {
            enum_tried_ = true;
            Scratch s(p_);
            const GuestAddr iid = s.take(16), out = s.take(8);
            write_guid(p_, iid, kIidIEnumVARIANT);
            if (vcall(p_, punk_, kQI, {iid, out}) == hr::S_OK) {
                const GuestAddr e = static_cast<GuestAddr>(read_ptr(p_, out));
                if (e != 0) enum_ = std::make_shared<GuestEnum>(p_, e);
            }
        }
        return enum_.get();
    }

private:
    GuestComPort& p_;
    GuestAddr punk_;
    bool dispatch_;
    GuestAddr identity_{0};
    bool enum_tried_{false};
    std::shared_ptr<GuestEnum> enum_;
};

}  // namespace

void set_guest_com_port(GuestComPort* port) { g_port.store(port); }
GuestComPort* guest_com_port() { return g_port.load(); }

u32 variant_size(const GuestComPort& port) { return port.is_64bit() ? 24u : 16u; }

GuestAddr task_alloc(GuestComPort& port, u32 bytes) {
    const GuestAddr a = static_cast<GuestAddr>(call_export(port, "ole32.dll", "CoTaskMemAlloc", {bytes}));
    if (a != 0) {
        std::vector<Byte> zero(bytes, 0);
        (void)port.memory().write_bytes(a, zero.data(), zero.size());
    }
    return port.is_64bit() ? a : static_cast<GuestAddr>(static_cast<u32>(a));
}

void task_free(GuestComPort& port, GuestAddr at) {
    if (at != 0) (void)call_export(port, "ole32.dll", "CoTaskMemFree", {at});
}

GuestAddr alloc_bstr(GuestComPort& port, std::u16string_view s) {
    Scratch sc(port);
    const GuestAddr src = sc.wstr(s);
    const u64 b = call_export(port, "oleaut32.dll", "SysAllocStringLen", {src, static_cast<u64>(s.size())});
    return static_cast<GuestAddr>(port.is_64bit() ? b : static_cast<u32>(b));
}

std::u16string read_bstr(GuestComPort& port, GuestAddr bstr) {
    if (bstr == 0) return {};
    const u32 bytes = port.memory().read_u32(bstr - 4).value_or(0);
    std::u16string s;
    s.reserve(bytes / 2);
    for (u32 i = 0; i + 1 < bytes + 1 && i < bytes; i += 2)
        s.push_back(static_cast<char16_t>(port.memory().read_u16(bstr + i).value_or(0)));
    return s;
}

void free_bstr(GuestComPort& port, GuestAddr bstr) {
    if (bstr != 0) (void)call_export(port, "oleaut32.dll", "SysFreeString", {bstr});
}

void clear_variant(GuestComPort& port, GuestAddr var) { (void)call_export(port, "oleaut32.dll", "VariantClear", {var}); }

ObjectRef wrap_guest(GuestComPort& port, GuestAddr punk, bool dispatch) {
    if (punk == 0) return nullptr;
    if (auto e = find_export(punk)) {
        // One of ours: the reference the caller handed over is released.
        ObjectRef o = e->obj;
        (void)vcall(port, punk, kRelease, {});
        return o;
    }
    return std::make_shared<GuestObject>(port, punk, dispatch);
}

GuestAddr export_object(GuestComPort& port, const ObjectRef& obj) {
    if (!obj) return 0;
    // A guest object goes back as its own pointer.
    if (obj->native_kind() == &kGuestKind) {
        const GuestAddr p = static_cast<GuestAddr>(obj->native_handle());
        (void)vcall(port, p, kAddRef, {});
        return p;
    }
    ExportTable& t = exports();
    std::lock_guard lock(t.mutex);
    if (auto it = t.by_object.find(obj.get()); it != t.by_object.end()) {
        ++t.objects[it->second].refs;
        return it->second;
    }
    const bool en = obj->as_enumerator() != nullptr && obj->dispatchless();
    GuestAddr& vtbl = en ? t.enum_vtbl : t.dispatch_vtbl;
    const u32 ps = ptr_size(port);
    if (vtbl == 0) {
        static const char* const kDisp[] = {"Vitreo_VbsCom_QueryInterface", "Vitreo_VbsCom_AddRef", "Vitreo_VbsCom_Release",
                                            "Vitreo_VbsCom_GetTypeInfoCount", "Vitreo_VbsCom_GetTypeInfo",
                                            "Vitreo_VbsCom_GetIDsOfNames", "Vitreo_VbsCom_Invoke", "Vitreo_VbsCom_GetDispID",
                                            "Vitreo_VbsCom_InvokeEx", "Vitreo_VbsCom_DeleteMemberByName",
                                            "Vitreo_VbsCom_DeleteMemberByDispID", "Vitreo_VbsCom_GetMemberProperties",
                                            "Vitreo_VbsCom_GetMemberName", "Vitreo_VbsCom_GetNextDispID",
                                            "Vitreo_VbsCom_GetNameSpaceParent"};
        static const char* const kEnum[] = {"Vitreo_VbsCom_QueryInterface", "Vitreo_VbsCom_AddRef", "Vitreo_VbsCom_Release",
                                            "Vitreo_VbsCom_EnumNext", "Vitreo_VbsCom_EnumSkip", "Vitreo_VbsCom_EnumReset",
                                            "Vitreo_VbsCom_EnumClone"};
        const usize count = en ? std::size(kEnum) : std::size(kDisp);
        vtbl = task_alloc(port, static_cast<u32>(count * ps));
        if (vtbl == 0) return 0;
        for (usize i = 0; i < count; ++i) {
            const GuestAddr fn = port.export_address("vbscript.dll", en ? kEnum[i] : kDisp[i]);
            write_ptr(port, vtbl + static_cast<GuestAddr>(i * ps), fn);
        }
    }
    const GuestAddr iface = task_alloc(port, 2 * ps);
    if (iface == 0) return 0;
    write_ptr(port, iface, vtbl);
    t.objects[iface] = Export{obj, 1, en};
    t.by_object[obj.get()] = iface;
    return iface;
}


// ---- VARIANT / SAFEARRAY ---------------------------------------------------------------

namespace {

/// A guest SAFEARRAY as an engine array of VARIANT elements.
Value read_safearray(GuestComPort& p, GuestAddr psa, u16 element_vt) {
    if (psa == 0) return Value::array(std::make_shared<SafeArray>());
    Scratch s(p);
    const u32 dims = static_cast<u32>(call_export(p, "oleaut32.dll", "SafeArrayGetDim", {psa}));
    std::vector<SafeArray::Bound> bounds;
    const GuestAddr lb = s.take(4), ub = s.take(4);
    for (u32 d = 1; d <= dims; ++d) {
        (void)call_export(p, "oleaut32.dll", "SafeArrayGetLBound", {psa, d, lb});
        (void)call_export(p, "oleaut32.dll", "SafeArrayGetUBound", {psa, d, ub});
        const i32 l = static_cast<i32>(p.memory().read_u32(lb).value_or(0));
        const i32 u = static_cast<i32>(p.memory().read_u32(ub).value_or(0));
        bounds.push_back({l, static_cast<u32>(std::max<i64>(0, static_cast<i64>(u) - l + 1))});
    }
    auto arr = SafeArray::make(bounds);
    arr->element_type = element_vt;
    const u32 esize = static_cast<u32>(call_export(p, "oleaut32.dll", "SafeArrayGetElemsize", {psa}));
    const GuestAddr ppv = s.take(8);
    if (static_cast<HRESULT>(static_cast<u32>(call_export(p, "oleaut32.dll", "SafeArrayAccessData", {psa, ppv}))) != hr::S_OK)
        raise(err::ArrayLocked);
    const GuestAddr data = static_cast<GuestAddr>(read_ptr(p, ppv));
    const u32 vs = variant_size(p);
    const GuestAddr tmp = s.take(vs);
    for (usize i = 0; i < arr->data.size(); ++i) {
        const GuestAddr at = data + static_cast<GuestAddr>(i * esize);
        if (element_vt == vt::Variant) {
            arr->data[i] = read_variant(p, at);
            continue;
        }
        // A typed element: read it as a VARIANT of that type.
        std::vector<Byte> zero(vs, 0);
        (void)p.memory().write_bytes(tmp, zero.data(), zero.size());
        (void)p.memory().write_u16(tmp, element_vt);
        std::vector<Byte> raw(esize, 0);
        (void)p.memory().read_bytes(at, raw.data(), raw.size());
        (void)p.memory().write_bytes(tmp + 8, raw.data(), std::min<usize>(raw.size(), vs - 8));
        arr->data[i] = read_variant(p, tmp);
    }
    (void)call_export(p, "oleaut32.dll", "SafeArrayUnaccessData", {psa});
    return Value::array(arr);
}

GuestAddr write_safearray(GuestComPort& p, const SafeArray& a) {
    Scratch s(p);
    const u32 dims = static_cast<u32>(a.dims.size());
    if (dims == 0) {
        // An erased dynamic array: a zero-dimension VARIANT array.
        const GuestAddr psa = s.take(8);
        if (static_cast<HRESULT>(static_cast<u32>(call_export(p, "oleaut32.dll", "SafeArrayAllocDescriptorEx",
                                                              {vt::Variant, 0, psa}))) != hr::S_OK)
            return 0;
        return static_cast<GuestAddr>(read_ptr(p, psa));
    }
    // SafeArrayCreate's bound order: the first SAFEARRAYBOUND is the
    // leftmost dimension; checked against SafeArrayGetUBound(1).
    const GuestAddr bnd = s.take(dims * 8);
    for (u32 d = 0; d < dims; ++d) {
        (void)p.memory().write_u32(bnd + d * 8, a.dims[d].count);
        (void)p.memory().write_u32(bnd + d * 8 + 4, static_cast<u32>(a.dims[d].lbound));
    }
    GuestAddr psa = static_cast<GuestAddr>(call_export(p, "oleaut32.dll", "SafeArrayCreate", {vt::Variant, dims, bnd}));
    if (!p.is_64bit()) psa = static_cast<GuestAddr>(static_cast<u32>(psa));
    if (psa == 0) return 0;
    const GuestAddr ppv = s.take(8);
    if (static_cast<HRESULT>(static_cast<u32>(call_export(p, "oleaut32.dll", "SafeArrayAccessData", {psa, ppv}))) != hr::S_OK)
        return psa;
    const GuestAddr data = static_cast<GuestAddr>(read_ptr(p, ppv));
    const u32 vs = variant_size(p);
    for (usize i = 0; i < a.data.size(); ++i) write_variant(p, a.data[i], data + static_cast<GuestAddr>(i * vs));
    (void)call_export(p, "oleaut32.dll", "SafeArrayUnaccessData", {psa});
    return psa;
}

/// QueryInterface for IDispatch; the AddRef'd result or 0.
GuestAddr query_dispatch(GuestComPort& p, GuestAddr punk) {
    Scratch s(p);
    const GuestAddr iid = s.take(16), out = s.take(8);
    write_guid(p, iid, kIidIDispatch);
    if (vcall(p, punk, kQI, {iid, out}) != hr::S_OK) return 0;
    return static_cast<GuestAddr>(read_ptr(p, out));
}

Value object_value(GuestComPort& p, GuestAddr punk, bool is_dispatch) {
    if (punk == 0) return Value::nothing();
    if (!is_dispatch) {
        if (GuestAddr d = query_dispatch(p, punk)) return Value::object(wrap_guest(p, d, true));
        (void)vcall(p, punk, kAddRef, {});
        Value v;
        v.type = vt::Unknown;
        v.obj = wrap_guest(p, punk, false);
        return v;
    }
    (void)vcall(p, punk, kAddRef, {});
    return Value::object(wrap_guest(p, punk, true));
}

}  // namespace

Value read_variant(GuestComPort& p, GuestAddr var) {
    GuestMemory& m = p.memory();
    const u16 t = m.read_u16(var).value_or(0);
    GuestAddr at = var + 8;
    u16 base = t;
    if ((t & vt::ByRef) != 0) {
        base = static_cast<u16>(t & ~vt::ByRef);
        at = static_cast<GuestAddr>(read_ptr(p, var + 8));
        if (at == 0) return Value::empty();
        if (base == vt::Variant) return read_variant(p, at);
    }
    if ((base & vt::Array) != 0) return read_safearray(p, static_cast<GuestAddr>(read_ptr(p, at)), static_cast<u16>(base & 0x0FFF));
    Value v;
    v.type = base;
    switch (base) {
    case vt::Empty: case vt::Null: break;
    case vt::I2: v.i = static_cast<i16>(m.read_u16(at).value_or(0)); break;
    case vt::I4: case vt::Int: case vt::Error: v.i = static_cast<i32>(m.read_u32(at).value_or(0)); break;
    case vt::UI4: case vt::UInt: v.i = m.read_u32(at).value_or(0); break;
    case vt::UI2: v.i = m.read_u16(at).value_or(0); break;
    case vt::I1: v.i = static_cast<i8>(m.read_u8(at).value_or(0)); break;
    case vt::UI1: v.i = m.read_u8(at).value_or(0); break;
    case vt::I8: case vt::UI8: case vt::CY: v.i = static_cast<i64>(m.read_u64(at).value_or(0)); break;
    case vt::R4: {
        const u32 bits = m.read_u32(at).value_or(0);
        std::memcpy(&v.f, &bits, 4);
        break;
    }
    case vt::R8: case vt::Date: {
        const u64 bits = m.read_u64(at).value_or(0);
        std::memcpy(&v.d, &bits, 8);
        break;
    }
    case vt::Bool: v.i = m.read_u16(at).value_or(0) != 0 ? -1 : 0; break;
    case vt::BStr: v.str = read_bstr(p, static_cast<GuestAddr>(read_ptr(p, at))); break;
    case vt::Dispatch: return object_value(p, static_cast<GuestAddr>(read_ptr(p, at)), true);
    case vt::Unknown: return object_value(p, static_cast<GuestAddr>(read_ptr(p, at)), false);
    case vt::Decimal: {
        const GuestAddr d = (t & vt::ByRef) != 0 ? at : var;
        v.dec.scale = m.read_u8(d + 2).value_or(0);
        v.dec.negative = (m.read_u8(d + 3).value_or(0) & 0x80) != 0;
        v.dec.hi = m.read_u32(d + 4).value_or(0);
        v.dec.lo = m.read_u64(d + 8).value_or(0);
        break;
    }
    default:
        raise(err::UnsupportedType);
    }
    return v;
}

void write_variant(GuestComPort& p, const Value& v, GuestAddr var) {
    GuestMemory& m = p.memory();
    std::vector<Byte> zero(variant_size(p), 0);
    (void)m.write_bytes(var, zero.data(), zero.size());
    if (v.is_array()) {
        (void)m.write_u16(var, static_cast<u16>(vt::Array | vt::Variant));
        write_ptr(p, var + 8, v.arr ? write_safearray(p, *v.arr) : 0);
        return;
    }
    (void)m.write_u16(var, v.type);
    const GuestAddr at = var + 8;
    switch (v.type) {
    case vt::Empty: case vt::Null: break;
    case vt::I2: case vt::UI2: (void)m.write_u16(at, static_cast<u16>(v.i)); break;
    case vt::I4: case vt::UI4: case vt::Int: case vt::UInt: case vt::Error: (void)m.write_u32(at, static_cast<u32>(v.i)); break;
    case vt::I1: case vt::UI1: (void)m.write_u8(at, static_cast<u8>(v.i)); break;
    case vt::I8: case vt::UI8: case vt::CY: (void)m.write_u64(at, static_cast<u64>(v.i)); break;
    case vt::R4: {
        u32 bits;
        std::memcpy(&bits, &v.f, 4);
        (void)m.write_u32(at, bits);
        break;
    }
    case vt::R8: case vt::Date: {
        u64 bits;
        std::memcpy(&bits, &v.d, 8);
        (void)m.write_u64(at, bits);
        break;
    }
    case vt::Bool: (void)m.write_u16(at, v.i != 0 ? 0xFFFF : 0); break;
    case vt::BStr: write_ptr(p, at, alloc_bstr(p, v.str)); break;
    case vt::Dispatch: case vt::Unknown: write_ptr(p, at, v.obj ? export_object(p, v.obj) : 0); break;
    case vt::Decimal:
        (void)m.write_u8(var + 2, v.dec.scale);
        (void)m.write_u8(var + 3, v.dec.negative ? 0x80 : 0);
        (void)m.write_u32(var + 4, v.dec.hi);
        (void)m.write_u64(var + 8, v.dec.lo);
        break;
    default:
        (void)m.write_u16(var, vt::Empty);
        break;
    }
}

// ---- thunks of exported objects -------------------------------------------------------

namespace {

/// DISPPARAMS as engine arguments (source order); byref slots remembered.
struct InArgs {
    std::vector<Value> values;
    std::vector<GuestAddr> byref;  ///< the VARIANT a VT_BYREF argument points to (0: by value)
    std::vector<u16> byref_vt;
    Args args;
};

HRESULT read_dispparams(GuestComPort& p, GuestAddr dp, u16 flags, InArgs& in) {
    if (dp == 0) return hr::S_OK;
    const u32 ps = ptr_size(p);
    const GuestAddr rg = static_cast<GuestAddr>(read_ptr(p, dp));
    const GuestAddr named = static_cast<GuestAddr>(read_ptr(p, dp + ps));
    const u32 count = p.memory().read_u32(dp + 2 * ps).value_or(0);
    const u32 nnamed = p.memory().read_u32(dp + 2 * ps + 4).value_or(0);
    const bool put = (flags & (DISPATCH_PROPERTYPUT | DISPATCH_PROPERTYPUTREF)) != 0;
    if (nnamed > 1 || (nnamed == 1 && (!put || static_cast<i32>(p.memory().read_u32(named).value_or(0)) != DISPID_PROPERTYPUT)))
        return hr::DISP_E_NONAMEDARGS;
    const u32 vs = variant_size(p);
    in.values.reserve(count);
    for (u32 i = 0; i < count; ++i) {
        // rgvarg[0] is the last argument (or the put value, a named one).
        const u32 slot = nnamed == 1 ? (i == count - 1 ? 0 : count - 1 - i) : count - 1 - i;
        const GuestAddr var = rg + slot * vs;
        const u16 t = p.memory().read_u16(var).value_or(0);
        in.values.push_back(read_variant(p, var));
        if ((t & vt::ByRef) != 0) {
            in.byref.push_back(static_cast<GuestAddr>(read_ptr(p, var + 8)));
            in.byref_vt.push_back(static_cast<u16>(t & ~vt::ByRef));
        } else {
            in.byref.push_back(0);
            in.byref_vt.push_back(0);
        }
    }
    for (usize i = 0; i < in.values.size(); ++i) {
        in.args.values.push_back(&in.values[i]);
        in.args.byref.push_back(in.byref[i] != 0);
    }
    return hr::S_OK;
}

void write_back(GuestComPort& p, InArgs& in) {
    for (usize i = 0; i < in.values.size(); ++i) {
        if (in.byref[i] == 0) continue;
        if (in.byref_vt[i] == vt::Variant) {
            clear_variant(p, in.byref[i]);
            write_variant(p, in.values[i], in.byref[i]);
        }
        // Typed by-reference arguments keep their type: only VARIANT* is
        // written back (the engine never changes a typed slot's type).
    }
}

void fill_excepinfo(GuestComPort& p, GuestAddr exc, const ExcepInfo& e) {
    if (exc == 0) return;
    const bool x64 = p.is_64bit();
    std::vector<Byte> zero(x64 ? 64 : 32, 0);
    (void)p.memory().write_bytes(exc, zero.data(), zero.size());
    (void)p.memory().write_u16(exc, e.code);
    write_ptr(p, exc + (x64 ? 8 : 4), e.source.empty() ? 0 : alloc_bstr(p, e.source));
    write_ptr(p, exc + (x64 ? 16 : 8), e.description.empty() ? 0 : alloc_bstr(p, e.description));
    write_ptr(p, exc + (x64 ? 24 : 12), e.help_file.empty() ? 0 : alloc_bstr(p, e.help_file));
    (void)p.memory().write_u32(exc + (x64 ? 32 : 16), e.help_context);
    (void)p.memory().write_u32(exc + (x64 ? 56 : 28), static_cast<u32>(e.scode));
}

std::shared_ptr<Export> self(Marshaler& m) { return find_export(m.arg_ptr(0)); }

HRESULT do_invoke(GuestComPort& p, const ObjectRef& obj, i32 dispid, u16 flags, GuestAddr dp, GuestAddr res, GuestAddr exc) {
    try {
        InArgs in;
        const HRESULT h = read_dispparams(p, dp, flags, in);
        if (hr::failed(h)) return h;
        Value out;
        ExcepInfo ex;
        const HRESULT r = obj->invoke(dispid, flags, in.args, &out, ex);
        write_back(p, in);
        if (r == hr::DISP_E_EXCEPTION) {
            fill_excepinfo(p, exc, ex);
            return r;
        }
        if (hr::failed(r)) return r;
        if (res != 0) write_variant(p, out, res);
        return r;
    } catch (ScriptError& e) {
        ExcepInfo ex;
        (void)excep_from(e, ex);
        fill_excepinfo(p, exc, ex);
        return hr::DISP_E_EXCEPTION;
    } catch (...) {
        return hr::E_UNEXPECTED;
    }
}

u32 t_query_interface(Marshaler& m) {
    GuestComPort* p = guest_com_port();
    auto e = self(m);
    const GuestAddr out = m.arg_ptr(2);
    if (p == nullptr || !e) return static_cast<u32>(hr::E_UNEXPECTED);
    if (out == 0) return static_cast<u32>(hr::E_POINTER);
    const Guid iid = read_guid(p->memory(), m.arg_ptr(1));
    const bool ok = iid == kIidIUnknown || (e->enumerator ? iid == kIidIEnumVARIANT : (iid == kIidIDispatch || iid == kIidIDispatchEx));
    if (!ok) {
        write_ptr(*p, out, 0);
        return static_cast<u32>(hr::E_NOINTERFACE);
    }
    ExportTable& t = exports();
    {
        std::lock_guard lock(t.mutex);
        ++t.objects[m.arg_ptr(0)].refs;
    }
    write_ptr(*p, out, m.arg_ptr(0));
    return 0;
}

u32 t_add_ref(Marshaler& m) {
    ExportTable& t = exports();
    std::lock_guard lock(t.mutex);
    auto it = t.objects.find(m.arg_ptr(0));
    if (it == t.objects.end()) return 0;
    return ++it->second.refs;
}

u32 t_release(Marshaler& m) {
    GuestComPort* p = guest_com_port();
    ObjectRef dropped;
    u32 left = 0;
    {
        ExportTable& t = exports();
        std::lock_guard lock(t.mutex);
        auto it = t.objects.find(m.arg_ptr(0));
        if (it == t.objects.end()) return 0;
        left = --it->second.refs;
        if (left == 0) {
            dropped = std::move(it->second.obj);
            t.by_object.erase(dropped.get());
            t.objects.erase(it);
        }
    }
    if (left == 0) {
        if (p != nullptr) task_free(*p, m.arg_ptr(0));
        try {
            dropped.reset();  // may run Class_Terminate
        } catch (...) {
        }
    }
    return left;
}

u32 t_get_type_info_count(Marshaler& m) {
    GuestComPort* p = guest_com_port();
    if (p == nullptr) return static_cast<u32>(hr::E_UNEXPECTED);
    if (m.arg_ptr(1) == 0) return static_cast<u32>(hr::E_POINTER);
    (void)p->memory().write_u32(m.arg_ptr(1), 0);  // no type information
    return 0;
}

u32 t_get_type_info(Marshaler& m) {
    GuestComPort* p = guest_com_port();
    if (p != nullptr && m.arg_ptr(3) != 0) write_ptr(*p, m.arg_ptr(3), 0);
    return static_cast<u32>(hr::DISP_E_BADINDEX);
}

u32 t_get_ids_of_names(Marshaler& m) {
    // (this, riid, rgszNames, cNames, lcid, rgDispId)
    GuestComPort* p = guest_com_port();
    auto e = self(m);
    if (p == nullptr || !e) return static_cast<u32>(hr::E_UNEXPECTED);
    const GuestAddr names = m.arg_ptr(2);
    const u32 count = m.arg32(3);
    const GuestAddr ids = m.arg_ptr(5);
    if (names == 0 || ids == 0) return static_cast<u32>(hr::E_POINTER);
    HRESULT result = hr::S_OK;
    for (u32 i = 0; i < count; ++i) {
        const GuestAddr s = static_cast<GuestAddr>(read_ptr(*p, names + i * ptr_size(*p)));
        std::u16string name;
        for (u32 k = 0; s != 0 && k < 4096; ++k) {
            const u16 c = p->memory().read_u16(s + k * 2).value_or(0);
            if (c == 0) break;
            name.push_back(static_cast<char16_t>(c));
        }
        i32 id = DISPID_UNKNOWN;
        if (i == 0) {
            try {
                if (hr::failed(e->obj->get_dispid(name, id))) id = DISPID_UNKNOWN;
            } catch (...) {
                id = DISPID_UNKNOWN;
            }
        }
        if (id == DISPID_UNKNOWN) result = hr::DISP_E_UNKNOWNNAME;
        (void)p->memory().write_u32(ids + i * 4, static_cast<u32>(id));
    }
    return static_cast<u32>(result);
}

u32 t_invoke(Marshaler& m) {
    // (this, dispid, riid, lcid, wFlags, pDispParams, pVarResult, pExcepInfo, puArgErr)
    GuestComPort* p = guest_com_port();
    auto e = self(m);
    if (p == nullptr || !e) return static_cast<u32>(hr::E_UNEXPECTED);
    return static_cast<u32>(do_invoke(*p, e->obj, static_cast<i32>(m.arg32(1)), static_cast<u16>(m.arg32(4)), m.arg_ptr(5),
                                      m.arg_ptr(6), m.arg_ptr(7)));
}

u32 t_get_disp_id(Marshaler& m) {
    // (this, BSTR bstrName, DWORD grfdex, DISPID* pid)
    GuestComPort* p = guest_com_port();
    auto e = self(m);
    if (p == nullptr || !e) return static_cast<u32>(hr::E_UNEXPECTED);
    if (m.arg_ptr(3) == 0) return static_cast<u32>(hr::E_POINTER);
    const std::u16string name = read_bstr(*p, m.arg_ptr(1));
    i32 id = DISPID_UNKNOWN;
    HRESULT h;
    try {
        h = e->obj->get_dispid(name, id);
    } catch (...) {
        h = hr::DISP_E_UNKNOWNNAME;
    }
    (void)p->memory().write_u32(m.arg_ptr(3), static_cast<u32>(hr::failed(h) ? DISPID_UNKNOWN : id));
    return static_cast<u32>(hr::failed(h) ? hr::DISP_E_UNKNOWNNAME : hr::S_OK);
}

u32 t_invoke_ex(Marshaler& m) {
    // (this, DISPID id, LCID lcid, WORD wFlags, DISPPARAMS* pdp, VARIANT* pvarRes, EXCEPINFO* pei, IServiceProvider*)
    GuestComPort* p = guest_com_port();
    auto e = self(m);
    if (p == nullptr || !e) return static_cast<u32>(hr::E_UNEXPECTED);
    return static_cast<u32>(do_invoke(*p, e->obj, static_cast<i32>(m.arg32(1)), static_cast<u16>(m.arg32(3)), m.arg_ptr(4),
                                      m.arg_ptr(5), m.arg_ptr(6)));
}

u32 t_not_impl(Marshaler&) { return static_cast<u32>(hr::E_NOTIMPL); }
u32 t_s_false(Marshaler&) { return static_cast<u32>(hr::S_FALSE); }

u32 t_enum_next(Marshaler& m) {
    // (this, ULONG celt, VARIANT* rgVar, ULONG* pCeltFetched)
    GuestComPort* p = guest_com_port();
    auto e = self(m);
    if (p == nullptr || !e) return static_cast<u32>(hr::E_UNEXPECTED);
    Enumerator* en = e->obj->as_enumerator();
    const u32 celt = m.arg32(1);
    const GuestAddr rg = m.arg_ptr(2);
    u32 got = 0;
    try {
        for (; got < celt; ++got) {
            Value v;
            const HRESULT h = en->next(v);
            if (h != hr::S_OK) break;
            write_variant(*p, v, rg + got * variant_size(*p));
        }
    } catch (...) {
        if (m.arg_ptr(3) != 0) (void)p->memory().write_u32(m.arg_ptr(3), got);
        return static_cast<u32>(hr::E_FAIL);
    }
    if (m.arg_ptr(3) != 0) (void)p->memory().write_u32(m.arg_ptr(3), got);
    return got == celt ? 0u : 1u;
}

u32 t_enum_skip(Marshaler& m) {
    auto e = self(m);
    if (!e) return static_cast<u32>(hr::E_UNEXPECTED);
    Enumerator* en = e->obj->as_enumerator();
    const u32 celt = m.arg32(1);
    for (u32 i = 0; i < celt; ++i) {
        Value v;
        if (en->next(v) != hr::S_OK) return 1;
    }
    return 0;
}

// ---- class factories -----------------------------------------------------------------

struct Factory {
    std::function<ObjectRef()> create;
    u32 refs{1};
    std::function<GuestAddr()> create_raw;
};
std::mutex g_factory_mutex;
std::map<GuestAddr, Factory> g_factories;
GuestAddr g_factory_vtbl = 0;

u32 cf_query_interface(Marshaler& m) {
    GuestComPort* p = guest_com_port();
    const GuestAddr out = m.arg_ptr(2);
    if (p == nullptr || out == 0) return static_cast<u32>(hr::E_POINTER);
    const Guid iid = read_guid(p->memory(), m.arg_ptr(1));
    std::lock_guard lock(g_factory_mutex);
    auto it = g_factories.find(m.arg_ptr(0));
    if (it == g_factories.end() || !(iid == kIidIUnknown || iid == kIidIClassFactory)) {
        write_ptr(*p, out, 0);
        return static_cast<u32>(hr::E_NOINTERFACE);
    }
    ++it->second.refs;
    write_ptr(*p, out, m.arg_ptr(0));
    return 0;
}
u32 cf_add_ref(Marshaler& m) {
    std::lock_guard lock(g_factory_mutex);
    auto it = g_factories.find(m.arg_ptr(0));
    return it == g_factories.end() ? 0 : ++it->second.refs;
}
u32 cf_release(Marshaler& m) {
    GuestComPort* p = guest_com_port();
    u32 left = 0;
    {
        std::lock_guard lock(g_factory_mutex);
        auto it = g_factories.find(m.arg_ptr(0));
        if (it == g_factories.end()) return 0;
        left = --it->second.refs;
        if (left == 0) g_factories.erase(it);
    }
    if (left == 0 && p != nullptr) task_free(*p, m.arg_ptr(0));
    return left;
}
u32 cf_create_instance(Marshaler& m) {
    // (this, IUnknown* outer, REFIID riid, void** ppv)
    GuestComPort* p = guest_com_port();
    const GuestAddr ppv = m.arg_ptr(3);
    if (p == nullptr || ppv == 0) return static_cast<u32>(hr::E_POINTER);
    write_ptr(*p, ppv, 0);
    if (m.arg_ptr(1) != 0) return static_cast<u32>(hr::CLASS_E_NOAGGREGATION);
    std::function<ObjectRef()> create;
    std::function<GuestAddr()> create_raw;
    {
        std::lock_guard lock(g_factory_mutex);
        auto it = g_factories.find(m.arg_ptr(0));
        if (it == g_factories.end()) return static_cast<u32>(hr::E_UNEXPECTED);
        create = it->second.create;
        create_raw = it->second.create_raw;
    }
    if (create_raw) {
        GuestAddr unk = 0;
        try {
            unk = create_raw();
        } catch (...) {
            unk = 0;
        }
        if (unk == 0) return static_cast<u32>(hr::E_OUTOFMEMORY);
        const HRESULT h = static_cast<HRESULT>(static_cast<u32>(p->call(method(*p, unk, kQI), {unk, m.arg_ptr(2), ppv})));
        (void)vcall(*p, unk, kRelease, {});
        return static_cast<u32>(h);
    }
    ObjectRef obj;
    try {
        obj = create();
    } catch (...) {
        return static_cast<u32>(hr::E_OUTOFMEMORY);
    }
    if (!obj) return static_cast<u32>(hr::E_OUTOFMEMORY);
    const GuestAddr iface = export_object(*p, obj);
    if (iface == 0) return static_cast<u32>(hr::E_OUTOFMEMORY);
    // QueryInterface for riid through the exported object's own rules.
    const GuestAddr qi = method(*p, iface, kQI);
    const HRESULT h = static_cast<HRESULT>(static_cast<u32>(p->call(qi, {iface, m.arg_ptr(2), ppv})));
    (void)vcall(*p, iface, kRelease, {});
    return static_cast<u32>(h);
}
u32 cf_lock_server(Marshaler&) { return 0; }

}  // namespace

GuestAddr export_class_factory(GuestComPort& port, std::function<ObjectRef()> create) {
    const u32 ps = ptr_size(port);
    std::lock_guard lock(g_factory_mutex);
    if (g_factory_vtbl == 0) {
        static const char* const kSlots[] = {"Vitreo_VbsCom_CF_QueryInterface", "Vitreo_VbsCom_CF_AddRef",
                                             "Vitreo_VbsCom_CF_Release", "Vitreo_VbsCom_CF_CreateInstance",
                                             "Vitreo_VbsCom_CF_LockServer"};
        g_factory_vtbl = task_alloc(port, static_cast<u32>(std::size(kSlots) * ps));
        if (g_factory_vtbl == 0) return 0;
        for (usize i = 0; i < std::size(kSlots); ++i)
            write_ptr(port, g_factory_vtbl + static_cast<GuestAddr>(i * ps), port.export_address("vbscript.dll", kSlots[i]));
    }
    const GuestAddr iface = task_alloc(port, 2 * ps);
    if (iface == 0) return 0;
    write_ptr(port, iface, g_factory_vtbl);
    g_factories[iface] = Factory{std::move(create), 1};
    return iface;
}

GuestAddr export_raw_class_factory(GuestComPort& port, std::function<GuestAddr()> create) {
    const GuestAddr f = export_class_factory(port, nullptr);
    if (f == 0) return 0;
    std::lock_guard lock(g_factory_mutex);
    g_factories[f].create_raw = std::move(create);
    return f;
}

HRESULT get_class_object(GuestComPort& port, GuestAddr rclsid, GuestAddr riid, GuestAddr ppv,
                         const std::vector<std::pair<Guid, std::function<ObjectRef()>>>& factories) {
    if (ppv == 0) return hr::E_POINTER;
    write_ptr(port, ppv, 0);
    const Guid clsid = read_guid(port.memory(), rclsid);
    const Guid iid = read_guid(port.memory(), riid);
    for (const auto& [id, create] : factories) {
        if (!(id == clsid)) continue;
        if (!(iid == kIidIUnknown || iid == kIidIClassFactory)) return hr::E_NOINTERFACE;
        const GuestAddr f = export_class_factory(port, create);
        if (f == 0) return hr::E_OUTOFMEMORY;
        write_ptr(port, ppv, f);
        return hr::S_OK;
    }
    return static_cast<HRESULT>(0x80040111u);  // CLASS_E_CLASSNOTAVAILABLE
}

const std::vector<ThunkExport>& com_thunk_exports() {
    // stdcall bytes: 4 per pointer/DWORD argument, `this` included.
    static const std::vector<ThunkExport> list = {
        {"Vitreo_VbsCom_QueryInterface", 12, t_query_interface},
        {"Vitreo_VbsCom_AddRef", 4, t_add_ref},
        {"Vitreo_VbsCom_Release", 4, t_release},
        {"Vitreo_VbsCom_GetTypeInfoCount", 8, t_get_type_info_count},
        {"Vitreo_VbsCom_GetTypeInfo", 16, t_get_type_info},
        {"Vitreo_VbsCom_GetIDsOfNames", 24, t_get_ids_of_names},
        {"Vitreo_VbsCom_Invoke", 36, t_invoke},
        {"Vitreo_VbsCom_GetDispID", 16, t_get_disp_id},
        {"Vitreo_VbsCom_InvokeEx", 32, t_invoke_ex},
        {"Vitreo_VbsCom_DeleteMemberByName", 12, t_s_false},
        {"Vitreo_VbsCom_DeleteMemberByDispID", 8, t_s_false},
        {"Vitreo_VbsCom_GetMemberProperties", 16, t_not_impl},
        {"Vitreo_VbsCom_GetMemberName", 12, t_not_impl},
        {"Vitreo_VbsCom_GetNextDispID", 16, t_not_impl},
        {"Vitreo_VbsCom_GetNameSpaceParent", 8, t_not_impl},
        {"Vitreo_VbsCom_EnumNext", 16, t_enum_next},
        {"Vitreo_VbsCom_EnumSkip", 8, t_enum_skip},
        {"Vitreo_VbsCom_EnumReset", 4, t_not_impl},
        {"Vitreo_VbsCom_EnumClone", 8, t_not_impl},
        {"Vitreo_VbsCom_CF_QueryInterface", 12, cf_query_interface},
        {"Vitreo_VbsCom_CF_AddRef", 4, cf_add_ref},
        {"Vitreo_VbsCom_CF_Release", 4, cf_release},
        {"Vitreo_VbsCom_CF_CreateInstance", 16, cf_create_instance},
        {"Vitreo_VbsCom_CF_LockServer", 8, cf_lock_server},
    };
    return list;
}

// ---- GuestEngineHost ---------------------------------------------------------------

GuestEngineHost::GuestEngineHost(GuestComPort& port, std::function<u64()> owner_window, std::u16string default_title)
    : port_(port), owner_(std::move(owner_window)), title_(std::move(default_title)) {}

namespace {

/// COM on the calling thread (the script host's apartment).
void ensure_com(GuestComPort& p) {
    thread_local bool done = false;
    if (done) return;
    done = true;
    // COINIT_APARTMENTTHREADED; RPC_E_CHANGED_MODE / S_FALSE are fine.
    (void)call_export(p, "ole32.dll", "CoInitializeEx", {0, 2});
}

}  // namespace

HRESULT GuestEngineHost::create_object(const std::u16string& progid, const std::u16string& server, Value& out) {
    try {
        ensure_com(port_);
        if (!server.empty()) {
            // CoCreateInstanceEx with COSERVERINFO: no DCOM in Vitreo.
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED vbscript!CreateObject: remote server \"%s\"\n",
                         to_utf8(server).c_str());
            return static_cast<HRESULT>(0x800706BAu);  // RPC_S_SERVER_UNAVAILABLE: error 462
        }
        Scratch s(port_);
        const GuestAddr name = s.wstr(progid);
        const GuestAddr clsid = s.take(16);
        HRESULT h = static_cast<HRESULT>(static_cast<u32>(call_export(port_, "ole32.dll", "CLSIDFromProgID", {name, clsid})));
        if (hr::failed(h)) return h;
        const GuestAddr iid = s.take(16);
        write_guid(port_, iid, kIidIDispatch);
        const GuestAddr out_ptr = s.take(8);
        constexpr u32 kClsctxServer = 0x15;  // INPROC_SERVER | LOCAL_SERVER | REMOTE_SERVER
        h = static_cast<HRESULT>(static_cast<u32>(
            call_export(port_, "ole32.dll", "CoCreateInstance", {clsid, 0, kClsctxServer, iid, out_ptr})));
        if (hr::failed(h)) return h;
        const GuestAddr obj = static_cast<GuestAddr>(read_ptr(port_, out_ptr));
        out = Value::object(wrap_guest(port_, obj, true));
        return hr::S_OK;
    } catch (ScriptError&) {
        return hr::E_OUTOFMEMORY;
    }
}

HRESULT GuestEngineHost::get_object(const std::u16string* path, const std::u16string* progid, Value& out) {
    try {
        ensure_com(port_);
        Scratch s(port_);
        const GuestAddr iid = s.take(16);
        write_guid(port_, iid, kIidIDispatch);
        const GuestAddr out_ptr = s.take(8);
        if (path != nullptr && !path->empty() && progid == nullptr) {
            const HRESULT h = static_cast<HRESULT>(static_cast<u32>(
                call_export(port_, "ole32.dll", "CoGetObject", {s.wstr(*path), 0, iid, out_ptr})));
            if (hr::failed(h)) return h;
            out = Value::object(wrap_guest(port_, static_cast<GuestAddr>(read_ptr(port_, out_ptr)), true));
            return hr::S_OK;
        }
        if (progid != nullptr && (path == nullptr || path->empty())) {
            const GuestAddr clsid = s.take(16);
            HRESULT h = static_cast<HRESULT>(
                static_cast<u32>(call_export(port_, "ole32.dll", "CLSIDFromProgID", {s.wstr(*progid), clsid})));
            if (hr::failed(h)) return h;
            const GuestAddr punk = s.take(8);
            h = static_cast<HRESULT>(static_cast<u32>(call_export(port_, "oleaut32.dll", "GetActiveObject", {clsid, 0, punk})));
            if (hr::failed(h)) return h;
            const GuestAddr unk = static_cast<GuestAddr>(read_ptr(port_, punk));
            const GuestAddr disp = query_dispatch(port_, unk);
            (void)vcall(port_, unk, kRelease, {});
            if (disp == 0) return hr::E_NOINTERFACE;
            out = Value::object(wrap_guest(port_, disp, true));
            return hr::S_OK;
        }
        if (progid == nullptr) return hr::MK_E_SYNTAX;
        // GetObject(path, class): a new object that loads the file
        // (IPersistFile::Load).
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED vbscript!GetObject: file path with a class name\n");
        return hr::E_NOTIMPL;
    } catch (ScriptError&) {
        return hr::E_OUTOFMEMORY;
    }
}

HRESULT GuestEngineHost::message_box(const std::u16string& prompt, i32 buttons, const std::u16string& title, i32& result) {
    try {
        Scratch s(port_);
        const u64 owner = owner_ ? owner_() : 0;
        const GuestAddr text = s.wstr(prompt);
        const GuestAddr cap = s.wstr(title.empty() ? title_ : title);
        const u64 r = call_export(port_, "user32.dll", "MessageBoxW", {owner, text, cap, static_cast<u32>(buttons)});
        if (r == 0) return hr::E_FAIL;
        result = static_cast<i32>(r);
        return hr::S_OK;
    } catch (ScriptError&) {
        return hr::E_OUTOFMEMORY;
    }
}

HRESULT GuestEngineHost::input_box(const std::u16string&, const std::u16string&, const std::u16string&,
                                   std::optional<std::u16string>&) {
    // vbscript.dll builds InputBox from its own dialog resource.
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED vbscript!InputBox: the input dialog\n");
    return hr::E_NOTIMPL;
}

}  // namespace vitreo::winapi::vbscript
