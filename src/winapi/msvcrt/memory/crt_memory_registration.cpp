// SPDX-License-Identifier: LGPL-2.1-only

/// @file crt_memory_registration.cpp
/// @brief Export table for msvcrt's allocator.
///
/// Composition only: maps export names to handlers and records each one's
/// stack-cleanup contract. msvcrt is cdecl, so most entries pop zero bytes and
/// the guest cleans its own stack.
///
/// Split out of crt_memory.cpp, which was 1,353 lines and two-thirds this table.
///
/// The export inventory this produces is verified byte-for-byte by
/// tools/architecture/check_export_inventory.sh.
///
/// VITREO_LARGE_FILE_OK: declarative ABI table -- one entry per export. Plan
/// section 4.1 exempts these because length here tracks how many CRT functions
/// Vitreo implements, not how much logic one file carries.

#include "winapi/msvcrt/runtime/crt_exception_class.hpp"
#include "winapi/msvcrt/memory/crt_memory.hpp"
#include "winapi/msvcrt/runtime/cxx_eh.hpp"
#include "winapi/msvcrt/runtime/rtti.hpp"
#include "winapi/msvcrt/runtime/crt_type_name.hpp"
#include "winapi/msvcrt/runtime/except_handler3.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/export_table.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "core/cpu/seh/seh32.hpp"
#include <algorithm>
#include <array>
#include <condition_variable>
#include <cerrno>
#include <cstdlib>   // std::abort
#include <cstdio>
#include <cstring>   // std::memset
#include <limits>
#include <mutex>
#include <memory>
#include <optional>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace vitreo::winapi::inline msvcrt {
namespace {

#include "crt_errno_constants.inc"

// VC14+ `std::exception` stores `__std_exception_data` { const char* _What;
// bool _DoFree }. Copy owns a heap duplicate when `_DoFree` is set.
// Learn: https://learn.microsoft.com/en-us/windows/win32/memory/stdexceptioncopy
void std_exception_copy(CrtMemoryManager& mgr, Marshaler& m) {
    const GuestAddr from = m.arg_ptr(0);
    const GuestAddr to = m.arg_ptr(1);
    if (from == 0 || to == 0 || from == to) return;

    const usize ptr_size = m.cpu_is_64bit() ? 8u : 4u;
    const auto what = m.read_ptr(from);
    if (what.is_err()) return;
    const auto do_free = m.read_u8(from + ptr_size);
    if (do_free.is_err()) return;

    GuestAddr copied = static_cast<GuestAddr>(what.value());
    u8 own = do_free.value() != 0 ? 1 : 0;
    if (own != 0 && copied != 0) {
        const auto text = m.read_ansi_string(copied);
        if (text.is_err()) {
            copied = 0;
            own = 0;
        } else {
            const usize bytes = text.value().size() + 1;
            copied = mgr.crt_malloc(bytes);
            if (copied == 0) {
                own = 0;
            } else if (m.write_ansi_string(copied, text.value()).is_err()) {
                mgr.crt_free(copied);
                copied = 0;
                own = 0;
            }
        }
    }

    (void)m.write_ptr(to, copied);
    (void)m.write_u8(to + ptr_size, own);
}

void std_exception_destroy(CrtMemoryManager& mgr, Marshaler& m) {
    const GuestAddr data = m.arg_ptr(0);
    if (data == 0) return;

    const usize ptr_size = m.cpu_is_64bit() ? 8u : 4u;
    const auto what = m.read_ptr(data);
    const auto do_free = m.read_u8(data + ptr_size);
    if (what.is_ok() && do_free.is_ok() && do_free.value() != 0 &&
        what.value() != 0) {
        mgr.crt_free(static_cast<GuestAddr>(what.value()));
    }
    (void)m.write_ptr(data, 0);
    (void)m.write_u8(data + ptr_size, 0);
}

// Learn: type_info::name returns a cached C string. The decorated form lives
// after `_UndecoratedName`; MSVC stores a leading '.' on the mangled name.
void std_type_info_name(CrtMemoryManager& mgr, Marshaler& m) {
    const GuestAddr data = m.arg_ptr(0);
    (void)m.arg(1);  // __type_info_node* -- cleanup list, unused here
    if (data == 0) {
        m.set_return(0);
        return;
    }

    const usize ptr_size = m.cpu_is_64bit() ? 8u : 4u;
    const auto cached = m.read_ptr(data);
    if (cached.is_ok() && cached.value() != 0) {
        m.set_return(cached.value());
        return;
    }

    const GuestAddr decorated = data + ptr_size;
    const auto text = m.read_ansi_string(decorated);
    if (text.is_err()) {
        m.set_return(0);
        return;
    }

    std::string_view name = text.value();
    if (!name.empty() && name.front() == '.') name.remove_prefix(1);

    const usize bytes = name.size() + 1;
    const GuestAddr copy = mgr.crt_malloc(bytes);
    if (copy == 0) {
        m.set_return(name.empty() ? decorated : decorated + 1);
        return;
    }
    if (m.write_ansi_string(copy, name).is_err()) {
        mgr.crt_free(copy);
        m.set_return(0);
        return;
    }
    (void)m.write_ptr(data, copy);
    m.set_return(copy);
}

// Learn: type_info equality/collation compare type encodings. MSVC stores the
// encoding as the decorated name after `_UndecoratedName`.
void std_type_info_compare(Marshaler& m) {
    const GuestAddr lhs = m.arg_ptr(0);
    const GuestAddr rhs = m.arg_ptr(1);
    if (lhs == 0 || rhs == 0) {
        m.set_return(1);
        return;
    }
    if (lhs == rhs) {
        m.set_return(0);
        return;
    }
    const usize ptr_size = m.cpu_is_64bit() ? 8u : 4u;
    const auto left = m.read_ansi_string(lhs + ptr_size);
    const auto right = m.read_ansi_string(rhs + ptr_size);
    if (left.is_err() || right.is_err()) {
        m.set_return(1);
        return;
    }
    const int cmp = left.value().compare(right.value());
    m.set_return(static_cast<u32>(static_cast<i32>(cmp)));
}

// =============================================================================
// Export implementations (create_crt_memory_thunks)
// =============================================================================

// ---- malloc (1 arg: size) -----------------------------------------------
void msvcrt_malloc(Marshaler& m, CrtMemoryManager& mgr) {
    u64 size = m.arg(0);
    GuestAddr ptr = mgr.crt_malloc(static_cast<usize>(size));
    VITREO_TRACE( "[malloc] size=%llu -> 0x%x\n",
                 static_cast<unsigned long long>(size),
                 static_cast<unsigned>(ptr));
    m.set_return(ptr);
}

// free (1 arg: ptr)
void msvcrt_free(Marshaler& m, CrtMemoryManager& mgr) {
    GuestAddr ptr = m.arg_ptr(0);
    mgr.crt_free(ptr);
}

// calloc (2 args: count, size)
void msvcrt_calloc(Marshaler& m, CrtMemoryManager& mgr) {
    usize count = static_cast<usize>(m.arg(0));
    usize size = static_cast<usize>(m.arg(1));
    if (count != 0 && size > SIZE_MAX / count) {
        mgr.set_errno(12);  // ENOMEM -- Learn calloc / _HEAP_MAXREQ
        m.set_return(0);
        return;
    }
    usize total = count * size;
    GuestAddr ptr = mgr.crt_malloc(total);
    if (ptr != 0) {
        // Zero the allocation.
        Byte buf[256];
        std::memset(buf, 0, sizeof(buf));
        usize remaining = total;
        GuestAddr pos = ptr;
        while (remaining > 0) {
            usize chunk = std::min(remaining, sizeof(buf));
            (void)m.memory().write_bytes(pos, buf, chunk);
            pos += chunk;
            remaining -= chunk;
        }
    }
    m.set_return(ptr);
}

// _calloc_crt -- CRT-internal calloc used during VC2013+ startup.
void msvcrt_calloc_crt(Marshaler& m, CrtMemoryManager& mgr) {
    usize count = static_cast<usize>(m.arg(0));
    usize size = static_cast<usize>(m.arg(1));
    if (count != 0 && size > SIZE_MAX / count) {
        mgr.set_errno(12);
        m.set_return(0);
        return;
    }
    usize total = count * size;
    GuestAddr ptr = mgr.crt_malloc(total);
    if (ptr != 0) {
        Byte buf[256];
        std::memset(buf, 0, sizeof(buf));
        usize remaining = total;
        GuestAddr pos = ptr;
        while (remaining > 0) {
            usize chunk = std::min(remaining, sizeof(buf));
            (void)m.memory().write_bytes(pos, buf, chunk);
            pos += chunk;
            remaining -= chunk;
        }
    }
    m.set_return(ptr);
}

// realloc (2 args: ptr, new_size)
void msvcrt_realloc(Marshaler& m, CrtMemoryManager& mgr) {
    GuestAddr old_ptr = m.arg_ptr(0);
    usize new_size = static_cast<usize>(m.arg(1));
    if (old_ptr == 0) {
        m.set_return(mgr.crt_malloc(new_size));
        return;
    }
    if (new_size == 0) {
        mgr.crt_free(old_ptr);
        m.set_return(0);
        return;
    }
    const usize old_size = mgr.crt_block_size(old_ptr);
    GuestAddr new_ptr = mgr.crt_malloc(new_size);
    if (new_ptr != 0 && old_size != 0) {
        usize to_copy = std::min(old_size, new_size);
        std::vector<Byte> tmp;
        tmp.resize(to_copy);
        if (m.memory().read_bytes(old_ptr, tmp.data(), to_copy).is_ok()) {
            (void)m.memory().write_bytes(new_ptr, tmp.data(), to_copy);
        }
    }
    // The old block is released on success; on failure it stays valid.
    if (new_ptr != 0) mgr.crt_free(old_ptr);
    m.set_return(new_ptr);
}

// _recalloc(void* ptr, size_t count, size_t size) -- realloc that zeroes the
// bytes past the old size.
void msvcrt_recalloc(Marshaler& m, CrtMemoryManager& mgr) {
    const GuestAddr old_ptr = m.arg_ptr(0);
    const auto count = static_cast<usize>(m.arg(1));
    const auto size  = static_cast<usize>(m.arg(2));
    if (count != 0 && size > SIZE_MAX / count) {
        mgr.set_errno(12);
        m.set_return(0);
        return;
    }
    const usize total = count * size;
    if (total == 0) {
        mgr.crt_free(old_ptr);
        m.set_return(0);
        return;
    }

    usize old_size = mgr.crt_block_size(old_ptr);
    const GuestAddr new_ptr = mgr.crt_malloc(total);
    if (new_ptr == 0) {
        m.set_return(0);
        return;
    }
    const usize to_copy = old_ptr != 0 ? std::min(old_size, total) : 0;
    if (to_copy != 0) {
        std::vector<Byte> tmp(to_copy);
        if (m.memory().read_bytes(old_ptr, tmp.data(), to_copy).is_ok()) {
            (void)m.memory().write_bytes(new_ptr, tmp.data(), to_copy);
        }
    }
    if (to_copy < total) {
        std::vector<Byte> zeros(total - to_copy, Byte{0});
        (void)m.memory().write_bytes(
            new_ptr + static_cast<GuestAddr>(to_copy),
            zeros.data(), zeros.size());
    }
    if (old_ptr != 0) mgr.crt_free(old_ptr);
    m.set_return(new_ptr);
}

// Learn (_get_heap_handle): the Win32 HANDLE of the CRT heap, for callers
// that want to hand it to HeapSetInformation or HeapWalk. Vitreo's CRT
// allocations come from the process heap, so that is the correct answer.
void msvcrt_get_heap_handle(Marshaler& m, CrtMemoryManager& mgr) {
    // Learn (GetProcessHeap / _get_heap_handle): the value is opaque
    // and only meaningful to the Heap* family. Vitreo's CRT does not
    // allocate from a guest-visible Win32 heap, so report the process
    // heap's well-known handle rather than a fabricated one -- a caller
    // that passes it to HeapSetInformation or HeapValidate then names
    // a heap that actually exists.
    m.set_return(static_cast<u64>(mgr.process_heap_handle()));
}

// Learn (_heapchk): validates the heap and returns _HEAPOK (-2) when it is
// consistent. Vitreo's allocator maintains its own invariants and offers
// no walk, so the check is a report, not a no-op success: it says the heap
// is fine, which is the same answer a healthy CRT gives.
void msvcrt_heapchk(Marshaler& m) {
    constexpr i32 kHeapOk = -2;
    m.set_return(static_cast<u64>(static_cast<u32>(kHeapOk)));
}

// int _heapmin(void) (Learn _heapmin): releases unused heap memory to the
// system; 0 on success with errno untouched (crt_misc_gimp_probe, both
// CRTs). The CRT heap is the process heap, which returns freed pages itself.
void msvcrt_heapmin(Marshaler& m) { m.set_return(0); }

// void* _expand(void* memblock, size_t size) (Learn _expand): resizes the
// block without moving it; memblock on success, NULL with errno ENOMEM when
// it cannot grow in place or size exceeds _HEAP_MAXREQ; a NULL memblock is
// the invalid parameter handler, then errno EINVAL and NULL.
void msvcrt_expand(Marshaler& m, CrtMemoryManager& mgr) {
    constexpr u32 kEinval = 22, kEnomem = 12;
    const GuestAddr block = m.arg_ptr(0);
    const u64 size = m.cpu_is_64bit() ? m.arg(1) : m.arg32(1);
    m.set_return(0);
    if (block == 0) {
        mgr.set_errno(kEinval);
        (void)mgr.invalid_parameter();
        return;
    }
    // _HEAP_MAXREQ (malloc.h): 0xFFFFFFFFFFFFFFE0 on x64, 0xFFFFFFE0 on x86.
    const u64 max_req = m.cpu_is_64bit() ? 0xFFFFFFFFFFFFFFE0ull : 0xFFFFFFE0ull;
    if (size > max_req) {
        mgr.set_errno(kEnomem);
        return;
    }
    const GuestAddr r = mgr.crt_expand(block, static_cast<usize>(size));
    if (r == 0) mgr.set_errno(kEnomem);
    m.set_return(r);
}

// _msize (1 arg: ptr) -> size
void msvcrt_msize(Marshaler& m, CrtMemoryManager& mgr) {
    m.set_return(static_cast<u64>(mgr.crt_block_size(m.arg_ptr(0))));
}

// qsort (4 args: base, count, width, comparator)
void msvcrt_qsort(Marshaler& m, CrtMemoryManager& mgr) {
    mgr.crt_qsort(m.arg_ptr(0), static_cast<usize>(m.arg(1)),
                  static_cast<usize>(m.arg(2)), m.arg_ptr(3));
}

// void* bsearch(const void* key, const void* base, size_t num, size_t width,
//               int (*compar)(const void*, const void*))
void msvcrt_bsearch(Marshaler& m, CrtMemoryManager& mgr) {
    const GuestAddr found = mgr.crt_bsearch(
        m.arg_ptr(0), m.arg_ptr(1), static_cast<usize>(m.arg(2)),
        static_cast<usize>(m.arg(3)), m.arg_ptr(4));
    m.set_return(found);
}

// void* _lfind(const void* key, const void* base, unsigned int* num,
//              unsigned int width, int (__cdecl* compare)(const void*, const void*))
//
// Learn: https://learn.microsoft.com/en-us/cpp/c-runtime-library/reference/lfind
// A linear search calling compare(key, element) on each element in order;
// returns the first element compare calls equal, else NULL. Measured
// (msvcrt_staples_probe lfind_* rows, x86 = x64): a NULL key, NULL num,
// NULL compare, width 0, or a NULL base with *num != 0 set errno EINVAL
// (then the invalid-parameter handler) and return NULL; base may be NULL
// when *num is 0. *num is not changed.
void msvcrt_lfind(Marshaler& m, CrtMemoryManager& mgr) {
    constexpr u32 kEinval = 22;
    const GuestAddr key = m.arg_ptr(0);
    const GuestAddr base = m.arg_ptr(1);
    const GuestAddr num_ptr = m.arg_ptr(2);
    const u64 width = static_cast<u32>(m.arg(3));
    const GuestAddr compare = m.arg_ptr(4);
    m.set_return(0);
    const auto invalid = [&] {
        mgr.set_errno(kEinval);
        (void)mgr.invalid_parameter();
    };
    if (key == 0 || num_ptr == 0) return invalid();
    const auto num = m.read_u32(num_ptr);
    if (num.is_err()) {
        (void)m.raise_access_violation(false, num_ptr);
        return;
    }
    if ((base == 0 && num.value() != 0) || width == 0 || compare == 0) return invalid();
    if (num.value() == 0) return;
    if (!mgr.has_guest_caller()) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED msvcrt!_lfind: no guest "
                                 "caller to run the comparator\n");
        }
        return;
    }
    for (u64 i = 0; i < num.value(); ++i) {
        const GuestAddr element = base + static_cast<GuestAddr>(i * width);
        const u64 args[2] = {key, element};
        if (static_cast<u32>(mgr.call_guest(compare, args, 2)) == 0) {
            m.set_return(element);
            return;
        }
    }
}

