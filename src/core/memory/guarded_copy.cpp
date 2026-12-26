// SPDX-License-Identifier: LGPL-2.1-only
#include "core/memory/guarded_copy.hpp"

#include <vitreo/hash.hpp>

#include <algorithm>
#include <cstring>

namespace vitreo {

bool guarded_fnv1a64(const void* data, usize size, u64& hash) noexcept {
    const auto* at = static_cast<const u8*>(data);
    u8 chunk[256];
    u64 value = kFnv1a64OffsetBasis;
    for (usize left = size; left != 0;) {
        const usize n = std::min(left, sizeof(chunk));
        if (!guarded_copy(chunk, at, n)) return false;
        value = fnv1a64_bytes(chunk, n, value);
        at += n;
        left -= n;
    }
    hash = value;
    return true;
}

}  // namespace vitreo

#if defined(__aarch64__)

// A leaf without a frame, so a fault anywhere in it can return for it: LR and
// SP are the caller's throughout.
extern "C" {
bool vitreo_guarded_copy(void* dst, const void* src, vitreo::usize size) noexcept;
extern const char vitreo_guarded_copy_failed[];
}

__asm__(
    ".text\n"
    ".p2align 4\n"
    ".private_extern _vitreo_guarded_copy\n"
    ".globl _vitreo_guarded_copy\n"
    "_vitreo_guarded_copy:\n"
    "  subs x2, x2, #16\n"
    "  b.lo 2f\n"
    "1: ldp x3, x4, [x1], #16\n"
    "  stp x3, x4, [x0], #16\n"
    "  subs x2, x2, #16\n"
    "  b.hs 1b\n"
    // The low four bits still count what is left.
    "2: tbz w2, #3, 3f\n"
    "  ldr x3, [x1], #8\n"
    "  str x3, [x0], #8\n"
    "3: tbz w2, #2, 4f\n"
    "  ldr w3, [x1], #4\n"
    "  str w3, [x0], #4\n"
    "4: tbz w2, #1, 5f\n"
    "  ldrh w3, [x1], #2\n"
    "  strh w3, [x0], #2\n"
    "5: tbz w2, #0, 6f\n"
    "  ldrb w3, [x1]\n"
    "  strb w3, [x0]\n"
    "6: mov w0, #1\n"
    "  ret\n"
    ".private_extern _vitreo_guarded_copy_failed\n"
    ".globl _vitreo_guarded_copy_failed\n"
    "_vitreo_guarded_copy_failed:\n"
    "  mov w0, #0\n"
    "  ret\n");

namespace vitreo {

bool guarded_copy(void* dst, const void* src, usize size) noexcept {
    return vitreo_guarded_copy(dst, src, size);
}

uintptr_t guarded_copy_resume(uintptr_t pc) noexcept {
    const auto first = reinterpret_cast<uintptr_t>(&vitreo_guarded_copy);
    const auto failed = reinterpret_cast<uintptr_t>(vitreo_guarded_copy_failed);
    return pc >= first && pc < failed ? failed : 0;
}

}  // namespace vitreo

#else

namespace vitreo {

bool guarded_copy(void* dst, const void* src, usize size) noexcept {
    std::memcpy(dst, src, size);
    return true;
}

uintptr_t guarded_copy_resume(uintptr_t) noexcept { return 0; }

}  // namespace vitreo

#endif
