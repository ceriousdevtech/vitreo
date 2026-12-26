#pragma once
/// @file ntdll_crt_internal.hpp
/// @brief Shared helpers of the ntdll CRT translation units (ntdll_crt*.cpp).

#include "core/memory/guest_memory.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/thunk_registry.hpp"
#include "winapi/system/ntdll/ntdll_crt.hpp"

#include <vitreo/common.hpp>

#include <string>
#include <vector>

namespace vitreo::winapi::ntdll_crt::detail {

inline constexpr u32 kEINVAL = 22;
inline constexpr u32 kERANGE = 34;
inline constexpr u32 kEDOM = 33;
inline constexpr u32 kSTRUNCATE = 80;

/// The first guest access of the running export that faulted. Vitreo is
/// built without C++ exceptions, so a fault is sticky instead: later reads
/// return 0 and later writes are dropped (every loop here ends on a 0 unit or
/// a bound), and guarded() turns it into the guest's access violation.
struct FaultState {
    bool active = false;
    GuestAddr address = 0;
    bool write = false;
};
inline thread_local FaultState t_fault;

/// Byte/unit access to guest memory with the sticky fault above (NULL is an
/// unmapped address like any other).
class Mem {
public:
    explicit Mem(Marshaler& m) : m_(m), mem_(m.memory()) {}
    static bool faulted() { return t_fault.active; }
    u8 r8(GuestAddr a) const { return rd(mem_.read_u8(a), a); }
    u16 r16(GuestAddr a) const { return rd(mem_.read_u16(a), a); }
    u32 r32(GuestAddr a) const { return rd(mem_.read_u32(a), a); }
    u64 r64(GuestAddr a) const { return rd(mem_.read_u64(a), a); }
    void w8(GuestAddr a, u8 v) { if (!faulted()) wr(mem_.write_u8(a, v).is_err(), a); }
    void w16(GuestAddr a, u16 v) { if (!faulted()) wr(mem_.write_u16(a, v).is_err(), a); }
    void w32(GuestAddr a, u32 v) { if (!faulted()) wr(mem_.write_u32(a, v).is_err(), a); }
    void w64(GuestAddr a, u64 v) { if (!faulted()) wr(mem_.write_u64(a, v).is_err(), a); }
    /// Character unit of width @p wide (1 or 2 bytes).
    u32 rc(GuestAddr a, bool wide) const { return wide ? r16(a) : r8(a); }
    void wc(GuestAddr a, bool wide, u32 v) {
        if (wide) w16(a, static_cast<u16>(v)); else w8(a, static_cast<u8>(v));
    }
    u64 rptr(GuestAddr a) const { return m_.cpu_is_64bit() ? r64(a) : r32(a); }
    void wptr(GuestAddr a, u64 v) {
        if (m_.cpu_is_64bit()) w64(a, v); else w32(a, static_cast<u32>(v));
    }
    /// Units of a NUL-terminated string (no terminator).
    usize len(GuestAddr s, bool wide) const {
        usize n = 0;
        while (rc(s + n * (wide ? 2 : 1), wide) != 0) ++n;
        return n;
    }
    std::vector<u16> str(GuestAddr s, bool wide) const {
        std::vector<u16> out;
        for (usize i = 0;; ++i) {
            const u32 c = rc(s + i * (wide ? 2 : 1), wide);
            if (c == 0) break;
            out.push_back(static_cast<u16>(c));
        }
        return out;
    }
    Marshaler& m() { return m_; }
    GuestMemory& memory() { return mem_; }

private:
    template <class T>
    static T rd(const VResult<T>& r, GuestAddr a) {
        if (t_fault.active) return 0;
        if (r.is_err()) {
            t_fault = {true, a, false};
            return 0;
        }
        return r.value();
    }
    static void wr(bool failed, GuestAddr a) {
        if (failed) t_fault = {true, a, true};
    }
    Marshaler& m_;
    GuestMemory& mem_;
};

/// Runs @p body; a guest fault during it becomes the access violation
/// Windows' own code would have taken.
template <class F>
void guarded(Marshaler& m, F&& body) {
    t_fault = {};
    body();
    if (t_fault.active) {
        (void)m.raise_access_violation(t_fault.write, t_fault.address);
        t_fault = {};
    }
}

/// The calling thread's ntdll errno cell (TEB.TlsSlots[16]).
GuestAddr errno_address(Marshaler& m);
void set_errno(Marshaler& m, u32 value);

/// Result of an int / pointer-size / 64-bit export.
inline void ret_int(Marshaler& m, u32 v) { m.set_return(v); }
inline void ret_ptr(Marshaler& m, u64 v) {
    m.set_return(m.cpu_is_64bit() ? v : (v & 0xFFFFFFFFull));
}
/// Pointer-size integer argument (size_t, pointers).
inline u64 arg_z(const Marshaler& m, usize i) {
    const u64 v = m.arg(i);
    return m.cpu_is_64bit() ? v : (v & 0xFFFFFFFFull);
}
/// Index of the slot after argument @p i on x86 when @p i is 64-bit.
inline u64 arg_q(const Marshaler& m, usize& i) {
    if (m.cpu_is_64bit()) return m.arg(i++);
    const u64 lo = m.arg(i++) & 0xFFFFFFFFull;
    const u64 hi = m.arg(i++) & 0xFFFFFFFFull;
    return lo | (hi << 32);
}

/// Latin-1 downcase (ntdll's towlower).
u16 downcase_latin1(u16 c) noexcept;
/// iswctype(c, 0xffff): the C1 mask for U+0000..U+00FF, 0 above.
u16 wctype_mask(u16 c) noexcept;
/// The ASCII-only ctype table entry for an unsigned char.
u16 ctype_mask(u8 c) noexcept;
/// RtlUpperChar over the process ANSI code page.
u8 upper_char_acp(u8 c) noexcept;

}  // namespace vitreo::winapi::ntdll_crt::detail