// void _swab(char* src, char* dest, int n)
//
// Learn: https://learn.microsoft.com/en-us/cpp/c-runtime-library/reference/swab
// Copies n bytes, swapping each adjacent pair. A NULL src or dest, or a
// negative n, sets errno EINVAL (then the invalid-parameter handler). An
// odd final byte is not copied (msvcrt_staples_probe swab rows: n = 7 and
// n = 6 give the same "badcfe", n = 1 copies nothing).
void msvcrt_swab(Marshaler& m, CrtMemoryManager& mgr) {
    constexpr u32 kEinval = 22;
    const GuestAddr src = m.arg_ptr(0);
    const GuestAddr dst = m.arg_ptr(1);
    const i32 count = static_cast<i32>(static_cast<u32>(m.arg(2)));
    if (src == 0 || dst == 0 || count < 0) {
        mgr.set_errno(kEinval);
        (void)mgr.invalid_parameter();
        return;
    }
    const usize pairs = static_cast<usize>(count) / 2;
    std::vector<u8> bytes(pairs * 2);
    if (bytes.empty()) return;
    if (m.memory().read_bytes(src, bytes.data(), bytes.size()).is_err()) {
        (void)m.raise_access_violation(false, src);
        return;
    }
    for (usize i = 0; i < pairs; ++i) std::swap(bytes[2 * i], bytes[2 * i + 1]);
    if (m.memory().write_bytes(dst, bytes.data(), bytes.size()).is_err()) {
        (void)m.raise_access_violation(true, dst);
    }
}

// void* bsearch_s(const void* key, const void* base, size_t number,
//                 size_t width,
//                 int (*compare)(void* context, const void* key, const void* datum),
//                 void* context)
//
// Learn: https://learn.microsoft.com/en-us/cpp/c-runtime-library/reference/bsearch-s
// Measured by tests/winapi/msvcrt/oracle/crt_ucrt_s5_probe (x86 = x64):
// width == 0, compare == NULL, or base == NULL with number != 0 set errno
// EINVAL, then call the invalid-parameter handler, and return NULL. Unlike
// the page says, key is not validated: a NULL key reaches the comparator.
// The probe order is the inclusive-bounds midpoint lo + (hi - lo) / 2.
void msvcrt_bsearch_s(Marshaler& m, CrtMemoryManager& mgr) {
    constexpr u32 kEinval = 22;
    const GuestAddr key = m.arg_ptr(0);
    const GuestAddr base = m.arg_ptr(1);
    const u64 number = m.arg(2);
    const u64 width = m.arg(3);
    const GuestAddr compare = m.arg_ptr(4);
    const GuestAddr context = m.arg_ptr(5);
    m.set_return(0);
    if (width == 0 || compare == 0 || (base == 0 && number != 0)) {
        mgr.set_errno(kEinval);
        (void)mgr.invalid_parameter();
        return;
    }
    if (number == 0) return;
    if (!mgr.has_guest_caller()) {
        VITREO_TRACE("[crt] bsearch_s: no guest caller installed\n");
        return;
    }
    u64 lo = 0, hi = number - 1;
    for (;;) {
        const u64 mid = lo + (hi - lo) / 2;
        const GuestAddr element = base + static_cast<GuestAddr>(mid * width);
        const u64 args[3] = {context, key, element};
        const i32 cmp = static_cast<i32>(static_cast<u32>(mgr.call_guest(compare, args, 3)));
        if (cmp == 0) { m.set_return(element); return; }
        if (cmp < 0) {
            if (mid == lo) return;
            hi = mid - 1;
        } else {
            if (mid == hi) return;
            lo = mid + 1;
        }
    }
}

// void qsort_s(void* base, size_t number, size_t width,
//              int (*compare)(void* context, const void*, const void*),
//              void* context)
//
// Learn: https://learn.microsoft.com/en-us/cpp/c-runtime-library/reference/qsort-s
// Measured by tests/winapi/msvcrt/oracle/crt_ucrt_s6_probe "s" rows
// (x86 = x64): base == NULL with number != 0, width == 0, or
// compare == NULL set errno EINVAL, THEN call the invalid-parameter
// handler, and return without touching the array -- checked even when
// number is 0 or 1 (only base NULL with number 0 is valid). One element
// is never compared. The order of equal elements is unspecified (Learn:
// a quick sort, not stable).
void msvcrt_qsort_s(Marshaler& m, CrtMemoryManager& mgr) {
    constexpr u32 kEinval = 22;
    const GuestAddr base = m.arg_ptr(0);
    const u64 number = m.arg(1);
    const u64 width = m.arg(2);
    const GuestAddr compare = m.arg_ptr(3);
    const GuestAddr context = m.arg_ptr(4);
    if ((base == 0 && number != 0) || width == 0 || compare == 0) {
        mgr.set_errno(kEinval);
        (void)mgr.invalid_parameter();
        return;
    }
    if (number < 2) return;
    if (!mgr.has_guest_caller()) {
        VITREO_TRACE("[crt] qsort_s: no guest caller installed\n");
        return;
    }
    mgr.crt_qsort_s(base, static_cast<usize>(number), static_cast<usize>(width),
                    compare, context);
}

