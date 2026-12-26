// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_export_args.hpp
/// @brief The export-argument ABI reader shared by the staged mfplat export
/// tables (M1 create_mfplat_core_exports, M2 create_mfplat_transform_exports):
/// one letter per SDK parameter, x64 fastcall slots and x86 stdcall stack
/// slots (a 64-bit value in two, a GUID by value in four).

#pragma once

#include <vitreo/common.hpp>
#include "winapi/core/marshaler.hpp"
#include "winapi/core/thunk_registry.hpp"
#include "winapi/media/mfplat/mf_media_type_helpers.hpp"

#include <functional>
#include <string>

namespace vitreo::winapi::inline mfplat::mfx {

/// The arguments of one export by SDK prototype: @p sig holds one letter per
/// parameter: 'd' a DWORD-sized value, 'p' a pointer, 'q' a 64-bit value
/// by value, 'g' a GUID by value. x64 passes each in one slot (a GUID by
/// reference); x86 gives 'q' two stack slots and 'g' four.
class Args {
public:
    Args(Marshaler& m, const char* sig) : m_m(m), m_sig(sig) {}
    [[nodiscard]] u32 d(usize i) const { return static_cast<u32>(m_m.arg(slot(i))); }
    [[nodiscard]] i32 i(usize k) const { return static_cast<i32>(d(k)); }
    [[nodiscard]] GuestAddr p(usize i) const { return m_m.arg_ptr(slot(i)); }
    [[nodiscard]] u64 q(usize i) const {
        const usize s = slot(i);
        if (m_m.cpu_is_64bit()) return m_m.arg(s);
        return (m_m.arg(s) & 0xFFFFFFFFull) | (m_m.arg(s + 1) << 32);
    }
    [[nodiscard]] MfGuid g(usize i) const {
        usize s = slot(i);
        return mf_read_guid_arg(m_m, s);
    }

private:
    [[nodiscard]] usize slot(usize index) const {
        if (m_m.cpu_is_64bit()) return index;
        usize s = 0;
        for (usize k = 0; k < index; ++k) s += width(m_sig[k]);
        return s;
    }
    static usize width(char c) { return c == 'q' ? 2 : c == 'g' ? 4 : 1; }
    Marshaler& m_m;
    const char* m_sig;
};

inline u16 x86_bytes(const char* sig) {
    u16 n = 0;
    for (const char* c = sig; *c; ++c) n = static_cast<u16>(n + (*c == 'q' ? 8 : *c == 'g' ? 16 : 4));
    return n;
}

using Handler = std::function<void(Marshaler&, const Args&)>;

struct Builder {
    DllExports& out;
    void add(const char* name, const char* sig, Handler h) {
        const std::string s = sig;
        out.entries.push_back(ExportEntry{name, 0, [s, h](Marshaler& m) { h(m, Args(m, s.c_str())); }, x86_bytes(sig)});
    }
    /// An HRESULT export.
    void hr(const char* name, const char* sig, std::function<u32(Marshaler&, const Args&)> f) {
        add(name, sig, [f](Marshaler& m, const Args& a) { m.set_return(f(m, a)); });
    }
};

/// Store a DWORD through an _Out_ pointer as the native helper does: an
/// unwritable pointer faults in the guest (recorded "(NULL out): exception
/// c0000005" for every M1 helper the probes passed NULL to).
inline bool store_out(Marshaler& m, GuestAddr p, u32 v) {
    if (m.write_u32(p, v).is_ok()) return true;
    (void)m.raise_access_violation(true, p);
    return false;
}

} // namespace vitreo::winapi::mfplat::mfx
