// SPDX-License-Identifier: LGPL-2.1-only
/// @file cxx_eh.cpp
/// @brief MSVC C++ exception handler personality routine (__CxxFrameHandler3).
///
/// Implements the documented MSVC C++ exception handling ABI for 32-bit x86:
/// parses FuncInfo / TryBlockMap / HandlerType, matches the thrown type's
/// CatchableType chain against each catch's TypeDescriptor (by mangled name),
/// and on a match writes the catch parameter into the function's frame and
/// transfers control to the catch handler via the SEH dispatcher's CONTEXT
/// record (returning ExceptionContinueExecution).
///
/// What the personality does around a catch, and the flag values below, are
/// measured against msvcrt.dll and ucrtbase.dll on Windows
/// (tests/oracle_data/cxx_eh32_personality_probe.expected): the catch object
/// is built first, then the frames below are unwound, then the catching
/// frame's UnwindMap runs down to the try block's tryLow, the frame state
/// becomes tryHigh + 1, the catch funclet runs, and the exception object's
/// destructor runs before the continuation.

#include "winapi/msvcrt/runtime/cxx_eh.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/msvcrt/memory/crt_memory.hpp"
#include "winapi/system/ntdll/nt_status.hpp"
#include "winapi/system/ntdll/thread/unwind64.hpp"
#include "core/cpu/seh/seh32.hpp"

#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