// MSVC x86 and x64 spellings use the same guest allocator; SIZE_T and
// pointers come from Marshaler without narrowing through a host DWORD.
void msvcrt_operator_new(Marshaler& m, CrtMemoryManager& mgr) {
    m.set_return(mgr.crt_malloc(static_cast<usize>(m.arg(0))));
}

void msvcrt_operator_delete(Marshaler& m, CrtMemoryManager& mgr) {
    mgr.crt_free(m.arg_ptr(0));
}

// ---- wcstok (3 args: str, delim, context) --------------------------------
void msvcrt_wcstok(Marshaler& m, CrtMemoryManager& mgr) {
    GuestAddr str_ptr  = m.arg_ptr(0);
    GuestAddr delim_ptr = m.arg_ptr(1);
    GuestAddr ctx_ptr  = m.arg_ptr(2);

    // Read delimiter wide string (guest is UTF-16LE, 2 bytes/char).
    // We work directly in guest memory with 16-bit character reads.
    // Simple implementation: scan for delimiter chars.

    GuestAddr scan = str_ptr;
    if (scan == 0) {
        // Continue from saved context.
        auto ctx_val = m.read_u32(ctx_ptr);
        if (ctx_val.is_err()) { m.set_return(0); return; }
        scan = ctx_val.value();
        if (scan == 0) { m.set_return(0); return; }
    }

    // Gather delimiter set (up to 64 unique delimiters).
    u16 delims[64];
    int ndelim = 0;
    for (int i = 0; i < 63; ++i) {
        auto ch = m.read_u16(delim_ptr + static_cast<GuestAddr>(i * 2));
        if (ch.is_err()) break;
        if (ch.value() == 0) break;
        delims[ndelim++] = ch.value();
    }
    delims[ndelim] = 0;

    auto is_delim = [&](u16 c) -> bool {
        for (int i = 0; i < ndelim; ++i) {
            if (delims[i] == c) return true;
        }
        return false;
    };

    // Skip leading delimiters.
    for (;;) {
        auto ch = m.read_u16(scan);
        if (ch.is_err() || ch.value() == 0) {
            (void)m.write_u32(ctx_ptr, 0);
            m.set_return(0);
            return;
        }
        if (!is_delim(ch.value())) break;
        scan += 2;
    }

    GuestAddr token_start = scan;

    // Find end of token.
    for (;;) {
        auto ch = m.read_u16(scan);
        if (ch.is_err() || ch.value() == 0) {
            (void)m.write_u32(ctx_ptr, 0);
            break;
        }
        if (is_delim(ch.value())) {
            // Null-terminate the token in-place.
            (void)m.write_u16(scan, 0);
            (void)m.write_u32(ctx_ptr, static_cast<u32>(scan + 2));
            break;
        }
        scan += 2;
    }

    m.set_return(token_start);
}

// ---- _onexit (1 arg: func) ----------------------------------------------
void msvcrt_onexit(Marshaler& m, CrtMemoryManager& mgr) {
    GuestAddr func = m.arg_ptr(0);
    GuestAddr result = mgr.register_onexit(func);
    m.set_return(result);
}

// ---- __dllonexit (3 args: func, begin, end) -----------------------------
void msvcrt_dllonexit(Marshaler& m, CrtMemoryManager& mgr) {
    GuestAddr func  = m.arg_ptr(0);
    GuestAddr begin = m.arg_ptr(1);
    GuestAddr end   = m.arg_ptr(2);
    GuestAddr result = mgr.register_dllonexit(func, begin, end);
    m.set_return(result);
}

void msvcrt_initialize_onexit_table(Marshaler& m, CrtMemoryManager& mgr) {
    m.set_return(static_cast<u32>(
        mgr.initialize_onexit_table(m.arg_ptr(0), m.cpu_is_64bit())));
}

void msvcrt_register_onexit_function(Marshaler& m, CrtMemoryManager& mgr) {
    m.set_return(static_cast<u32>(mgr.register_onexit_function(
        m.arg_ptr(0), m.arg_ptr(1), m.cpu_is_64bit())));
}

void msvcrt_execute_onexit_table(Marshaler& m, CrtMemoryManager& mgr) {
    m.set_return(static_cast<u32>(
        mgr.execute_onexit_table(m.arg_ptr(0), m.cpu_is_64bit())));
}

void msvcrt_crt_atexit(Marshaler& m, CrtMemoryManager& mgr) {
    m.set_return(static_cast<u32>(mgr.crt_atexit(m.arg_ptr(0))));
}

// int _crt_at_quick_exit(_PVFV function) (corecrt_startup.h): the
// registration behind an EXE's at_quick_exit; quick_exit runs the list.
void msvcrt_crt_at_quick_exit(Marshaler& m, CrtMemoryManager& mgr) {
    m.set_return(static_cast<u32>(mgr.crt_at_quick_exit(m.arg_ptr(0))));
}

// ---- vcruntime telemetry triggers ---------------------------------------
//
// MSVC emits calls to these around main() so the CRT can report process
// lifetime to Microsoft's telemetry channel. There is nothing to report
// and nowhere to report it, but they must exist and return cleanly: they
// bracket main, so a missing-export stub sits directly on the startup path
// of every MSVC-built binary.
void msvcrt_telemetry_trigger(Marshaler& m) { (void)m.arg(0); }

// ---- void _lock(int locknum) / void _unlock(int locknum) ---------------
//
// msvcrt's CRT lock table: each number names one recursive lock (a
// CRITICAL_SECTION in msvcrt) that _lock enters and _unlock leaves, owned by
// the calling thread. The table is guest-visible ABI: mingw-w64's
// _lock_file links into every mingw binary and locks _iob[i] (i < 20) with
// _lock(_STREAM_LOCKS + i), _STREAM_LOCKS = 16, so stdout/stderr writers on
// different threads exclude each other only through these.
class CrtLockTable {
public:
    void lock(i32 number) {
        Slot& slot = slot_for(number);
        const std::thread::id self = std::this_thread::get_id();
        std::unique_lock<std::mutex> guard(slot.mutex);
        if (slot.depth != 0 && slot.owner == self) {
            ++slot.depth;
            return;
        }
        slot.released.wait(guard, [&slot] { return slot.depth == 0; });
        slot.owner = self;
        slot.depth = 1;
    }

    void unlock(i32 number) {
        Slot& slot = slot_for(number);
        {
            std::lock_guard<std::mutex> guard(slot.mutex);
            // Like LeaveCriticalSection, a release does not check the owner;
            // an unbalanced release of a free lock leaves it free.
            if (slot.depth == 0 || --slot.depth != 0) return;
            slot.owner = {};
        }
        slot.released.notify_one();
    }

private:
    struct Slot {
        std::mutex mutex;
        std::condition_variable released;
        std::thread::id owner;
        u32 depth{0};
    };

    Slot& slot_for(i32 number) {
        std::lock_guard<std::mutex> guard(m_table_mutex);
        auto& slot = m_slots[number];
        if (!slot) slot = std::make_unique<Slot>();
        return *slot;
    }

    std::mutex m_table_mutex;
    std::unordered_map<i32, std::unique_ptr<Slot>> m_slots;
};

CrtLockTable& crt_lock_table() {
    static CrtLockTable* table = new CrtLockTable();  // outlives exit-time guests
    return *table;
}

void msvcrt_lock(Marshaler& m) {
    crt_lock_table().lock(static_cast<i32>(m.arg(0)));
}

void msvcrt_unlock(Marshaler& m) {
    crt_lock_table().unlock(static_cast<i32>(m.arg(0)));
}

// ---- __CxxFrameHandler3 -- MSVC C++ exception personality routine -----
//
// ABI (32-bit x86):
//   eax            = FuncInfo* (set by the __ehhandler thunk: `mov eax, FI; jmp __CxxFrameHandler3`)
//   [esp+ 0]       = return address (back to dispatcher's run_guest_callback)
//   [esp+ 4]       = EXCEPTION_RECORD*
//   [esp+ 8]       = EstablisherFrame (= EH registration node on guest stack)
//   [esp+12]       = CONTEXT*
//   [esp+16]       = DispatcherContext* (unused for our purposes)
//
// The x86 dispatcher (seh_dispatch32) recognises a frame whose handler
// reaches this export and dispatches it itself, catch entry included, so a
// call here is normally the unwinding pass, which runs the frame's
// UnwindMap. A dispatch call that finds a catch installs the catch
// parameter, patches the CONTEXT to resume at the catch handler and returns
// ExceptionContinueExecution; on no match we return ExceptionContinueSearch.
//
// __CxxFrameHandler is the same x86 personality for every FuncInfo
// version (magic 0x19930520 / 0x19930521 / 0x19930522): the hosted engine
// (dispatch_cxx_exception_32) reads the fields each version defines. The
// x64 personalities take (EXCEPTION_RECORD*, EstablisherFrame, CONTEXT*,
// DISPATCHER_CONTEXT*) and an image-relative FuncInfo, which the hosted
// engine does not handle: they continue the search and say so once.
void msvcrt_CxxFrameHandler(Marshaler& m) {
    auto* cpu = m.cpu();
    if (!cpu) { m.set_return(1); return; }
    if (m.cpu_is_64bit()) {
        static std::once_flag once;
        std::call_once(once, [] {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED msvcrt!__CxxFrameHandler: x64 "
                                 "C++ frame handling (ExceptionContinueSearch)\n");
        });
        m.set_return(1);  // ExceptionContinueSearch
        return;
    }

    u32 func_info       = static_cast<u32>(cpu->gpr.rax);
    u32 exc_rec_addr    = static_cast<u32>(m.arg(0));
    u32 frame_addr      = static_cast<u32>(m.arg(1));
    u32 ctx_rec_addr    = static_cast<u32>(m.arg(2));

    VITREO_TRACE("[cxx_eh] __CxxFrameHandler3 fi=0x%08x erec=0x%08x frame=0x%08x ctx=0x%08x\n",
                 func_info, exc_rec_addr, frame_addr, ctx_rec_addr);

    if (func_info == 0 || exc_rec_addr == 0 || ctx_rec_addr == 0) {
        m.set_return(1); // ContinueSearch
        return;
    }

    // An unwind (RtlUnwind past this frame, for a catch further out or a
    // plain __except) runs the frame's whole UnwindMap.
    constexpr u32 kExceptionUnwind = 0x2 | 0x4;  // UNWINDING | EXIT_UNWIND
    const u32 flags =
        m.memory().read_u32(exc_rec_addr + cpu::EREC32_FLAGS).value_or(0);
    if ((flags & kExceptionUnwind) != 0) {
        if (!unwind_cxx_frame_for_exception_32(m.memory(), func_info,
                                               frame_addr, exc_rec_addr,
                                               cxx_guest_calls())) {
            std::fprintf(stderr,
                "[cxx_eh] __CxxFrameHandler3: unwinding frame 0x%08x "
                "(FuncInfo 0x%08x) stopped early\n",
                frame_addr, func_info);
        }
        m.set_return(1); // ContinueSearch
        return;
    }

    CxxDispatchResult r = dispatch_cxx_exception_32(
        m.memory(), func_info, frame_addr, exc_rec_addr, ctx_rec_addr);

    if (!r.match) {
        m.set_return(1); // ContinueSearch -- let the next frame try
        return;
    }

    VITREO_TRACE("[cxx_eh] match: handler=0x%08x dispCatchObj=%d tryHigh=%d\n",
                 r.handler_addr, r.disp_catch_obj, r.try_high);

    if (!install_catch_param_32(m.memory(), r, frame_addr)) {
        VITREO_TRACE("[cxx_eh] install_catch_param_32 failed — falling through\n");
        m.set_return(1);
        return;
    }
    patch_context_for_catch_32(m.memory(), r, frame_addr, ctx_rec_addr);

    // ExceptionContinueExecution (0) -- dispatcher restores CONTEXT
    // and resumes execution at the catch handler.
    m.set_return(0);
}

