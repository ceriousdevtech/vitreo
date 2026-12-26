// SPDX-License-Identifier: LGPL-2.1-only
/// @file combase_paramiid.cpp
/// @brief RoGetParameterizedTypeInstanceIID (see the header).

#include "winapi/com/combase/combase_paramiid.hpp"

#include "winapi/core/marshaler.hpp"
#include "winapi/core/thunk_registry.hpp"

#include <CommonCrypto/CommonDigest.h>

#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>

namespace vitreo::winapi::paramiid {

namespace {

// RFC 4122 network-order bytes of 11f47ad5-7b73-42c0-abae-878b1e16adee.
constexpr u8 kNamespace[16] = {0x11, 0xf4, 0x7a, 0xd5, 0x7b, 0x73, 0x42, 0xc0,
                               0xab, 0xae, 0x87, 0x8b, 0x1e, 0x16, 0xad, 0xee};

class Builder {
public:
    Builder(const std::vector<Name>& names, const Locate& locate) : names_(names), locate_(locate) {}

    u32 run(Result& r) {
        if (names_.empty()) return kE_UNEXPECTED;
        u32 hr = element(pos_, names_, r.signature);
        if (hr != kS_OK) return hr;
        if (pos_ != names_.size()) return kE_INVALIDARG;
        return kS_OK;
    }

private:
    /// The signature of the type that starts at @p list[pos].
    u32 element(usize& pos, const std::vector<Name>& list, std::string& out) {
        if (pos >= list.size()) return kE_INVALIDARG;
        const Name& name = list[pos++];
        if (const auto base = base_signature(name.text)) {
            out += *base;
            return kS_OK;
        }
        Record rec;
        const u32 hr = locate_(name, rec);
        if (static_cast<i32>(hr) < 0) return hr;
        if (rec.calls != 1) return kE_INVALIDARG;
        switch (rec.kind) {
        case Record::Kind::Interface:
            out += guid_text(rec.guid);
            return kS_OK;
        case Record::Kind::Delegate:
            out += "delegate(" + guid_text(rec.guid) + ")";
            return kS_OK;
        case Record::Kind::InterfaceGroupSimple:
        case Record::Kind::RuntimeClassSimple: {
            out += rec.kind == Record::Kind::InterfaceGroupSimple ? "ig(" : "rc(";
            out += rec.name + ";";
            if (rec.has_guid) {
                out += guid_text(rec.guid);
            } else {
                const std::vector<Name> one{rec.default_name};
                usize p = 0;
                if (const u32 e = element(p, one, out); e != kS_OK) return e;
            }
            out += ")";
            return kS_OK;
        }
        case Record::Kind::InterfaceGroupParameterized:
        case Record::Kind::RuntimeClassParameterized: {
            out += rec.kind == Record::Kind::InterfaceGroupParameterized ? "ig(" : "rc(";
            out += rec.name + ";";
            usize p = 0;
            if (const u32 e = element(p, rec.elements, out); e != kS_OK) return e;
            if (p != rec.elements.size()) return kE_INVALIDARG;
            out += ")";
            return kS_OK;
        }
        case Record::Kind::Struct: {
            out += "struct(" + rec.name;
            for (const Name& field : rec.elements) {
                out += ";";
                const std::vector<Name> one{field};
                usize p = 0;
                if (const u32 e = element(p, one, out); e != kS_OK) return e;
            }
            out += ")";
            return kS_OK;
        }
        case Record::Kind::Enum: {
            out += "enum(" + rec.name + ";";
            usize p = 0;
            if (const u32 e = element(p, rec.elements, out); e != kS_OK) return e;
            out += ")";
            return kS_OK;
        }
        case Record::Kind::ParameterizedInterface:
        case Record::Kind::ParameterizedDelegate: {
            out += "pinterface(" + guid_text(rec.guid);
            for (u32 i = 0; i < rec.num_args; ++i) {
                out += ";";
                if (const u32 e = element(pos, list, out); e != kS_OK) return e;
            }
            out += ")";
            return kS_OK;
        }
        case Record::Kind::None:
            break;
        }
        return kE_INVALIDARG;
    }