namespace vitreo::winapi::inline msvcrt {

// =============================================================================
// MSVC C++ EH structures (32-bit)
// =============================================================================

namespace {

constexpr u32 CXX_EH_MAGIC_VC6  = 0x19930520;
constexpr u32 CXX_EH_MAGIC_VC7  = 0x19930521;
constexpr u32 CXX_EH_MAGIC_VC8  = 0x19930522;
constexpr u32 CXX_EH_MAGIC_PURE = 0x01994000;

// _CxxThrowException's ThrowInfo attributes (cxx_throw_record_probe).
constexpr u32 TI_IS_PURE = 0x08;
constexpr u32 TI_IS_WINRT = 0x10;

constexpr u32 HT_IS_CONST     = 0x01;
constexpr u32 HT_IS_VOLATILE  = 0x02;
constexpr u32 HT_IS_REFERENCE = 0x08;
// A catch(...) that never takes a non-C++ exception (probe av-*-adj40).
constexpr u32 HT_IS_STD_DOTDOT = 0x40;

constexpr u32 CT_IS_SIMPLE_TYPE     = 0x01;  // probe ptr-base, ptr-null
constexpr u32 CT_BY_REFERENCE_ONLY  = 0x02;  // probe copy-byref-only-*
constexpr u32 CT_HAS_VIRTUAL_BASE   = 0x04;  // probe copy-vbase

// FuncInfo.EHFlags (magic 0x19930522+): built without /EHa (probe av-522-f*).
constexpr u32 FI_EHS_FLAG = 0x01;

constexpr u32 EXCEPTION_CPP_MSVC = 0xE06D7363;

// 32-bit on-disk layouts -- read with read_bytes since guest is little-endian
// matching host (ARM64 macOS).

struct FuncInfo32 {
    u32 magic;
    i32 max_state;
    u32 unwind_map_ptr;
    u32 n_try_blocks;
    u32 try_block_map_ptr;
    u32 n_ip_to_state;
    u32 ip_to_state_ptr;
    // u32 es_type_list;   // present only if magic >= 0x19930521
    // u32 eh_flags;       // present only if magic >= 0x19930522
};
constexpr u32 FUNC_INFO32_EH_FLAGS = 0x20;

struct UnwindMapEntry32 {
    i32 to_state;
    u32 action;
};

struct TryBlockMapEntry32 {
    i32 try_low;
    i32 try_high;
    i32 catch_high;
    i32 n_catches;
    u32 handler_array_ptr;
};

struct HandlerType32 {
    u32 adjectives;
    u32 type_desc_ptr;
    i32 disp_catch_obj;
    u32 address_of_handler;
};

struct ThrowInfo32 {
    u32 attributes;
    u32 pmfn_unwind;
    u32 forward_compat;
    u32 catchable_type_array_ptr;
};

struct CatchableType32 {
    u32 properties;
    u32 type_desc_ptr;
    i32 pmd_mdisp;
    i32 pmd_pdisp;
    i32 pmd_vdisp;
    i32 size_or_offset;
    u32 copy_function;
};

// Read a NUL-terminated mangled type-info name starting at type_desc + 8.
// TypeDescriptor layout: u32 vftable; u32 spare; char name[];
std::string read_type_name(GuestMemory& mem, u32 type_desc_addr) {
    if (type_desc_addr == 0) return {};
    std::string name;
    name.reserve(64);
    GuestAddr p = type_desc_addr + 8;
    for (int i = 0; i < 1024; ++i) {
        auto r = mem.read_u8(p + i);
        if (r.is_err()) break;
        u8 c = r.value();
        if (c == 0) break;
        name.push_back(static_cast<char>(c));
    }
    return name;
}

bool type_matches(GuestMemory& mem, u32 catch_type_desc, u32 throw_type_desc) {
    // Ellipsis catch ("catch(...)") has a null type descriptor in HandlerType
    if (catch_type_desc == 0) return true;
    if (throw_type_desc == 0) return false;
    if (catch_type_desc == throw_type_desc) return true;
    std::string ct = read_type_name(mem, catch_type_desc);
    std::string tt = read_type_name(mem, throw_type_desc);
    return !ct.empty() && ct == tt;
}

[[nodiscard]] bool is_func_info_magic(u32 magic) {
    return magic == CXX_EH_MAGIC_VC6 || magic == CXX_EH_MAGIC_VC7 ||
           magic == CXX_EH_MAGIC_VC8;
}

[[nodiscard]] bool read_func_info(GuestMemory& memory, u32 addr,
                                  FuncInfo32& fi) {
    return memory.read_bytes(addr, reinterpret_cast<Byte*>(&fi), sizeof(fi))
               .is_ok() &&
           is_func_info_magic(fi.magic);
}

/// FuncInfo.EHFlags has FI_EHS_FLAG: the function was built for synchronous
/// exceptions only. Earlier FuncInfo versions have no flags.
[[nodiscard]] bool func_info_is_ehs(GuestMemory& memory, u32 func_info_addr,
                                    const FuncInfo32& fi) {
    if (fi.magic < CXX_EH_MAGIC_VC8) return false;
    const u32 flags =
        memory.read_u32(func_info_addr + FUNC_INFO32_EH_FLAGS).value_or(0);
    return (flags & FI_EHS_FLAG) != 0;
}

/// __AdjustPointer: with a non-negative pdisp the object holds a vbtable
/// pointer at obj + pdisp, whose entry at vdisp is the displacement from that
/// slot to the virtual base (probe vbase-ref).
[[nodiscard]] std::optional<u32> adjust_pointer(GuestMemory& memory, u32 obj,
                                                i32 mdisp, i32 pdisp,
                                                i32 vdisp) {
    u32 base = obj;
    if (pdisp >= 0) {
        const u32 vbptr_slot = obj + static_cast<u32>(pdisp);
        const auto vbtable = memory.read_u32(vbptr_slot);
        if (vbtable.is_err() || vbtable.value() == 0) return std::nullopt;
        const auto offset =
            memory.read_u32(vbtable.value() + static_cast<u32>(vdisp));
        if (offset.is_err()) return std::nullopt;
        base = vbptr_slot + offset.value();
    }
    return base + static_cast<u32>(mdisp);
}

[[nodiscard]] std::optional<u32> adjust_to_catchable(GuestMemory& memory,
                                                     const CxxDispatchResult& r,
                                                     u32 obj) {
    return adjust_pointer(memory, obj, r.catchable_pmd_mdisp,
                          r.catchable_pmd_pdisp, r.catchable_pmd_vdisp);
}

/// The try block covering @p state, its first catch(...) usable for a
/// non-C++ exception.
[[nodiscard]] CxxDispatchResult find_foreign_catch(GuestMemory& memory,
                                                   const FuncInfo32& fi,
                                                   i32 state) {
    CxxDispatchResult r;
    for (u32 i = 0; i < fi.n_try_blocks; ++i) {
        TryBlockMapEntry32 tbe{};
        if (memory.read_bytes(fi.try_block_map_ptr +
                                  i * static_cast<u32>(sizeof(tbe)),
                              reinterpret_cast<Byte*>(&tbe),
                              sizeof(tbe)).is_err()) {
            continue;
        }
        if (state < tbe.try_low || state > tbe.try_high) continue;
        if (tbe.n_catches <= 0 || tbe.n_catches > 256 ||
            tbe.handler_array_ptr == 0) {
            continue;
        }
        for (i32 j = 0; j < tbe.n_catches; ++j) {
            HandlerType32 ht{};
            if (memory.read_bytes(tbe.handler_array_ptr +
                                      static_cast<u32>(j) *
                                          static_cast<u32>(sizeof(ht)),
                                  reinterpret_cast<Byte*>(&ht),
                                  sizeof(ht)).is_err()) {
                continue;
            }
            if (ht.type_desc_ptr != 0 ||
                (ht.adjectives & HT_IS_STD_DOTDOT) != 0) {
                continue;
            }
            r.match = true;
            r.foreign = true;
            r.handler_addr = ht.address_of_handler;
            r.disp_catch_obj = ht.disp_catch_obj;
            r.adjectives = ht.adjectives;
            r.try_high = tbe.try_high;
            r.try_low = tbe.try_low;
            return r;
        }
    }
    return r;
}

} // namespace

namespace {
std::function<CxxGuestCalls()>& guest_calls_provider() {
    static std::function<CxxGuestCalls()> provider;
    return provider;
}
} // namespace

void set_cxx_guest_calls_provider(std::function<CxxGuestCalls()> provider) {
    guest_calls_provider() = std::move(provider);
}

CxxGuestCalls cxx_guest_calls() {
    const auto& provider = guest_calls_provider();
    return provider ? provider() : CxxGuestCalls{};
}

// =============================================================================
// dispatch_cxx_exception_32
// =============================================================================

CxxDispatchResult dispatch_cxx_exception_32(
    GuestMemory& memory,
    u32 func_info_addr,
    u32 establisher_frame,
    u32 exception_record_addr,
    u32 context_record_addr)
{
    CxxDispatchResult r;

    // 1. Validate this is a C++ exception (code = 0xE06D7363, magic = 0x19930520+)
    auto code_r = memory.read_u32(exception_record_addr + cpu::EREC32_CODE);
    if (code_r.is_err()) return r;
    if (code_r.value() != EXCEPTION_CPP_MSVC) {
        FuncInfo32 fi{};
        if (!read_func_info(memory, func_info_addr, fi) ||
            func_info_is_ehs(memory, func_info_addr, fi) ||
            fi.n_try_blocks == 0 || fi.try_block_map_ptr == 0 ||
            fi.n_try_blocks > 512) {
            return r;
        }
        const auto state = memory.read_u32(establisher_frame + 8);
        if (state.is_err() || static_cast<i32>(state.value()) < 0) return r;
        r = find_foreign_catch(memory, fi, static_cast<i32>(state.value()));
        r.func_info_addr = func_info_addr;
        return r;
    }

    auto nparams_r = memory.read_u32(exception_record_addr + cpu::EREC32_NUM_PARAMS);
    if (nparams_r.is_err() || nparams_r.value() < 3) return r;

    auto magic_param_r = memory.read_u32(exception_record_addr + cpu::EREC32_PARAMS);
    if (magic_param_r.is_err()) return r;
    u32 magic_param = magic_param_r.value();
    if (magic_param != CXX_EH_MAGIC_VC6 && magic_param != CXX_EH_MAGIC_VC7 &&
        magic_param != CXX_EH_MAGIC_VC8) {
        return r;
    }

    auto obj_r = memory.read_u32(exception_record_addr + cpu::EREC32_PARAMS + 4);
    if (obj_r.is_err()) return r;
    u32 throw_object_addr = obj_r.value();

    auto ti_r = memory.read_u32(exception_record_addr + cpu::EREC32_PARAMS + 8);
    if (ti_r.is_err()) return r;
    u32 throw_info_addr = ti_r.value();
    if (throw_info_addr == 0) return r;

    // 2. Read FuncInfo (passed in EAX by the __ehhandler thunk)
    FuncInfo32 fi{};
    if (memory.read_bytes(func_info_addr, reinterpret_cast<Byte*>(&fi),
                          sizeof(fi)).is_err()) {
        return r;
    }
    if (fi.magic != CXX_EH_MAGIC_VC6 && fi.magic != CXX_EH_MAGIC_VC7 &&
        fi.magic != CXX_EH_MAGIC_VC8) {
        return r;
    }
    if (fi.n_try_blocks == 0 || fi.try_block_map_ptr == 0) return r;
    if (fi.n_try_blocks > 512) return r;

    // 3. Current state lives in the EH registration node at offset 8.
    //    Standard MSVC x86 layout: [pNext(4)][handler(4)][state(4)].
    auto state_r = memory.read_u32(establisher_frame + 8);
    if (state_r.is_err()) return r;
    i32 current_state = static_cast<i32>(state_r.value());
    // If state == -1 we're outside any try block -- no match possible.
    if (current_state < 0) return r;

    // 4. Read ThrowInfo and CatchableTypeArray header
    ThrowInfo32 ti{};
    if (memory.read_bytes(throw_info_addr, reinterpret_cast<Byte*>(&ti),
                          sizeof(ti)).is_err()) {
        return r;
    }
    if (ti.catchable_type_array_ptr == 0) return r;

    auto nct_r = memory.read_u32(ti.catchable_type_array_ptr);
    if (nct_r.is_err()) return r;
    i32 n_catchable = static_cast<i32>(nct_r.value());
    if (n_catchable <= 0 || n_catchable > 256) return r;

    // 5. Walk TryBlockMap; for each try block whose state range covers
    //    current_state, walk HandlerArray and match catch type against
    //    each entry in the throw's CatchableTypeArray (most-derived first,
    //    matching MSVC's intended type-resolution order).
    for (u32 i = 0; i < fi.n_try_blocks; ++i) {
        TryBlockMapEntry32 tbe{};
        u32 tbe_addr = fi.try_block_map_ptr +
                       i * static_cast<u32>(sizeof(TryBlockMapEntry32));
        if (memory.read_bytes(tbe_addr, reinterpret_cast<Byte*>(&tbe),
                              sizeof(tbe)).is_err()) {
            continue;
        }
        if (current_state < tbe.try_low || current_state > tbe.try_high) {
            continue;
        }
        if (tbe.n_catches <= 0 || tbe.handler_array_ptr == 0 ||
            tbe.n_catches > 256) {
            continue;
        }

        for (i32 j = 0; j < tbe.n_catches; ++j) {
            HandlerType32 ht{};
            u32 ht_addr = tbe.handler_array_ptr +
                          static_cast<u32>(j) *
                          static_cast<u32>(sizeof(HandlerType32));
            if (memory.read_bytes(ht_addr, reinterpret_cast<Byte*>(&ht),
                                  sizeof(ht)).is_err()) {
                continue;
            }

            for (i32 k = 0; k < n_catchable; ++k) {
                u32 ct_ptr_slot = ti.catchable_type_array_ptr + 4 +
                                  static_cast<u32>(k) * 4;
                auto ct_ptr_r = memory.read_u32(ct_ptr_slot);
                if (ct_ptr_r.is_err()) continue;
                u32 ct_addr = ct_ptr_r.value();
                if (ct_addr == 0) continue;

                CatchableType32 ct{};
                if (memory.read_bytes(ct_addr, reinterpret_cast<Byte*>(&ct),
                                      sizeof(ct)).is_err()) {
                    continue;
                }
                if (!type_matches(memory, ht.type_desc_ptr, ct.type_desc_ptr)) {
                    continue;
                }
                if ((ct.properties & CT_BY_REFERENCE_ONLY) != 0 &&
                    (ht.adjectives & HT_IS_REFERENCE) == 0) {
                    continue;
                }

                // Match! Fill out the result and return.
                r.match              = true;
                r.func_info_addr     = func_info_addr;
                r.handler_addr       = ht.address_of_handler;
                r.disp_catch_obj     = ht.disp_catch_obj;
                r.adjectives         = ht.adjectives;
                r.try_high           = tbe.try_high;
                r.try_low            = tbe.try_low;
                r.catchable_type_addr= ct_addr;
                r.throw_object_addr  = throw_object_addr;
                r.throw_info_addr    = throw_info_addr;
                r.catchable_properties = ct.properties;
                r.catchable_size     = static_cast<u32>(ct.size_or_offset);
                r.catchable_copy_fn  = ct.copy_function;
                r.catchable_pmd_mdisp= ct.pmd_mdisp;
                r.catchable_pmd_pdisp= ct.pmd_pdisp;
                r.catchable_pmd_vdisp= ct.pmd_vdisp;
                return r;
            }
        }
    }

    return r;
}

// =============================================================================
// Diagnostics
// =============================================================================

std::string describe_cxx_throw_32(GuestMemory& memory,
                                  u32 exception_record_addr) {
    auto code_r = memory.read_u32(exception_record_addr + cpu::EREC32_CODE);
    if (code_r.is_err() || code_r.value() != EXCEPTION_CPP_MSVC) return {};

    auto nparams_r =
        memory.read_u32(exception_record_addr + cpu::EREC32_NUM_PARAMS);
    if (nparams_r.is_err() || nparams_r.value() < 3) return {};

    auto obj_r = memory.read_u32(exception_record_addr + cpu::EREC32_PARAMS + 4);
    auto ti_r = memory.read_u32(exception_record_addr + cpu::EREC32_PARAMS + 8);
    if (obj_r.is_err() || ti_r.is_err()) return {};

    char head[64];
    std::snprintf(head, sizeof(head), "obj=0x%08x ti=0x%08x types=[",
                  obj_r.value(), ti_r.value());
    std::string out(head);

    if (ti_r.value() == 0) return out + "<rethrow>]";

    ThrowInfo32 ti{};
    if (memory.read_bytes(ti_r.value(), reinterpret_cast<Byte*>(&ti),
                          sizeof(ti)).is_err() ||
        ti.catchable_type_array_ptr == 0) {
        return out + "<unreadable>]";
    }
    auto nct_r = memory.read_u32(ti.catchable_type_array_ptr);
    if (nct_r.is_err()) return out + "<unreadable>]";

    const i32 n = static_cast<i32>(nct_r.value());
    for (i32 k = 0; k < n && k < 32; ++k) {
        auto ct_ptr_r =
            memory.read_u32(ti.catchable_type_array_ptr + 4 +
                            static_cast<u32>(k) * 4);
        if (ct_ptr_r.is_err() || ct_ptr_r.value() == 0) continue;
        CatchableType32 ct{};
        if (memory.read_bytes(ct_ptr_r.value(),
                              reinterpret_cast<Byte*>(&ct),
                              sizeof(ct)).is_err()) {
            continue;
        }
        if (k != 0) out += ", ";
        out += read_type_name(memory, ct.type_desc_ptr);
    }
    return out + "]";
}

std::string describe_cxx_frame_catches_32(GuestMemory& memory,
                                          u32 func_info_addr,
                                          u32 establisher_frame) {
    FuncInfo32 fi{};
    if (memory.read_bytes(func_info_addr, reinterpret_cast<Byte*>(&fi),
                          sizeof(fi)).is_err()) {
        return {};
    }
    auto state_r = memory.read_u32(establisher_frame + 8);

    char head[96];
    std::snprintf(head, sizeof(head),
                  "magic=0x%08x state=%d nTry=%u tries=[",
                  fi.magic,
                  state_r.is_ok() ? static_cast<int>(state_r.value()) : -999,
                  fi.n_try_blocks);
    std::string out(head);

    if (fi.try_block_map_ptr == 0 || fi.n_try_blocks > 512) return out + "]";
    for (u32 i = 0; i < fi.n_try_blocks; ++i) {
        TryBlockMapEntry32 tbe{};
        if (memory.read_bytes(fi.try_block_map_ptr +
                                  i * static_cast<u32>(sizeof(tbe)),
                              reinterpret_cast<Byte*>(&tbe),
                              sizeof(tbe)).is_err()) {
            continue;
        }
        char range[48];
        std::snprintf(range, sizeof(range), "%s%d..%d->", i ? ", " : "",
                      tbe.try_low, tbe.try_high);
        out += range;
        if (tbe.handler_array_ptr == 0 || tbe.n_catches <= 0 ||
            tbe.n_catches > 256) {
            out += "<none>";
            continue;
        }
        for (i32 j = 0; j < tbe.n_catches; ++j) {
            HandlerType32 ht{};
            if (memory.read_bytes(tbe.handler_array_ptr +
                                      static_cast<u32>(j) *
                                          static_cast<u32>(sizeof(ht)),
                                  reinterpret_cast<Byte*>(&ht),
                                  sizeof(ht)).is_err()) {
                continue;
            }
            if (j != 0) out += "|";
            out += ht.type_desc_ptr == 0
                       ? std::string("...")
                       : read_type_name(memory, ht.type_desc_ptr);
        }
    }
    return out + "]";
}

// =============================================================================
// install_catch_param_32
// =============================================================================

bool install_catch_param_32(
    GuestMemory& memory,
    const CxxDispatchResult& r,
    u32 establisher_frame,
    const CxxGuestCalls* calls)
{
    if (!r.match) return false;
    if (r.disp_catch_obj == 0 || r.foreign) {
        // catch(...) -- no catch parameter to set up
        return true;
    }

    // MSVC x86 standard layout: parent EBP = establisher_frame + 12
    // The HandlerType's disp_catch_obj is a frame-relative offset from EBP.
    // dispCatchObj is a signed offset and may be negative (locals are below EBP).
    u32 parent_ebp = establisher_frame + 12;
    GuestAddr slot = static_cast<GuestAddr>(
        static_cast<i64>(parent_ebp) + static_cast<i64>(r.disp_catch_obj));

    if (r.adjectives & HT_IS_REFERENCE) {
        // A reference binds to the matched subobject of the exception object,
        // a thrown pointer included (probe base-ref, vbase-ref, ptr-ref).
        const auto ptr = adjust_to_catchable(memory, r, r.throw_object_addr);
        return ptr.has_value() && memory.write_u32(slot, *ptr).is_ok();
    }

    if (r.catchable_size == 0 || r.catchable_size > 65536) return false;
    std::vector<Byte> buf(r.catchable_size);
    if ((r.catchable_properties & CT_IS_SIMPLE_TYPE) != 0) {
        // Copied as is; a non-null pointer value is then adjusted to the
        // base it is caught as (probe ptr-base, ptr-null).
        if (memory.read_bytes(r.throw_object_addr, buf.data(),
                              r.catchable_size).is_err() ||
            memory.write_bytes(slot, buf.data(), r.catchable_size).is_err()) {
            return false;
        }
        if (r.catchable_size != sizeof(u32)) return true;
        const u32 value = memory.read_u32(slot).value_or(0);
        if (value == 0) return true;
        const auto adjusted = adjust_to_catchable(memory, r, value);
        return adjusted.has_value() && memory.write_u32(slot, *adjusted).is_ok();
    }

    const auto src = adjust_to_catchable(memory, r, r.throw_object_addr);
    if (!src.has_value()) return false;
    if (r.catchable_copy_fn != 0) {
        // The copy constructor is __thiscall(this = slot, source); one with a
        // virtual base also takes 1, "construct the virtual bases" (probe
        // copy-ctor, copy-vbase, base-value-copy).
        if (calls == nullptr || !calls->member) {
            VITREO_TRACE("[cxx_eh] catch by value needs copy constructor "
                         "0x%08x and no guest calls were supplied\n",
                         r.catchable_copy_fn);
            return false;
        }
        const u32 args[2] = {*src, 1};
        const u32 count =
            (r.catchable_properties & CT_HAS_VIRTUAL_BASE) != 0 ? 2u : 1u;
        return calls->member(r.catchable_copy_fn, static_cast<u32>(slot),
                             args, count);
    }
    if (memory.read_bytes(*src, buf.data(), r.catchable_size).is_err()) {
        return false;
    }
    return memory.write_bytes(slot, buf.data(), r.catchable_size).is_ok();
}

bool unwind_cxx_frame_32(GuestMemory& memory, u32 func_info_addr,
                         u32 establisher_frame, i32 target_state,
                         const CxxGuestCalls& calls) {
    FuncInfo32 fi{};
    if (!read_func_info(memory, func_info_addr, fi)) return false;
    const u32 state_addr = establisher_frame + 8;
    const auto state_r = memory.read_u32(state_addr);
    if (state_r.is_err()) return false;
    i32 state = static_cast<i32>(state_r.value());

    // toState always moves toward -1; a table that does not would loop.
    for (i32 steps = 0; state > target_state; ++steps) {
        if (state >= fi.max_state || steps > fi.max_state ||
            fi.unwind_map_ptr == 0) {
            std::fprintf(stderr,
                "[cxx_eh] frame 0x%08x state %d is outside FuncInfo 0x%08x "
                "(maxState %d)\n",
                establisher_frame, state, func_info_addr, fi.max_state);
            return false;
        }
        UnwindMapEntry32 entry{};
        if (memory.read_bytes(fi.unwind_map_ptr +
                                  static_cast<u32>(state) *
                                      static_cast<u32>(sizeof(entry)),
                              reinterpret_cast<Byte*>(&entry),
                              sizeof(entry)).is_err()) {
            return false;
        }
        // The frame is in the entry's toState while its action runs (probe
        // int-value: C3 sees 0, B3 sees -1).
        if (memory.write_u32(state_addr, static_cast<u32>(entry.to_state))
                .is_err()) {
            return false;
        }
        if (entry.action != 0 &&
            (!calls.funclet ||
             !calls.funclet(entry.action, establisher_frame + 12))) {
            VITREO_TRACE("[cxx_eh] unwind action 0x%08x (frame 0x%08x state "
                         "%d) did not return\n",
                         entry.action, establisher_frame, state);
            return false;
        }
        state = entry.to_state;
    }
    return memory.write_u32(state_addr, static_cast<u32>(target_state)).is_ok();
}

bool unwind_cxx_frame_for_exception_32(GuestMemory& memory,
                                       u32 func_info_addr,
                                       u32 establisher_frame,
                                       u32 exception_record_addr,
                                       const CxxGuestCalls& calls) {
    FuncInfo32 fi{};
    if (!read_func_info(memory, func_info_addr, fi)) return false;
    const u32 code =
        memory.read_u32(exception_record_addr + cpu::EREC32_CODE).value_or(0);
    // Probe av-522-f0-adj0-inner-ehs, seh-unwind-null-ehs.
    if (code != EXCEPTION_CPP_MSVC &&
        func_info_is_ehs(memory, func_info_addr, fi)) {
        return true;
    }
    return unwind_cxx_frame_32(memory, func_info_addr, establisher_frame, -1,
                               calls);
}

bool destroy_cxx_exception_object_32(GuestMemory& memory, u32 object_addr,
                                     u32 throw_info_addr,
                                     const CxxGuestCalls& calls) {
    if (object_addr == 0 || throw_info_addr == 0) return true;
    ThrowInfo32 ti{};
    if (memory.read_bytes(throw_info_addr, reinterpret_cast<Byte*>(&ti),
                          sizeof(ti)).is_err()) {
        return false;
    }
    if (ti.pmfn_unwind == 0) return true;
    return calls.member && calls.member(ti.pmfn_unwind, object_addr, nullptr, 0);
}

// =============================================================================
// catch_funclet_callback_stack_top_32
// =============================================================================

std::optional<u32> catch_funclet_callback_stack_top_32(
    GuestMemory& memory,
    u32 establisher_frame)
{
    if (establisher_frame < sizeof(u32)) return std::nullopt;

    // MSVC's x86 EH prologue stores the stack value needed by the shared
    // epilogue immediately before the registration record. run_guest_callback
    // pushes a four-byte sentinel before entering guest code, so its starting
    // stack must be one word above the value the funclet expects in ESP.
    auto resume_sp = memory.read_u32(establisher_frame - sizeof(u32));
    if (resume_sp.is_err() || resume_sp.value() == 0 ||
        resume_sp.value() > UINT32_MAX - sizeof(u32)) {
        return std::nullopt;
    }
    return resume_sp.value() + sizeof(u32);
}

std::optional<u32> catch_funclet_entry_stack_32(
    GuestMemory& memory,
    u32 establisher_frame,
    u32 throw_site_sp)
{
    if (throw_site_sp < 0x1000) return std::nullopt;

    const auto epilogue_top =
        catch_funclet_callback_stack_top_32(memory, establisher_frame);
    if (!epilogue_top.has_value()) return std::nullopt;

    // The throw site must genuinely be deeper than the catch frame. If it is
    // not, this is not a stack the dispatcher walked up and there is nothing
    // below the catch to protect.
    if (throw_site_sp >= epilogue_top.value()) return std::nullopt;

    // Round down so the funclet enters 16-byte aligned, as a call site would.
    // The four bytes below hold run_guest_callback's return sentinel and are
    // already dead: nothing outlives the raise below this point.
    const u32 aligned = throw_site_sp & ~static_cast<u32>(0xF);
    if (aligned < 0x1000) return std::nullopt;
    return aligned;
}

// =============================================================================
// patch_context_for_catch_32
// =============================================================================

void patch_context_for_catch_32(
    GuestMemory& memory,
    const CxxDispatchResult& r,
    u32 establisher_frame,
    u32 context_record_addr,
    u32 continuation_addr)
{
    const u32 parent_ebp = establisher_frame + 12;
    (void)memory.write_u32(context_record_addr + cpu::CTX32_EIP,
                           continuation_addr != 0 ? continuation_addr
                                                  : r.handler_addr);
    (void)memory.write_u32(context_record_addr + cpu::CTX32_EBP, parent_ebp);

    // MSVC's EH prologue records the epilogue stack at EBP-0x10 (immediately
    // before the registration node). Restoring it lets the continuation's
    // compiler-generated epilogue recover nonvolatile registers and return
    // from the parent function instead of consuming the throw site's stack.
    auto resume_sp = memory.read_u32(establisher_frame - 4);
    if (resume_sp.is_ok() && resume_sp.value() != 0) {
        (void)memory.write_u32(context_record_addr + cpu::CTX32_ESP,
                               resume_sp.value());
    }

    // Update the EH frame's state to (try_high + 1), matching what the
    // compiler-generated state transition would do when entering the catch
    // block.  Without this, a re-throw inside the catch (or any subsequent
    // exception in this function) would incorrectly target this same try.
    (void)memory.write_u32(establisher_frame + 8,
                            static_cast<u32>(r.try_high + 1));
}

// =============================================================================
// Rethrow support
// =============================================================================

namespace {

/// One exception a catch block on this thread is currently handling.
struct ActiveCxxException {
    u32 throw_info_addr{0};
    u32 object_addr{0};
    std::vector<Byte> object_bytes; ///< Snapshot taken when the catch was entered.
};

/// Innermost-last. Nested catches (and a rethrow caught by an outer catch)
/// each push, so `throw;` always re-raises the right one.
thread_local std::vector<ActiveCxxException> t_active_exceptions;

/// Exceptions thrown on this thread that have not yet entered a catch.
thread_local int t_uncaught_exceptions = 0;

/// Bump offset into the rethrow scratch buffer.
thread_local u32 t_rethrow_scratch_offset = 0;

/// Size of the thrown object, from the first catchable type.
[[nodiscard]] u32 throw_object_size(GuestMemory& memory, u32 throw_info_addr) {
    if (throw_info_addr == 0) return 0;
    ThrowInfo32 ti{};
    if (memory.read_bytes(throw_info_addr, reinterpret_cast<Byte*>(&ti),
                          sizeof(ti)).is_err()) {
        return 0;
    }
    if (ti.catchable_type_array_ptr == 0) return 0;
    auto count = memory.read_u32(ti.catchable_type_array_ptr);
    if (count.is_err() || count.value() == 0) return 0;
    auto first = memory.read_u32(ti.catchable_type_array_ptr + 4);
    if (first.is_err() || first.value() == 0) return 0;
    CatchableType32 ct{};
    if (memory.read_bytes(first.value(), reinterpret_cast<Byte*>(&ct),
                          sizeof(ct)).is_err()) {
        return 0;
    }
    const i32 size = ct.size_or_offset;
    if (size <= 0 || size > 65536) return 0;
    return static_cast<u32>(size);
}

} // namespace

void push_active_cxx_exception(GuestMemory& memory, u32 exception_record_addr) {
    ActiveCxxException active;

    auto code = memory.read_u32(exception_record_addr + cpu::EREC32_CODE);
    auto nparams =
        memory.read_u32(exception_record_addr + cpu::EREC32_NUM_PARAMS);
    if (code.is_ok() && code.value() == EXCEPTION_CPP_MSVC &&
        nparams.is_ok() && nparams.value() >= 3) {
        auto obj = memory.read_u32(exception_record_addr + cpu::EREC32_PARAMS + 4);
        auto ti  = memory.read_u32(exception_record_addr + cpu::EREC32_PARAMS + 8);
        if (obj.is_ok() && ti.is_ok()) {
            active.object_addr     = obj.value();
            active.throw_info_addr = ti.value();

            // The object lives in the frame being unwound, so copy it now:
            // by the time a rethrow happens the catch block will have reused
            // that stack.
            const u32 size = throw_object_size(memory, active.throw_info_addr);
            if (size != 0 && active.object_addr != 0) {
                active.object_bytes.resize(size);
                if (memory.read_bytes(active.object_addr,
                                      active.object_bytes.data(),
                                      size).is_err()) {
                    active.object_bytes.clear();
                }
            }
        }
    }

    // An entry is pushed even when the record could not be read, so that the
    // matching pop always balances.
    t_active_exceptions.push_back(std::move(active));
}

void pop_active_cxx_exception() {
    if (!t_active_exceptions.empty()) t_active_exceptions.pop_back();
}

void note_cxx_exception_thrown() {
    ++t_uncaught_exceptions;
}

void note_cxx_exception_caught() {
    if (t_uncaught_exceptions > 0) --t_uncaught_exceptions;
}

int cxx_uncaught_exceptions() noexcept {
    return t_uncaught_exceptions;
}

bool cxx_uncaught_exception() noexcept {
    return t_uncaught_exceptions > 0;
}

bool resolve_cxx_rethrow_32(GuestMemory& memory, u32 code, u32 num_params,
                            u32* params) {
    if (code != EXCEPTION_CPP_MSVC || params == nullptr || num_params < 3) {
        return false;
    }
    const u32 magic = params[0];
    if (magic != CXX_EH_MAGIC_VC6 && magic != CXX_EH_MAGIC_VC7 &&
        magic != CXX_EH_MAGIC_VC8) {
        return false;
    }
    // A ThrowInfo is what makes an exception matchable; only its absence marks
    // a rethrow. A NULL object with a real ThrowInfo is a different thing.
    if (params[2] != 0) return false;
    if (t_active_exceptions.empty()) {
        VITREO_TRACE("[cxx_eh] rethrow with no active exception — leaving it "
                     "unmatchable\n");
        return false;
    }

    const ActiveCxxException& active = t_active_exceptions.back();
    if (active.throw_info_addr == 0) return false;

    u32 object_addr = active.object_addr;
    if (!active.object_bytes.empty()) {
        // Re-materialise the snapshot somewhere the unwind cannot reach.
        const u32 size = static_cast<u32>(active.object_bytes.size());
        if (t_rethrow_scratch_offset + size > CXX_RETHROW_SCRATCH_SIZE) {
            t_rethrow_scratch_offset = 0;
        }
        const GuestAddr slot =
            CXX_RETHROW_SCRATCH_BASE + t_rethrow_scratch_offset;
        if (memory.write_bytes(slot, active.object_bytes.data(), size).is_ok()) {
            object_addr = static_cast<u32>(slot);
            t_rethrow_scratch_offset += (size + 15u) & ~15u;
        }
    }

    params[1] = object_addr;
    params[2] = active.throw_info_addr;
    VITREO_TRACE("[cxx_eh] rethrow -> obj=0x%08x ThrowInfo=0x%08x (depth=%zu)\n",
                 object_addr, active.throw_info_addr,
                 t_active_exceptions.size());
    return true;
}

void cxx_throw_exception(Marshaler& m, CrtMemoryManager& manager) {
    auto* cpu = m.cpu();
    if (cpu == nullptr) return;

    const GuestAddr object = m.arg_ptr(0);
    const GuestAddr info = m.arg_ptr(1);
    auto& raised = cpu->pending_raise;
    const GuestAddr entry_address = cpu->rip;
    const bool is_64bit = m.cpu_is_64bit();
    const auto raise_read_fault = [&](GuestAddr fault_address) {
        raised.clear();
        raised.active = true;
        raised.code = cpu::STATUS_ACCESS_VIOLATION;
        raised.num_args = 2;
        raised.args[0] = 0;
        raised.args[1] = fault_address;
        raised.address = entry_address;
    };

    u32 attributes = 0;
    if (info != 0) {
        const auto read = m.read_u32(info);
        if (read.is_err()) {
            raise_read_fault(info);
            return;
        }
        attributes = read.value();
    }
    if ((attributes & TI_IS_WINRT) != 0) {
        const auto exception = m.read_ptr(object);
        if (exception.is_err()) {
            raise_read_fault(object);
            return;
        }
        const GuestAddr prefix_address = is_64bit
            ? exception.value() - 8 : static_cast<u32>(exception.value() - 4);
        const auto prefix = m.read_ptr(prefix_address);
        if (prefix.is_err()) {
            raise_read_fault(prefix_address);
            return;
        }
        const GuestAddr info_slot = is_64bit
            ? prefix.value() + 0x30u : static_cast<u32>(prefix.value() + 0x20u);
        if (m.read_ptr(info_slot).is_err()) {
            raise_read_fault(info_slot);
            return;
        }
        static std::once_flag once;
        std::call_once(once, [] {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED msvcrt!_CxxThrowException: "
                                 "C++/CX WinRT throw preparation\n");
        });
        raised.clear();
        raised.active = true;
        raised.code = nt_status::STATUS_NOT_IMPLEMENTED;
        raised.flags = EXCEPTION_NONCONTINUABLE_BIT;
        raised.address = entry_address;
        return;
    }

    // x64 ThrowInfo's remaining fields are image-relative. A plain x64
    // ThrowInfo outside a mapped image follows the same magic as a pure throw.
    const auto& services = manager.cxx_throw_services();
    const GuestAddr base = is_64bit && info != 0 && services.image_base
        ? services.image_base(info) : 0;
    const bool pure = (attributes & TI_IS_PURE) != 0 ||
                      (is_64bit && info != 0 && base == 0);

    note_cxx_exception_thrown();
    raised.clear();
    raised.active = true;
    raised.code = EXCEPTION_CPP_MSVC;
    raised.flags = EXCEPTION_NONCONTINUABLE_BIT |
                   (is_64bit ? EXCEPTION_SOFTWARE_ORIGINATE_BIT : 0u);
    raised.num_args = is_64bit ? 4u : 3u;
    raised.args[0] = pure ? CXX_EH_MAGIC_PURE : CXX_EH_MAGIC_VC6;
    raised.args[1] = object;
    raised.args[2] = info;
    raised.args[3] = base;
    raised.address = services.raise_address ? services.raise_address() : 0;
}

} // namespace vitreo::winapi::msvcrt