// VC14+ vcruntime140 exception / RTTI helpers (cdecl). Missing-export
// stubs return 0xFFFFFFFF, which corrupts `__std_exception_data` and makes
// `std::uncaught_exceptions()` look nonzero.
void msvcrt_uncaught_exception(Marshaler& m) {
    m.set_return(cxx_uncaught_exception() ? 1 : 0);
}

void msvcrt_uncaught_exceptions(Marshaler& m) {
    m.set_return(static_cast<u32>(cxx_uncaught_exceptions()));
}

void msvcrt_current_exception(Marshaler& m) {
    // Learn: current_exception is null when none is being handled.
    m.set_return(0);
}

void msvcrt_current_exception_context(Marshaler& m) { m.set_return(0); }

// void __std_type_info_destroy_list(__type_info_node* root)
//
// Frees the list of `type_info::name()` buffers the CRT cached, hanging
// off a sentinel head node: `struct __type_info_node { void* _MemPtr;
// __type_info_node* _Next; }`. The head itself is static storage and is
// only unlinked.
void msvcrt_std_type_info_destroy_list(Marshaler& m, CrtMemoryManager& mgr) {
    const GuestAddr root = m.arg_ptr(0);
    if (root == 0) return;
    const usize ptr_size = m.cpu_is_64bit() ? 8u : 4u;
    auto next = m.read_ptr(root + ptr_size);
    if (next.is_err()) return;
    GuestAddr node = static_cast<GuestAddr>(next.value());
    // Guest-owned list; stop rather than spin if it is corrupt.
    for (u32 guard = 0; node != 0 && guard < 100000u; ++guard) {
        auto mem_ptr = m.read_ptr(node);
        auto node_next = m.read_ptr(node + ptr_size);
        if (mem_ptr.is_ok() && mem_ptr.value() != 0) {
            mgr.crt_free(static_cast<GuestAddr>(mem_ptr.value()));
        }
        mgr.crt_free(node);
        if (node_next.is_err()) break;
        node = static_cast<GuestAddr>(node_next.value());
    }
    (void)m.write_ptr(root + ptr_size, 0);
}

// ---- type_info::~type_info() -------------------------------------------
// x86 ??1type_info@@UAE@XZ (thiscall, `this` in ECX) and x64
// ??1type_info@@UEAA@XZ (`this` in RCX). msvcrt's destructor releases the
// undecorated-name buffer type_info::name() cached in the member after
// the vfptr ({vfptr, _M_data, _M_d_name[]}), then clears it.
void msvcrt_type_info_dtor(Marshaler& m, CrtMemoryManager& mgr) {
    if (!m.has_cpu()) return;
    const bool x64 = m.cpu_is_64bit();
    const GuestAddr self = x64 ? m.arg_ptr(0)
                               : static_cast<GuestAddr>(m.cpu()->gpr.rcx & 0xFFFFFFFFu);
    if (self == 0) return;
    const GuestAddr cell = self + (x64 ? 8u : 4u);
    const auto cached = m.read_ptr(cell);
    if (cached.is_ok() && cached.value() != 0) {
        mgr.crt_free(static_cast<GuestAddr>(cached.value()));
        (void)m.write_ptr(cell, 0);
    }
}

// ---- const char* type_info::name() const --------------------------------
// x86 ?name@type_info@@QBEPBDXZ (thiscall, `this` in ECX) and x64
// ?name@type_info@@QEBAPEBDXZ (`this` in RCX). The undecorated text is
// computed once, malloc'd and cached in the member after the vfptr, which
// the destructor above frees; later calls return the cached pointer
// (crt_legacy_exports_probe: the returned pointer is the cached one). The
// text itself is msvcrt_type_info_name (crt_type_name.hpp).
void msvcrt_type_info_name_member(Marshaler& m, CrtMemoryManager& mgr) {
    if (!m.has_cpu()) return;
    static std::mutex name_lock;  // msvcrt's _TYPEINFO_NAME lock
    const bool x64 = m.cpu_is_64bit();
    const GuestAddr self = x64 ? m.arg_ptr(0)
                               : static_cast<GuestAddr>(m.cpu()->gpr.rcx & 0xFFFFFFFFu);
    const GuestAddr cell = self + (x64 ? 8u : 4u);
    std::lock_guard lock(name_lock);
    const auto cached = m.read_ptr(cell);
    if (cached.is_err()) {
        (void)m.raise_access_violation(false, cell);
        return;
    }
    if (cached.value() != 0) {
        m.set_return(cached.value());
        return;
    }
    const auto decorated = m.read_ansi_string(cell + (x64 ? 8u : 4u));
    if (decorated.is_err()) {
        (void)m.raise_access_violation(false, cell);
        return;
    }
    const std::string text = msvcrt_type_info_name(decorated.value());
    const GuestAddr copy = mgr.crt_malloc(text.size() + 1);
    if (copy == 0 || m.write_ansi_string(copy, text).is_err()) {
        if (copy != 0) mgr.crt_free(copy);
        m.set_return(0);
        return;
    }
    (void)m.write_ptr(cell, copy);
    m.set_return(copy);
}

// _EH_prolog (x86 only): the C++ EH frame prologue VC6 code calls with
// EAX = the function's EH handler. msvcrt's body (crt_legacy_exports_probe
// _EH_prolog bytes) is
//   push -1; push eax; mov eax,fs:[0]; push eax; mov eax,[esp+0Ch]
//   mov fs:[0],esp; mov [esp+0Ch],ebp; lea ebp,[esp+0Ch]; push eax; ret
// so with E = ESP at entry (holding the return address R): the frame
// {prev, handler, -1, saved EBP} lands at E-12..E, FS:[0] = E-12,
// EBP = E, EAX = R, and execution resumes at R with ESP = E-12. A push
// onto unmapped stack faults like the pushes it stands for.
void msvcrt_EH_prolog(Marshaler& m) {
    auto* cpu = m.cpu();
    if (cpu == nullptr || m.cpu_is_64bit()) return;
    const u32 entry_sp = static_cast<u32>(cpu->gpr.rsp);
    const auto ret = m.read_u32(entry_sp);
    if (ret.is_err()) {
        (void)m.raise_access_violation(false, entry_sp);
        return;
    }
    const GuestAddr fs0 = static_cast<GuestAddr>(cpu->seg.fs_desc.base);
    const auto previous = m.read_u32(fs0);
    if (previous.is_err()) {
        (void)m.raise_access_violation(false, fs0);
        return;
    }
    const u32 frame = entry_sp - 12;
    if (m.write_u32(entry_sp - 4, 0xFFFFFFFFu).is_err() ||
        m.write_u32(entry_sp - 8, static_cast<u32>(cpu->gpr.rax)).is_err() ||
        m.write_u32(frame, previous.value()).is_err()) {
        (void)m.raise_access_violation(true, frame);
        return;
    }
    (void)m.write_u32(entry_sp, static_cast<u32>(cpu->gpr.rbp));
    (void)m.write_u32(fs0, frame);
    cpu->gpr.rbp = entry_sp;
    cpu->gpr.rax = ret.value();
    cpu->gpr.rsp = frame;
    cpu->rip = ret.value();
    cpu->thunk_control_transfer = true;
}

// char* __unDName(char* out, const char* name, int max_length,
//                 void* (*alloc)(size_t), void (*free)(void*),
//                 unsigned short flags)
// The undecorator behind type_info::name and UnDecorateSymbolName
// (measured, crt_s6_missing_probe): with no allocator it returns NULL; a
// name that is not decorated (no leading '?') comes back unchanged, in
// `out` or in a block from `alloc`. Decorated names need a complete MSVC
// undecorator, which Vitreo does not have: those fail with NULL and an
// UNIMPLEMENTED line rather than an approximate rendering.
void msvcrt_unDName(Marshaler& m, CrtMemoryManager& mgr) {
    const GuestAddr out = m.arg_ptr(0);
    const GuestAddr name = m.arg_ptr(1);
    const i32 max_length = static_cast<i32>(m.arg(2));
    const GuestAddr alloc = m.arg_ptr(3);
    if (alloc == 0 || name == 0) {
        m.set_return(0);
        return;
    }
    auto text = m.read_ansi_string(name);
    if (text.is_err()) {
        m.set_return(0);
        return;
    }
    if (!text.value().empty() && text.value()[0] == '?') {
        static std::once_flag once;
        std::call_once(once, [] {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED msvcrt!__unDName: "
                                 "decorated-name undecoration\n");
        });
        m.set_return(0);
        return;
    }
    std::string value = text.value();
    GuestAddr dest = out;
    if (dest == 0) {
        const u64 size = value.size() + 1;
        dest = static_cast<GuestAddr>(mgr.call_guest(alloc, &size, 1));
        if (dest == 0) {
            m.set_return(0);
            return;
        }
    } else if (max_length > 0 && value.size() >= static_cast<usize>(max_length)) {
        value.resize(static_cast<usize>(max_length) - 1);
    }
    (void)m.write_ansi_string(dest, value);
    m.set_return(dest);
}