    const std::vector<Name>& names_;
    const Locate& locate_;
    usize pos_ = 0;
};

// ---------------------------------------------------------------------------
// Guest bindings
// ---------------------------------------------------------------------------

thread_local Record* t_record = nullptr;

constexpr const char* kBuilderMethods[10] = {
    "_Combase_RoMetaDataBuilder_SetWinRtInterface",
    "_Combase_RoMetaDataBuilder_SetDelegate",
    "_Combase_RoMetaDataBuilder_SetInterfaceGroupSimpleDefault",
    "_Combase_RoMetaDataBuilder_SetInterfaceGroupParameterizedDefault",
    "_Combase_RoMetaDataBuilder_SetRuntimeClassSimpleDefault",
    "_Combase_RoMetaDataBuilder_SetRuntimeClassParameterizedDefault",
    "_Combase_RoMetaDataBuilder_SetStruct",
    "_Combase_RoMetaDataBuilder_SetEnum",
    "_Combase_RoMetaDataBuilder_SetParameterizedInterface",
    "_Combase_RoMetaDataBuilder_SetParameterizedDelegate",
};

struct State {
    GuestServices services;
    std::mutex mutex;
    std::array<u64, 2> builder{};   // guest builder object per bitness (0 = x86)
};

u64 read_ptr(Marshaler& m, u64 at) {
    if (m.cpu_is_64bit()) return m.memory().read_u64(at).value_or(0);
    return m.memory().read_u32(at).value_or(0);
}

std::optional<Name> read_name(Marshaler& m, u64 ptr) {
    if (ptr == 0) return std::nullopt;
    auto text = m.read_wide_string(static_cast<GuestAddr>(ptr), 32768);
    if (text.is_err()) return std::nullopt;
    return Name{ptr, std::move(text).value()};
}

/// A GUID passed by value: x64 passes a pointer to a copy, x86 its four
/// DWORDs on the stack. @p index is its first argument slot.
std::array<u8, 16> read_guid_arg(Marshaler& m, usize index) {
    std::array<u8, 16> g{};
    if (m.cpu_is_64bit()) {
        const GuestAddr at = m.arg_ptr(index);
        for (usize i = 0; i < 16; ++i) g[i] = m.memory().read_u8(at + i).value_or(0);
    } else {
        for (usize k = 0; k < 4; ++k) {
            const u32 d = static_cast<u32>(m.arg(index + k));
            std::memcpy(g.data() + k * 4, &d, 4);
        }
    }
    return g;
}

/// Every builder method: the record of the Locate in progress.
Record* begin_set(Marshaler& m) {
    Record* r = t_record;
    if (r == nullptr) {
        m.set_return(kE_UNEXPECTED);
        return nullptr;
    }
    if (++r->calls > 1) {
        m.set_return(kE_INVALIDARG);
        return nullptr;
    }
    return r;
}

std::vector<Name> read_names(Marshaler& m, u64 array, u32 count, bool& ok) {
    std::vector<Name> out;
    ok = array != 0 || count == 0;
    const u64 step = m.cpu_is_64bit() ? 8 : 4;
    for (u32 i = 0; ok && i < count; ++i) {
        auto n = read_name(m, read_ptr(m, array + i * step));
        if (!n) ok = false;
        else out.push_back(std::move(*n));
    }
    return out;
}

u64 builder_object(State& s, bool is64) {
    std::lock_guard lock(s.mutex);
    u64& obj = s.builder[is64 ? 1 : 0];
    if (obj != 0) return obj;
    const u64 ps = is64 ? 8 : 4;
    const u64 block = s.services.alloc(ps + 10 * ps);
    if (block == 0) return 0;
    obj = block;
    return obj;
}

}  // namespace

std::string guid_text(const std::array<u8, 16>& g) {
    u32 d1;
    u16 d2, d3;
    std::memcpy(&d1, g.data(), 4);
    std::memcpy(&d2, g.data() + 4, 2);
    std::memcpy(&d3, g.data() + 6, 2);
    char buf[40];
    std::snprintf(buf, sizeof buf, "{%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}", d1, d2, d3, g[8], g[9],
                  g[10], g[11], g[12], g[13], g[14], g[15]);
    return buf;
}

std::optional<std::string> base_signature(const std::string& n) {
    static const std::pair<const char*, const char*> kTable[] = {
        {"UInt8", "u1"},   {"Int16", "i2"},   {"UInt16", "u2"},  {"Int32", "i4"},     {"UInt32", "u4"},
        {"Int64", "i8"},   {"UInt64", "u8"},  {"Single", "f4"},  {"Double", "f8"},    {"Boolean", "b1"},
        {"Char16", "c2"},  {"String", "string"}, {"Guid", "g16"}, {"Object", "cinterface(IInspectable)"},
    };
    for (const auto& [name, sig] : kTable)
        if (n == name) return std::string(sig);
    return std::nullopt;
}

std::array<u8, 16> signature_iid(const std::string& signature) {
    CC_SHA1_CTX ctx;
    CC_SHA1_Init(&ctx);
    CC_SHA1_Update(&ctx, kNamespace, sizeof kNamespace);
    CC_SHA1_Update(&ctx, signature.data(), static_cast<CC_LONG>(signature.size()));
    u8 digest[CC_SHA1_DIGEST_LENGTH];
    CC_SHA1_Final(digest, &ctx);
    u8 be[16];
    std::memcpy(be, digest, 16);
    be[6] = static_cast<u8>((be[6] & 0x0F) | 0x50);   // version 5
    be[8] = static_cast<u8>((be[8] & 0x3F) | 0x80);   // RFC 4122 variant
    // Network order to the GUID memory layout (Data1-3 little-endian).
    std::array<u8, 16> g{};
    g[0] = be[3]; g[1] = be[2]; g[2] = be[1]; g[3] = be[0];
    g[4] = be[5]; g[5] = be[4];
    g[6] = be[7]; g[7] = be[6];
    std::memcpy(g.data() + 8, be + 8, 8);
    return g;
}

Result compute(const std::vector<Name>& names, const Locate& locate) {
    Result r;
    Builder b(names, locate);
    r.hr = b.run(r);
    if (r.hr == kS_OK) r.iid = signature_iid(r.signature);
    return r;
}

void add_exports(DllExports& exports, GuestServices services) {
    auto state = std::make_shared<State>();
    state->services = std::move(services);
    State* s = state.get();
    exports.keepalive.push_back(state);

    // HRESULT RoGetParameterizedTypeInstanceIID(UINT32 nameElementCount,
    //   PCWSTR* nameElements, const IRoMetaDataLocator& metaDataLocator,
    //   GUID* iid, ROPARAMIIDHANDLE* pExtra)
    exports.entries.push_back({"RoGetParameterizedTypeInstanceIID", 0, [s](Marshaler& m) {
        const u32 count = static_cast<u32>(m.arg(0));
        const GuestAddr names_at = m.arg_ptr(1);
        const GuestAddr locator = m.arg_ptr(2);
        const GuestAddr iid_out = m.arg_ptr(3);
        const GuestAddr extra_out = m.arg_ptr(4);
        const bool is64 = m.cpu_is_64bit();

        Result r;
        bool ok = true;
        const std::vector<Name> names = read_names(m, names_at, count, ok);
        const u64 builder = builder_object(*s, is64);
        if (!ok || locator == 0 || iid_out == 0) {
            r.hr = kE_INVALIDARG;
        } else if (builder == 0) {
            r.hr = kE_OUTOFMEMORY;
        } else {
            // The builder's vtable, refreshed each call (cheap, and the
            // thunks are resolved only once registration is done).
            const u64 ps = is64 ? 8 : 4;
            const auto write_ptr = [&](u64 at, u64 v) {
                if (is64) (void)m.memory().write_u64(at, v);
                else (void)m.memory().write_u32(at, static_cast<u32>(v));
            };
            write_ptr(builder, builder + ps);
            for (usize i = 0; i < 10; ++i) write_ptr(builder + ps + i * ps, s->services.thunk(kBuilderMethods[i]));
            const u64 locate_fn = read_ptr(m, read_ptr(m, locator));
            const Locate locate = [&](const Name& name, Record& rec) -> u32 {
                Record* saved = t_record;
                t_record = &rec;
                const u64 args[3] = {locator, name.guest, builder};
                const u32 hr = static_cast<u32>(s->services.call(locate_fn, args, 3, is64));
                t_record = saved;
                return hr;
            };
            r = compute(names, locate);
        }
        if (iid_out != 0) {
            const std::array<u8, 16> zero{};
            (void)m.memory().write_bytes(iid_out, r.hr == kS_OK ? r.iid.data() : zero.data(), 16);
        }
        if (extra_out != 0) {
            // The handle holds the type signature; a failed call hands one
            // out as well (measured), holding what was built so far.
            const u64 handle = s->services.alloc(r.signature.size() + 1);
            if (handle != 0)
                (void)m.memory().write_bytes(static_cast<GuestAddr>(handle),
                                             reinterpret_cast<const u8*>(r.signature.c_str()),
                                             r.signature.size() + 1);
            if (is64) (void)m.memory().write_u64(extra_out, handle);
            else (void)m.memory().write_u32(extra_out, static_cast<u32>(handle));
            if (handle == 0 && r.hr == kS_OK) r.hr = kE_OUTOFMEMORY;
        }
        m.set_return(r.hr);
    }, 20});

    // void RoFreeParameterizedTypeExtra(ROPARAMIIDHANDLE extra)
    exports.entries.push_back({"RoFreeParameterizedTypeExtra", 0, [s](Marshaler& m) {
        if (const GuestAddr h = m.arg_ptr(0); h != 0) s->services.free(h);
        m.set_return(0);
    }, 4});

    // PCSTR RoParameterizedTypeExtraGetTypeSignature(ROPARAMIIDHANDLE extra):
    // the signature is the handle's own storage.
    exports.entries.push_back({"RoParameterizedTypeExtraGetTypeSignature", 0, [](Marshaler& m) {
        m.set_return(m.arg_ptr(0));
    }, 4});

    // IRoSimpleMetaDataBuilder (this first; a GUID by value is a pointer on
    // x64 and four DWORDs on x86).
    const auto add = [&](usize index, u16 x86_bytes, std::function<void(Marshaler&)> fn) {
        ExportEntry e{kBuilderMethods[index], 0, std::move(fn), x86_bytes};
        e.internal = true;
        exports.entries.push_back(std::move(e));
    };
    add(0, 20, [](Marshaler& m) {   // SetWinRtInterface(GUID iid)
        if (Record* r = begin_set(m)) {
            r->kind = Record::Kind::Interface;
            r->guid = read_guid_arg(m, 1);
            m.set_return(kS_OK);
        }
    });
    add(1, 20, [](Marshaler& m) {   // SetDelegate(GUID iid)
        if (Record* r = begin_set(m)) {
            r->kind = Record::Kind::Delegate;
            r->guid = read_guid_arg(m, 1);
            m.set_return(kS_OK);
        }
    });
    const auto simple = [](Record::Kind kind) {
        // (PCWSTR name, PCWSTR defaultInterfaceName, const GUID* defaultInterfaceIID)
        return [kind](Marshaler& m) {
            Record* r = begin_set(m);
            if (r == nullptr) return;
            auto name = read_name(m, m.arg_ptr(1));
            auto def = read_name(m, m.arg_ptr(2));
            const GuestAddr iid = m.arg_ptr(3);
            if (!name || (!def && iid == 0)) {
                m.set_return(kE_INVALIDARG);
                return;
            }
            r->kind = kind;
            r->name = name->text;
            if (def) r->default_name = *def;
            if (iid != 0) {
                r->has_guid = true;
                for (usize i = 0; i < 16; ++i) r->guid[i] = m.memory().read_u8(iid + i).value_or(0);
            }
            m.set_return(kS_OK);
        };
    };
    const auto parameterized = [](Record::Kind kind) {
        // (PCWSTR name, UINT32 elementCount, PCWSTR* elements)
        return [kind](Marshaler& m) {
            Record* r = begin_set(m);
            if (r == nullptr) return;
            auto name = read_name(m, m.arg_ptr(1));
            bool ok = true;
            auto elements = read_names(m, m.arg_ptr(3), static_cast<u32>(m.arg(2)), ok);
            if (!name || !ok || elements.empty()) {
                m.set_return(kE_INVALIDARG);
                return;
            }
            r->kind = kind;
            r->name = name->text;
            r->elements = std::move(elements);
            m.set_return(kS_OK);
        };
    };
    add(2, 16, simple(Record::Kind::InterfaceGroupSimple));
    add(3, 16, parameterized(Record::Kind::InterfaceGroupParameterized));
    add(4, 16, simple(Record::Kind::RuntimeClassSimple));
    add(5, 16, parameterized(Record::Kind::RuntimeClassParameterized));
    add(6, 16, [](Marshaler& m) {   // SetStruct(PCWSTR name, UINT32 numFields, const PCWSTR* fieldTypeNames)
        Record* r = begin_set(m);
        if (r == nullptr) return;
        auto name = read_name(m, m.arg_ptr(1));
        bool ok = true;
        auto fields = read_names(m, m.arg_ptr(3), static_cast<u32>(m.arg(2)), ok);
        if (!name || !ok) {
            m.set_return(kE_INVALIDARG);
            return;
        }
        r->kind = Record::Kind::Struct;
        r->name = name->text;
        r->elements = std::move(fields);
        m.set_return(kS_OK);
    });
    add(7, 12, [](Marshaler& m) {   // SetEnum(PCWSTR name, PCWSTR baseType)
        Record* r = begin_set(m);
        if (r == nullptr) return;
        auto name = read_name(m, m.arg_ptr(1));
        auto base = read_name(m, m.arg_ptr(2));
        if (!name || !base) {
            m.set_return(kE_INVALIDARG);
            return;
        }
        r->kind = Record::Kind::Enum;
        r->name = name->text;
        r->elements = {*base};
        m.set_return(kS_OK);
    });
    const auto pinterface = [](Record::Kind kind) {
        return [kind](Marshaler& m) {   // (GUID piid, UINT32 numArgs)
            Record* r = begin_set(m);
            if (r == nullptr) return;
            r->kind = kind;
            r->guid = read_guid_arg(m, 1);
            r->num_args = static_cast<u32>(m.arg(m.cpu_is_64bit() ? 2 : 5));
            m.set_return(kS_OK);
        };
    };
    add(8, 24, pinterface(Record::Kind::ParameterizedInterface));
    add(9, 24, pinterface(Record::Kind::ParameterizedDelegate));
}

}  // namespace vitreo::winapi::paramiid