// char* __unDNameEx(char* out, const char* name, int max_length,
//                   void* (*alloc)(size_t), void (*free)(void*),
//                   char* (*get_parameter)(long), unsigned flags)
// __unDName with a template-parameter callback. Measured
// (tests/winapi/msvcrt/oracle/crt_m1c_probe "r" rows, both DLLs, x86 and
// x64): NULL allocator -> NULL; a name without a leading '?' comes back
// unchanged, the empty name as " ?? "; with an `out` buffer the text is
// cut to max_length - 1 characters. Decorated names need the full MSVC
// undecorator, which Vitreo lacks: NULL plus a one-time UNIMPLEMENTED line
// rather than an approximate rendering (as __unDName above).
void msvcrt_unDNameEx(Marshaler& m, CrtMemoryManager& mgr) {
    const GuestAddr out = m.arg_ptr(0);
    const GuestAddr name = m.arg_ptr(1);
    const i32 max_length = static_cast<i32>(m.arg(2));
    const GuestAddr alloc = m.arg_ptr(3);
    if (alloc == 0 || name == 0) {
        m.set_return(0);
        return;
    }
    auto text = m.read_ansi_string(name);
    if (text.is_err()) {
        m.set_return(0);
        return;
    }
    if (!text.value().empty() && text.value()[0] == '?') {
        static std::once_flag once;
        std::call_once(once, [] {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED msvcrt!__unDNameEx: "
                                 "decorated-name undecoration\n");
        });
        m.set_return(0);
        return;
    }
    std::string value = text.value().empty() ? std::string(" ?? ") : text.value();
    GuestAddr dest = out;
    if (dest == 0) {
        const u64 size = value.size() + 1;
        dest = static_cast<GuestAddr>(mgr.call_guest(alloc, &size, 1));
        if (dest == 0) {
            m.set_return(0);
            return;
        }
    } else if (max_length > 0 && value.size() >= static_cast<usize>(max_length)) {
        value.resize(static_cast<usize>(max_length) - 1);
    }
    (void)m.write_ansi_string(dest, value);
    m.set_return(dest);
}

// int _abnormal_termination(void) (x86 msvcrt.dll): nonzero only inside a
// __finally block that _local_unwind2 runs during an unwind. Vitreo has no
// _local_unwind2 and its _except_handler3 does not run termination
// handlers while unwinding, so every __finally Vitreo can reach is the
// normal fall-through, which is 0 (measured outside any handler: 0).
void msvcrt_abnormal_termination(Marshaler& m) { m.set_return(0); }

// ---- _purecall -- pure virtual call handler (raise fatal exception) -------
void msvcrt_purecall(Marshaler& m) {
    std::fprintf(stderr, "[crt] _purecall — pure virtual function call in guest, raising fatal exception\n");
    auto* cpu = m.cpu();
    if (cpu) {
        cpu->pending_raise.active = true;
        cpu->pending_raise.code = 0xC0000420u; // STATUS_ASSERTION_FAILURE
        cpu->pending_raise.flags = 1;           // EXCEPTION_NONCONTINUABLE
        cpu->pending_raise.num_args = 0;
    }
    m.set_return(0);
}

// _purecall_handler / _invalid_parameter_handler process state.
// Initial previous handler is nullptr (0), matching the CRT before any
// custom handler is installed.
GuestAddr s_purecall_handler = 0;

// _purecall_handler _set_purecall_handler(_purecall_handler handler)
void msvcrt_set_purecall_handler(Marshaler& m) {
    const GuestAddr previous = s_purecall_handler;
    s_purecall_handler = m.arg_ptr(0);
    m.set_return(previous);
}

// _invalid_parameter_handler _set_invalid_parameter_handler(
//     _invalid_parameter_handler handler)
// The handler is consulted by every parameter-validation failure
// (CrtMemoryManager::invalid_parameter), so it lives in the manager.
void msvcrt_set_invalid_parameter_handler(Marshaler& m, CrtMemoryManager& mgr) {
    m.set_return(mgr.exchange_invalid_parameter_handler(m.arg_ptr(0)));
}

void msvcrt_get_invalid_parameter_handler(Marshaler& m, CrtMemoryManager& mgr) {
    m.set_return(mgr.invalid_parameter_handler());
}

// Microsoft UCRT: the thread-local handler overrides the process-wide
// invalid-parameter handler for CRT calls made by the current thread. The
// setter returns the handler previously installed on this thread.
// https://learn.microsoft.com/cpp/c-runtime-library/reference/
// set-invalid-parameter-handler-set-thread-local-invalid-parameter-handler
void msvcrt_set_thread_local_invalid_parameter_handler(Marshaler& m, CrtMemoryManager& mgr) {
    m.set_return(
        mgr.exchange_thread_invalid_parameter_handler(m.arg_ptr(0)));
}

void msvcrt_get_thread_local_invalid_parameter_handler(Marshaler& m, CrtMemoryManager& mgr) {
    m.set_return(mgr.thread_invalid_parameter_handler());
}

// void _crt_debugger_hook(int reserved) -- debug CRT probe; release no-op.
void msvcrt_crt_debugger_hook(Marshaler& m) {
    (void)m.arg(0);
    m.set_return(0);
}

// type_info::_type_info_dtor_internal_method -- no-op thiscall (this in ECX).
void msvcrt_type_info_dtor_internal_method(Marshaler& /*m*/) {}

// ---- _ultow (3 args: value, str, radix) ---------------------------------
void msvcrt_ultow(Marshaler& m) {
    u32 value  = static_cast<u32>(m.arg(0));
    GuestAddr str = m.arg_ptr(1);
    u32 radix  = static_cast<u32>(m.arg(2));

    if (str == 0 || radix < 2 || radix > 36) {
        m.set_return(0);
        return;
    }

    // Convert to digits (reverse order), then write to guest.
    u16 buf[34];  // max 32 digits + sign + NUL
    int pos = 0;
    u32 v = value;
    if (v == 0) {
        buf[pos++] = u'0';
    } else {
        while (v != 0) {
            u32 digit = v % radix;
            buf[pos++] = static_cast<u16>(digit < 10 ? '0' + digit
                                                     : 'a' + digit - 10);
            v /= radix;
        }
    }
    // Write reversed + NUL.
    for (int i = 0; i < pos; ++i) {
        (void)m.write_u16(str + static_cast<GuestAddr>(i * 2),
                          buf[pos - 1 - i]);
    }
    (void)m.write_u16(str + static_cast<GuestAddr>(pos * 2), 0);

    m.set_return(str);
}

// ---- _memicmp (3 args: buf1, buf2, count) -- case-insensitive compare ----
void msvcrt_memicmp(Marshaler& m) {
    GuestAddr buf1  = m.arg_ptr(0);
    GuestAddr buf2  = m.arg_ptr(1);
    u64 count       = m.arg(2);

    for (u64 i = 0; i < count; ++i) {
        auto a = m.read_u8(buf1 + i);
        auto b = m.read_u8(buf2 + i);
        if (a.is_err() || b.is_err()) { m.set_return(0); return; }
        u8 ca = a.value();
        u8 cb = b.value();
        // ASCII tolower
        if (ca >= 'A' && ca <= 'Z') ca += 32;
        if (cb >= 'A' && cb <= 'Z') cb += 32;
        if (ca != cb) {
            m.set_return(static_cast<u64>(
                static_cast<i32>(ca) - static_cast<i32>(cb)));
            return;
        }
    }
    m.set_return(0);
}

// ---- _errno (0 args) -- return pointer to errno --------------------------
void msvcrt_errno(Marshaler& m, CrtMemoryManager& mgr) {
    m.set_return(mgr.errno_addr());
}

// ---- __doserrno (0 args) -- return pointer to _doserrno ------------------
// Learn: `int* __doserrno(void)`. Callers dereference the result without
// checking it -- the UCRT's own `_set_doserrno` is `*__doserrno() = value`,
// which is a bare `mov dword ptr [rax], imm`. With this export missing the
// generic stub returned the 0xFFFFFFFF sentinel and that store faulted.
void msvcrt_doserrno(Marshaler& m, CrtMemoryManager& mgr) {
    m.set_return(mgr.doserrno_addr());
}

// UCRT errno accessors share the calling guest thread's pointer exports.
// On Windows, NULL getters invoke the handler and return EINVAL but
// preserve errno, contrary to the Learn page's errno-assignment prose.
template <bool dos>
void msvcrt_set_errno_value(Marshaler& m, CrtMemoryManager& mgr) {
    if (dos) mgr.set_doserrno(static_cast<u32>(m.arg(0)));
    else mgr.set_errno(static_cast<u32>(m.arg(0)));
    m.set_return(0);
}

template <bool dos>
void msvcrt_get_errno_value(Marshaler& m, CrtMemoryManager& mgr) {
    const GuestAddr output = m.arg_ptr(0);
    if (output == 0) {
        (void)mgr.invalid_parameter();
        m.set_return(kErrnoInvalidArgument);
        return;
    }
    const GuestAddr source = dos ? mgr.doserrno_addr() : mgr.errno_addr();
    const u32 value = m.read_u32(source).value_or(0);
    if (m.write_u32(output, value).is_err()) {
        if (auto* cpu = m.cpu()) {
            cpu->pending_raise.active = true;
            cpu->pending_raise.code = kErrnoAccessViolation;
            cpu->pending_raise.flags = 0;
            cpu->pending_raise.num_args = 2;
            cpu->pending_raise.args[0] = kErrnoWriteFault;
            cpu->pending_raise.args[1] = output;
        }
        return;
    }
    m.set_return(0);
}

// ---- _except_handler3 (4 args, cdecl) -- x86 __try/__except personality
//
// Microsoft Learn: locate a scope-table handler for this exception.
// ContinueSearch if none matches. If a handler is selected, transfer
// into the __except block via the dispatcher's CONTEXT (same Continue
// Execution path as __CxxFrameHandler3) rather than returning to the
// faulting instruction.
void msvcrt_except_handler3(Marshaler& m, CrtMemoryManager& mgr) {
    const u32 erec  = static_cast<u32>(m.arg(0));
    const u32 frame = static_cast<u32>(m.arg(1));
    const u32 ctx   = static_cast<u32>(m.arg(2));
    auto* cpu = m.cpu();
    if (erec == 0 || frame == 0 || ctx == 0 || cpu == nullptr) {
        m.set_return(1);
        return;
    }

    // EXCEPTION_POINTERS lives on this personality's stack, not in
    // the parent's [ebp-24] saved-ESP slot. ESP still points at the
    // cdecl return address; eight bytes below that are unused.
    const u32 pointers_storage =
        (static_cast<u32>(cpu->sp()) - 8u) & ~3u;
    install_eh3_exception_pointers(
        m.memory(), frame, erec, ctx, pointers_storage);
    const Eh3DispatchResult r = dispatch_except_handler3_32(
        m.memory(), frame, erec,
        [&mgr](GuestAddr filter, u32 parent_ebp) {
            return mgr.call_seh_filter(filter, parent_ebp);
        });

    if (r.continue_execution) {
        m.set_return(0);
        return;
    }
    if (!r.handled || r.handler_addr == 0) {
        m.set_return(1);
        return;
    }

    eh3_unlink_frames_above(*cpu, m.memory(), frame);
    patch_context_for_eh3_handler(m.memory(), frame, ctx, r);
    m.set_return(0);
}

// ---- free (1 arg: ptr) -- delegate to crt_free --------------------------
void msvcrt_free_late(Marshaler& m, CrtMemoryManager& mgr) {
    auto ptr = static_cast<GuestAddr>(m.arg(0));
    mgr.crt_free(ptr);
}

// void __cdecl __clean_type_info_names_internal(void)
// CRT shutdown frees the type_info name cache. Vitreo does not allocate
// that cache, so the cleanup has nothing to release.
void msvcrt_clean_type_info_names_internal(Marshaler& m) { (void)m; }

// int __cdecl __CppXcptFilter(unsigned long xcptnum, PEXCEPTION_POINTERS)
// A C++ exception (0xE06D7363) that escapes to the CRT filter terminates
// the process. Every other code continues the search.
void msvcrt_CppXcptFilter(Marshaler& m, CrtMemoryManager& mgr) {
    constexpr u32 EXCEPTION_CPP_MSVC = 0xE06D7363u;
    constexpr u32 EXCEPTION_CONTINUE_SEARCH = 0;
    constexpr u32 EXCEPTION_EXECUTE_HANDLER = 1;
    const u32 code = static_cast<u32>(m.arg(0));
    if (code != EXCEPTION_CPP_MSVC) {
        m.set_return(EXCEPTION_CONTINUE_SEARCH);
        return;
    }
    mgr.terminate_process(3);
    m.set_return(EXCEPTION_EXECUTE_HANDLER);
}

// UCRT heap/new_handler.cpp: _set_new_handler returns the previous
// handler; _callnewh calls the installed one with the request size and
// returns 1 only when it returned nonzero ("try again"), else 0.
void msvcrt_set_new_handler(Marshaler& m, CrtMemoryManager& mgr) {
    m.set_return(mgr.exchange_new_handler(m.arg_ptr(0)));
}

void msvcrt_query_new_handler(Marshaler& m, CrtMemoryManager& mgr) {
    m.set_return(mgr.new_handler());
}

void msvcrt_callnewh(Marshaler& m, CrtMemoryManager& mgr) {
    const GuestAddr handler = mgr.new_handler();
    if (handler == 0) {
        m.set_return(0);
        return;
    }
    const u64 size = m.arg(0);
    const u64 result = mgr.call_guest(handler, &size, 1);
    m.set_return(static_cast<u32>(result) != 0 ? 1u : 0u);
}

// Every entry up to add_crt_exception_class_exports, in registration order.
constexpr ExportRow<CrtMemoryManager> kCrtMemoryExportsA[] = {
    row<CrtMemoryManager, msvcrt_malloc>("malloc", 0, 0),
    row<CrtMemoryManager, msvcrt_free>("free", 0, 0),
    row<CrtMemoryManager, msvcrt_calloc>("calloc", 0, 0),
    row<CrtMemoryManager, msvcrt_calloc_crt>("_calloc_crt", 0, 0),
    row<CrtMemoryManager, msvcrt_realloc>("realloc", 0, 0),
    row<CrtMemoryManager, msvcrt_recalloc>("_recalloc", 0, 0),
    row<CrtMemoryManager, msvcrt_get_heap_handle>("_get_heap_handle", 0, 0),
    row<CrtMemoryManager, msvcrt_heapchk>("_heapchk", 0, 0),
    row<CrtMemoryManager, msvcrt_heapmin>("_heapmin", 0, 0),
    row<CrtMemoryManager, msvcrt_msize>("_msize", 0, 0),
    row<CrtMemoryManager, msvcrt_expand>("_expand", 0, 0),
    row<CrtMemoryManager, msvcrt_qsort>("qsort", 0, 0),
    row<CrtMemoryManager, msvcrt_bsearch>("bsearch", 0, 0),
    row<CrtMemoryManager, msvcrt_bsearch_s>("bsearch_s", 0, 0),
    row<CrtMemoryManager, msvcrt_lfind>("_lfind", 0, 0),
    row<CrtMemoryManager, msvcrt_swab>("_swab", 0, 0),
    row<CrtMemoryManager, msvcrt_qsort_s>("qsort_s", 0, 0),
    // MSVC x86 and x64 spellings of operator new / new[] and delete / delete[].
    row<CrtMemoryManager, msvcrt_operator_new>("??2@YAPAXI@Z", 0, 0),
    row<CrtMemoryManager, msvcrt_operator_new>("??_U@YAPAXI@Z", 0, 0),
    row<CrtMemoryManager, msvcrt_operator_new>("??2@YAPEAX_K@Z", 0, 0),
    row<CrtMemoryManager, msvcrt_operator_new>("??_U@YAPEAX_K@Z", 0, 0),
    row<CrtMemoryManager, msvcrt_operator_delete>("??3@YAXPAX@Z", 0, 0),
    row<CrtMemoryManager, msvcrt_operator_delete>("??_V@YAXPAX@Z", 0, 0),
    row<CrtMemoryManager, msvcrt_operator_delete>("??3@YAXPEAX@Z", 0, 0),
    row<CrtMemoryManager, msvcrt_operator_delete>("??_V@YAXPEAX@Z", 0, 0),
    row<CrtMemoryManager, msvcrt_wcstok>("wcstok", 0, 0),
    row<CrtMemoryManager, msvcrt_onexit>("_onexit", 0, 0),
    row<CrtMemoryManager, msvcrt_dllonexit>("__dllonexit", 0, 0),
    row<CrtMemoryManager, msvcrt_initialize_onexit_table>("_initialize_onexit_table", 0, 0),
    row<CrtMemoryManager, msvcrt_register_onexit_function>("_register_onexit_function", 0, 0),
    row<CrtMemoryManager, msvcrt_execute_onexit_table>("_execute_onexit_table", 0, 0),
    row<CrtMemoryManager, msvcrt_crt_atexit>("_crt_atexit", 0, 0),
    row<CrtMemoryManager, msvcrt_crt_at_quick_exit>("_crt_at_quick_exit", 0, 0),
    row<CrtMemoryManager, msvcrt_telemetry_trigger>("__telemetry_main_invoke_trigger", 0, 0),
    row<CrtMemoryManager, msvcrt_telemetry_trigger>("__telemetry_main_return_trigger", 0, 0),
    row<CrtMemoryManager, msvcrt_telemetry_trigger>("__telemetry_main_log_trigger", 0, 0),
    row<CrtMemoryManager, msvcrt_lock>("_lock", 0, 0),
    row<CrtMemoryManager, msvcrt_unlock>("_unlock", 0, 0),
    // 2 args x 4 bytes (__stdcall)
    row<CrtMemoryManager, cxx_throw_exception>("_CxxThrowException", 0, 8),
    row<CrtMemoryManager, msvcrt_CxxFrameHandler>("__CxxFrameHandler3", 0, 0),
    row<CrtMemoryManager, msvcrt_CxxFrameHandler>("__CxxFrameHandler", 0, 0),
    // VC14+ vcruntime140 exception / RTTI helpers (cdecl).
    row<CrtMemoryManager, std_exception_copy>("__std_exception_copy", 0, 0),
    row<CrtMemoryManager, std_exception_destroy>("__std_exception_destroy", 0, 0),
    row<CrtMemoryManager, msvcrt_uncaught_exception>("__uncaught_exception", 0, 0),
    row<CrtMemoryManager, msvcrt_uncaught_exceptions>("__uncaught_exceptions", 0, 0),
    row<CrtMemoryManager, msvcrt_current_exception>("__current_exception", 0, 0),
    row<CrtMemoryManager, msvcrt_current_exception_context>("__current_exception_context", 0, 0),
    row<CrtMemoryManager, std_type_info_name>("__std_type_info_name", 0, 0),
    row<CrtMemoryManager, std_type_info_compare>("__std_type_info_compare", 0, 0),
    // Learn: https://learn.microsoft.com/en-us/cpp/cpp/dynamic-cast-operator
    // The RTTI entry points the compiler emits for `dynamic_cast` / `typeid`
    // on polymorphic types. A missing-export stub answers 0xFFFFFFFF, which
    // reads as a *successful* cast to an unmapped address, so the guest skips
    // its NULL check and dereferences it.
    row<CrtMemoryManager, rt_dynamic_cast>("__RTDynamicCast", 0, 0),
    row<CrtMemoryManager, rt_typeid>("__RTtypeid", 0, 0),
    row<CrtMemoryManager, rt_cast_to_void>("__RTCastToVoid", 0, 0),
    row<CrtMemoryManager, adjust_pointer_export>("__AdjustPointer", 0, 0),
    row<CrtMemoryManager, msvcrt_std_type_info_destroy_list>("__std_type_info_destroy_list", 0, 0),
    row<CrtMemoryManager, msvcrt_type_info_dtor>("??1type_info@@UAE@XZ", 0, 0),
    row<CrtMemoryManager, msvcrt_type_info_name_member>("?name@type_info@@QBEPBDXZ", 0, 0),
    row<CrtMemoryManager, msvcrt_type_info_name_member>("?name@type_info@@QEBAPEBDXZ", 0, 0),
    row<CrtMemoryManager, msvcrt_EH_prolog>("_EH_prolog", 0, 0),
    row<CrtMemoryManager, msvcrt_unDName>("__unDName", 0, 0),
    row<CrtMemoryManager, msvcrt_unDNameEx>("__unDNameEx", 0, 0),
    row<CrtMemoryManager, msvcrt_abnormal_termination>("_abnormal_termination", 0, 0),
    row<CrtMemoryManager, msvcrt_type_info_dtor>("??1type_info@@UEAA@XZ", 0, 0),
};

// From _purecall through __CppXcptFilter, in registration order.
constexpr ExportRow<CrtMemoryManager> kCrtMemoryExportsB[] = {
    row<CrtMemoryManager, msvcrt_purecall>("_purecall", 0, 0),
    row<CrtMemoryManager, msvcrt_set_purecall_handler>("_set_purecall_handler", 0, 0),
    row<CrtMemoryManager, msvcrt_set_invalid_parameter_handler>("_set_invalid_parameter_handler", 0, 0),
    row<CrtMemoryManager, msvcrt_get_invalid_parameter_handler>("_get_invalid_parameter_handler", 0, 0),
    row<CrtMemoryManager, msvcrt_set_thread_local_invalid_parameter_handler>(
        "_set_thread_local_invalid_parameter_handler", 0, 0),
    row<CrtMemoryManager, msvcrt_get_thread_local_invalid_parameter_handler>(
        "_get_thread_local_invalid_parameter_handler", 0, 0),
    row<CrtMemoryManager, msvcrt_crt_debugger_hook>("_crt_debugger_hook", 0, 0),
    row<CrtMemoryManager, msvcrt_type_info_dtor_internal_method>(
        "?_type_info_dtor_internal_method@type_info@@QAEXXZ", 0, 0),
    row<CrtMemoryManager, msvcrt_ultow>("_ultow", 0, 0),
    row<CrtMemoryManager, msvcrt_memicmp>("_memicmp", 0, 0),
    row<CrtMemoryManager, msvcrt_errno>("_errno", 0, 0),
    row<CrtMemoryManager, msvcrt_doserrno>("__doserrno", 0, 0),
    row<CrtMemoryManager, msvcrt_set_errno_value<false>>("_set_errno", 0, 0),
    row<CrtMemoryManager, msvcrt_get_errno_value<false>>("_get_errno", 0, 0),
    row<CrtMemoryManager, msvcrt_set_errno_value<true>>("_set_doserrno", 0, 0),
    row<CrtMemoryManager, msvcrt_get_errno_value<true>>("_get_doserrno", 0, 0),
    // wcstol / wcstoul are registered with the rest of the strtol family in
    // crt_string_integer_registration.cpp (one UCRT-measured parser).
    row<CrtMemoryManager, msvcrt_except_handler3>("_except_handler3", 0, 0),
    // A second "free": it wins the name; the first one keeps its slot.
    row<CrtMemoryManager, msvcrt_free_late>("free", 0, 0),
    row<CrtMemoryManager, msvcrt_clean_type_info_names_internal>(
        "__clean_type_info_names_internal", 0, 0),
    row<CrtMemoryManager, msvcrt_CppXcptFilter>("__CppXcptFilter", 0, 0),
};

// After the _*_base aliases, in registration order.
constexpr ExportRow<CrtMemoryManager> kCrtMemoryExportsC[] = {
    row<CrtMemoryManager, msvcrt_set_new_handler>("_set_new_handler", 0, 0),
    row<CrtMemoryManager, msvcrt_query_new_handler>("_query_new_handler", 0, 0),
    row<CrtMemoryManager, msvcrt_callnewh>("_callnewh", 0, 0),
};

}  // namespace

// =============================================================================
// Thunk factory
// =============================================================================

DllExports create_crt_memory_thunks(CrtMemoryManager& mgr) {
    DllExports exports;
    exports.entries.reserve(33);

    append_rows(exports, kCrtMemoryExportsA, mgr);

    // std::exception (crt_exception_class.cpp).
    add_crt_exception_class_exports(exports, mgr);

    append_rows(exports, kCrtMemoryExportsB, mgr);

    // ---- the UCRT's "base" heap entry points --------------------------------
    //
    // `malloc`/`free` and friends are thin wrappers over `_malloc_base` /
    // `_free_base`, which the UCRT also exports so that code compiled against
    // it can call the allocator without going through the public wrapper. They
    // operate on the same heap and take the same arguments, so they take the
    // same handlers here.
    //
    // These matter beyond completeness: the `_o_*` export forward row
    // (winapi/core/export_forwards.cpp) derives every
    // `_o_`-prefixed downlevel forwarder from an existing export, so a missing
    // `_free_base` also means a missing `_o__free_base`. A DLL importing that
    // then gets the missing-export stub, whose 0xFFFFFFFF is used as a heap
    // pointer -- which is how a bundled dbghelp.dll came to fault inside its own
    // DllMain, fail to load, and turn every later delay-load call into it into
    // an unhandled DELAYLOAD_MOD_NOT_FOUND (0xC06D007E).
    const auto alias_base_entry = [&exports](const char* base_name,
                                             const char* wrapper_name) {
        auto it = std::find_if(
            exports.entries.begin(), exports.entries.end(),
            [&](const ExportEntry& e) { return e.name == wrapper_name; });
        if (it == exports.entries.end()) return;
        ExportEntry copy = *it;
        copy.name = base_name;
        copy.ordinal = 0;
        exports.entries.push_back(std::move(copy));
    };

    alias_base_entry("_malloc_base", "malloc");
    alias_base_entry("_malloc_crt", "malloc");
    alias_base_entry("_free_base", "free");
    alias_base_entry("_calloc_base", "calloc");
    alias_base_entry("_realloc_base", "realloc");
    alias_base_entry("_recalloc_base", "_recalloc");
    alias_base_entry("_expand_base", "_expand");
    alias_base_entry("_msize_base", "_msize");

    append_rows(exports, kCrtMemoryExportsC, mgr);

    add_crt_aligned_exports(exports, mgr);
    return exports;
}

namespace {

// Microsoft STL <streambuf>, <xiosbase>, <ios>, <__msvc_ostream.hpp>.
// 32-bit member offsets follow that declaration order with the default
// packing (pointers 4, streamsize 8). 64-bit pointers are 8. basic_ostream
// and basic_istream virtually inherit basic_ios; the ios subobject is
// reached through the MSVC vbtable stored after the vfptr.
constexpr u32 kGoodbit = 0;
constexpr u32 kEofbit = 1;
constexpr u32 kFailbit = 2;
constexpr u32 kBadbit = 4;
constexpr u32 kUnitbuf = 0x2;
constexpr u32 kShowbase = 0x8;
constexpr u32 kShowpos = 0x20;
constexpr u32 kUppercase = 0x4;
constexpr u32 kLeft = 0x40;
constexpr u32 kInternal = 0x100;
constexpr u32 kDec = 0x200;
constexpr u32 kOct = 0x400;
constexpr u32 kHex = 0x800;

struct IosOff {
    u32 state;
    u32 except;
    u32 fmt;
    u32 wide;
    u32 strbuf;
    u32 tie;
    u32 fill;
    u32 ipnext;
    u32 ipcount;
    u32 ignext;
    u32 igcount;
    u32 vbptr;
};

[[nodiscard]] IosOff ios_off(bool wide) {
    if (wide) {
        return {8, 12, 16, 32, 64, 72, 80, 64, 96, 56, 88, 8};
    }
    return {4, 8, 12, 24, 48, 52, 56, 32, 48, 28, 44, 4};
}

[[nodiscard]] GuestAddr this_of(Marshaler& m) {
    if (m.cpu_is_64bit()) return m.arg_ptr(0);
    return m.cpu() ? static_cast<GuestAddr>(m.cpu()->gpr.rcx & 0xFFFFFFFFu) : 0;
}

[[nodiscard]] GuestAddr read_ptr(Marshaler& m, GuestAddr addr) {
    if (addr == 0) return 0;
    if (m.cpu_is_64bit()) {
        auto v = m.read_u64(addr);
        return v.is_ok() ? v.value() : 0;
    }
    auto v = m.read_u32(addr);
    return v.is_ok() ? v.value() : 0;
}

void write_ptr(Marshaler& m, GuestAddr addr, GuestAddr value) {
    if (addr == 0) return;
    if (m.cpu_is_64bit()) (void)m.write_u64(addr, value);
    else (void)m.write_u32(addr, static_cast<u32>(value));
}

[[nodiscard]] GuestAddr ios_of_stream(Marshaler& m, GuestAddr stream) {
    // vfptr, then vbptr. vbtable[1] is the displacement from the vbptr
    // slot to the basic_ios virtual base.
    const auto off = ios_off(m.cpu_is_64bit());
    const GuestAddr vbtable = read_ptr(m, stream + off.vbptr);
    if (vbtable == 0) return stream;
    auto disp = m.read_u32(vbtable + 4);
    if (disp.is_err()) return stream;
    return static_cast<GuestAddr>(static_cast<i64>(stream + off.vbptr) +
                                  static_cast<i32>(disp.value()));
}

[[nodiscard]] u32 rdstate(Marshaler& m, GuestAddr ios) {
    auto v = m.read_u32(ios + ios_off(m.cpu_is_64bit()).state);
    return v.is_ok() ? v.value() : kBadbit;
}

void setstate_at(Marshaler& m, GuestAddr ios, u32 add) {
    const auto off = ios_off(m.cpu_is_64bit());
    u32 state = rdstate(m, ios) | add;
    if (read_ptr(m, ios + off.strbuf) == 0) state |= kBadbit;
    (void)m.write_u32(ios + off.state, state);
    auto except = m.read_u32(ios + off.except);
    if (except.is_ok() && (state & except.value()) != 0) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            std::fprintf(stderr,
                         "[vitreo] UNIMPLEMENTED msvcp80!basic_ios::setstate: "
                         "exception mask throw\n");
        }
    }
}

[[nodiscard]] i32 sputc_at(Marshaler& m, GuestAddr sb, u8 ch) {
    const auto off = ios_off(m.cpu_is_64bit());
    const GuestAddr next_cell = read_ptr(m, sb + off.ipnext);
    const GuestAddr count_cell = read_ptr(m, sb + off.ipcount);
    if (next_cell == 0 || count_cell == 0) return -1;
    const GuestAddr next = read_ptr(m, next_cell);
    auto count = m.read_u32(count_cell);
    if (next == 0 || count.is_err() || static_cast<i32>(count.value()) <= 0) return -1;
    (void)m.write_u8(next, ch);
    write_ptr(m, next_cell, next + 1);
    (void)m.write_u32(count_cell, count.value() - 1);
    return ch;
}

[[nodiscard]] i32 sputn_at(Marshaler& m, GuestAddr sb, GuestAddr src, i32 count) {
    i32 wrote = 0;
    for (i32 i = 0; i < count; ++i) {
        auto byte = m.read_u8(src + static_cast<GuestAddr>(i));
        if (byte.is_err() || sputc_at(m, sb, byte.value()) < 0) break;
        ++wrote;
    }
    return wrote;
}

[[nodiscard]] bool sentry_ok(Marshaler& m, GuestAddr stream) {
    const GuestAddr ios = ios_of_stream(m, stream);
    if ((rdstate(m, ios) & (kFailbit | kBadbit)) != 0) return false;
    const GuestAddr tie = read_ptr(m, ios + ios_off(m.cpu_is_64bit()).tie);
    if (tie != 0 && tie != stream) {
        // Tied stream flush is basic_ostream::flush. A null sync is success
        // for the base streambuf; the characters already sit in its buffer.
        (void)tie;
    }
    return (rdstate(m, ios) & (kFailbit | kBadbit)) == 0;
}

void insert_text(Marshaler& m, GuestAddr stream, std::string text) {
    const GuestAddr ios = ios_of_stream(m, stream);
    const auto off = ios_off(m.cpu_is_64bit());
    auto width = m.read_u64(ios + off.wide);
    const u64 wide = width.is_ok() ? width.value() : 0;
    auto fmt = m.read_u32(ios + off.fmt);
    const u32 flags = fmt.is_ok() ? fmt.value() : 0;
    u8 fill = static_cast<u8>(' ');
    auto fill_b = m.read_u8(ios + off.fill);
    if (fill_b.is_ok() && fill_b.value() != 0) fill = fill_b.value();
    if (wide > text.size()) {
        const std::string pad(static_cast<usize>(wide - text.size()), static_cast<char>(fill));
        if ((flags & kLeft) != 0) text += pad;
        else if ((flags & kInternal) != 0 && !text.empty() &&
                 (text[0] == '+' || text[0] == '-' || text[0] == ' '))
            text.insert(1, pad);
        else text = pad + text;
    }
    (void)m.write_u64(ios + off.wide, 0);
    const GuestAddr sb = read_ptr(m, ios + off.strbuf);
    u32 state = kGoodbit;
    if (!sentry_ok(m, stream) || sb == 0) state |= kBadbit;
    else {
        for (unsigned char ch : text) {
            if (sputc_at(m, sb, ch) < 0) {
                state |= kBadbit;
                break;
            }
        }
    }
    setstate_at(m, ios, state);
}

void msvcp80_uncaught_exception(Marshaler& m) { m.set_return(cxx_uncaught_exception() ? 1 : 0); }

// void basic_streambuf::_Lock/_Unlock -- base implementations are empty.
// filebuf overrides them virtually; this export is the base.
void msvcp80_basic_streambuf_Lock(Marshaler& /*m*/) {}

void msvcp80_basic_streambuf_Unlock(Marshaler& /*m*/) {}

void msvcp80_basic_streambuf_sputc(Marshaler& m) {
    const u8 ch = static_cast<u8>(m.cpu_is_64bit() ? m.arg(1) : m.arg(0));
    m.set_return(static_cast<u64>(static_cast<i32>(sputc_at(m, this_of(m), ch))));
}

void msvcp80_basic_streambuf_sputn(Marshaler& m) {
    const GuestAddr src = m.cpu_is_64bit() ? m.arg_ptr(1) : static_cast<GuestAddr>(m.arg(0));
    const auto count = static_cast<i32>(m.cpu_is_64bit() ? m.arg(2) : m.arg(1));
    m.set_return(static_cast<u64>(static_cast<i32>(sputn_at(m, this_of(m), src, count))));
}

void msvcp80_basic_ios_setstate(Marshaler& m) {
    const u32 add = static_cast<u32>(m.cpu_is_64bit() ? m.arg(1) : m.arg(0));
    setstate_at(m, this_of(m), add);
}

void msvcp80_basic_ostream_Osfx(Marshaler& m) {
    const GuestAddr ios = ios_of_stream(m, this_of(m));
    auto fmt = m.read_u32(ios + ios_off(m.cpu_is_64bit()).fmt);
    if ((rdstate(m, ios) & (kFailbit | kBadbit)) == 0 && fmt.is_ok() &&
        (fmt.value() & kUnitbuf) != 0) {
        const GuestAddr sb = read_ptr(m, ios + ios_off(m.cpu_is_64bit()).strbuf);
        // Base sync() returns 0. A missing buffer is badbit.
        if (sb == 0) setstate_at(m, ios, kBadbit);
    }
}

void msvcp80_basic_ostream_flush(Marshaler& m) {
    const GuestAddr self = this_of(m);
    const GuestAddr ios = ios_of_stream(m, self);
    const GuestAddr sb = read_ptr(m, ios + ios_off(m.cpu_is_64bit()).strbuf);
    if (sb != 0 && sentry_ok(m, self)) {
        // pubsync -> virtual sync. The base returns 0.
    }
    m.set_return(self);
}

void msvcp80_basic_ostream_write(Marshaler& m) {
    const GuestAddr self = this_of(m);
    const GuestAddr src = m.cpu_is_64bit() ? m.arg_ptr(1) : static_cast<GuestAddr>(m.arg(0));
    const auto count = static_cast<i32>(m.cpu_is_64bit() ? m.arg(2) : m.arg(1));
    const GuestAddr ios = ios_of_stream(m, self);
    u32 state = kGoodbit;
    if (!sentry_ok(m, self)) state |= kBadbit;
    else if (count > 0) {
        const GuestAddr sb = read_ptr(m, ios + ios_off(m.cpu_is_64bit()).strbuf);
        if (sb == 0 || sputn_at(m, sb, src, count) != count) state |= kBadbit;
    }
    setstate_at(m, ios, state);
    m.set_return(self);
}

void msvcp80_basic_ostream_insert_int(Marshaler& m) {
    const GuestAddr self = this_of(m);
    const auto value = static_cast<i32>(m.cpu_is_64bit() ? m.arg(1) : m.arg(0));
    const GuestAddr ios = ios_of_stream(m, self);
    auto fmt = m.read_u32(ios + ios_off(m.cpu_is_64bit()).fmt);
    const u32 flags = fmt.is_ok() ? fmt.value() : kDec;
    const u32 base_flags = flags & (kDec | kOct | kHex);
    unsigned long magnitude = 0;
    std::string text;
    if (base_flags == kOct || base_flags == kHex) {
        magnitude = static_cast<unsigned int>(value);
    } else if (value < 0) {
        text = "-";
        magnitude = static_cast<unsigned long>(static_cast<unsigned int>(0 - value));
    } else {
        if ((flags & kShowpos) != 0) text = "+";
        magnitude = static_cast<unsigned long>(value);
    }
    const int base = base_flags == kOct ? 8 : base_flags == kHex ? 16 : 10;
    std::string digits;
    unsigned long n = magnitude;
    do {
        const unsigned digit = static_cast<unsigned>(n % static_cast<unsigned>(base));
        const char letter = (flags & kUppercase) != 0 ? 'A' : 'a';
        digits.insert(digits.begin(), static_cast<char>(digit < 10 ? '0' + digit : letter + (digit - 10)));
        n /= static_cast<unsigned>(base);
    } while (n != 0);
    if ((flags & kShowbase) != 0 && magnitude != 0) {
        if (base == 16) text += (flags & kUppercase) != 0 ? "0X" : "0x";
        else if (base == 8) text += "0";
    }
    text += digits;
    if (sentry_ok(m, self)) insert_text(m, self, text);
    else setstate_at(m, ios, kGoodbit);
    m.set_return(self);
}

void msvcp80_basic_ostream_insert_manipulator(Marshaler& m, CrtMemoryManager& mgr) {
    const GuestAddr self = this_of(m);
    const GuestAddr fn = m.cpu_is_64bit() ? m.arg_ptr(1) : static_cast<GuestAddr>(m.arg(0));
    if (fn != 0 && mgr.has_guest_caller()) {
        const u64 arg = self;
        (void)mgr.call_guest(fn, &arg, 1);
    } else if (fn != 0) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            std::fprintf(stderr,
                         "[vitreo] UNIMPLEMENTED msvcp80!operator<<(manipulator): "
                         "no guest caller\n");
}
    }
    m.set_return(self);
}

void msvcp80_endl(Marshaler& m) {
    const GuestAddr stream = m.arg_ptr(0);
    const GuestAddr ios = ios_of_stream(m, stream);
    u32 state = kGoodbit;
    if (!sentry_ok(m, stream)) state |= kBadbit;
    else {
        const GuestAddr sb = read_ptr(m, ios + ios_off(m.cpu_is_64bit()).strbuf);
        if (sb == 0 || sputc_at(m, sb, static_cast<u8>('\n')) < 0) state |= kBadbit;
    }
    setstate_at(m, ios, state);
    m.set_return(stream);
}

void msvcp80_basic_istream_read(Marshaler& m) {
    const GuestAddr self = this_of(m);
    const GuestAddr dst = m.cpu_is_64bit() ? m.arg_ptr(1) : static_cast<GuestAddr>(m.arg(0));
    const auto count = static_cast<i32>(m.cpu_is_64bit() ? m.arg(2) : m.arg(1));
    const GuestAddr ios = ios_of_stream(m, self);
    const auto off = ios_off(m.cpu_is_64bit());
    i32 got = 0;
    u32 state = kGoodbit;
    if (!sentry_ok(m, self)) state |= kFailbit;
    else if (count > 0) {
        const GuestAddr sb = read_ptr(m, ios + off.strbuf);
        const GuestAddr next_cell = sb == 0 ? 0 : read_ptr(m, sb + off.ignext);
        const GuestAddr count_cell = sb == 0 ? 0 : read_ptr(m, sb + off.igcount);
        for (; got < count && next_cell != 0 && count_cell != 0; ++got) {
            auto avail = m.read_u32(count_cell);
            const GuestAddr next = read_ptr(m, next_cell);
            if (avail.is_err() || static_cast<i32>(avail.value()) <= 0 || next == 0) break;
            auto byte = m.read_u8(next);
            if (byte.is_err()) break;
            (void)m.write_u8(dst + static_cast<GuestAddr>(got), byte.value());
            write_ptr(m, next_cell, next + 1);
            (void)m.write_u32(count_cell, avail.value() - 1);
}
        if (got != count) state |= kEofbit | kFailbit;
    }
    // _Chcount sits after vfptr and vbptr.
    const GuestAddr chcount = self + (m.cpu_is_64bit() ? 16u : 8u);
    (void)m.write_u64(chcount, static_cast<u64>(got));
    setstate_at(m, ios, state);
    m.set_return(self);
}

// In registration order.
constexpr ExportRow<CrtMemoryManager> kMsvcp80Exports[] = {
    row<CrtMemoryManager, msvcp80_uncaught_exception>(
        "?uncaught_exception@std@@YA_NXZ", 0, 0),
    row<CrtMemoryManager, msvcp80_basic_streambuf_Lock>(
        "?_Lock@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEXXZ", 0, 0),
    row<CrtMemoryManager, msvcp80_basic_streambuf_Unlock>(
        "?_Unlock@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEXXZ", 0, 0),
    row<CrtMemoryManager, msvcp80_basic_streambuf_sputc>(
        "?sputc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEHD@Z", 0, 4),
    row<CrtMemoryManager, msvcp80_basic_streambuf_sputn>(
        "?sputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEHPBDH@Z", 0, 8),
    row<CrtMemoryManager, msvcp80_basic_ios_setstate>(
        "?setstate@?$basic_ios@DU?$char_traits@D@std@@@std@@QAEXH_N@Z", 0, 8),
    row<CrtMemoryManager, msvcp80_basic_ostream_Osfx>(
        "?_Osfx@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEXXZ", 0, 0),
    row<CrtMemoryManager, msvcp80_basic_ostream_flush>(
        "?flush@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV12@XZ", 0, 0),
    row<CrtMemoryManager, msvcp80_basic_ostream_write>(
        "?write@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV12@PBDH@Z", 0, 8),
    row<CrtMemoryManager, msvcp80_basic_ostream_insert_int>(
        "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@H@Z", 0, 4),
    row<CrtMemoryManager, msvcp80_basic_ostream_insert_manipulator>(
        "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@P6AAAV01@AAV01@@Z@Z", 0, 4),
    row<CrtMemoryManager, msvcp80_endl>(
        "?endl@std@@YAAAV?$basic_ostream@DU?$char_traits@D@std@@@1@AAV21@@Z", 0, 0),
    row<CrtMemoryManager, msvcp80_basic_istream_read>(
        "?read@?$basic_istream@DU?$char_traits@D@std@@@std@@QAEAAV12@PADH@Z", 0, 8),
};

} // namespace

DllExports create_msvcp80_thunks(CrtMemoryManager& mgr) {
    DllExports exports;
    append_rows(exports, kMsvcp80Exports, mgr);
    return exports;
}

} // namespace vitreo::winapi::msvcrt
