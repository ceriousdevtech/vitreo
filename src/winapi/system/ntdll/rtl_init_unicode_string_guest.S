/* SPDX-License-Identifier: LGPL-2.1-only */
/* Standalone, position-independent Windows guest code. The generator also
 * compiles this file as C to verify the offsets against the Windows headers. */
#define LENGTH_OFFSET 0
#define CAPACITY_OFFSET 2
#if __SIZEOF_POINTER__ == 8
#define BUFFER_OFFSET 8
#else
#define BUFFER_OFFSET 4
#endif

#ifdef __ASSEMBLER__
.intel_syntax noprefix
.text

/* Windows clears both lengths and publishes Buffer before touching Source.
 * Scan even when the result will saturate at 65532 bytes. */
#if __SIZEOF_POINTER__ == 8
    test rdx, rdx
    mov dword ptr [rcx + LENGTH_OFFSET], 0
    mov [rcx + BUFFER_OFFSET], rdx
    jz .Lreturn
    mov r8, rdx
.Lscan:
    cmp word ptr [r8], 0
    je .Llength
    add r8, 2
    jmp .Lscan
.Llength:
    sub r8, rdx
    mov eax, 65532
    cmp r8, rax
    cmova r8, rax
    mov [rcx + LENGTH_OFFSET], r8w
    lea eax, [r8 + 2]
    mov [rcx + CAPACITY_OFFSET], ax
.Lreturn:
    ret
#else
    mov ecx, [esp + 4]
    mov edx, [esp + 8]
    test edx, edx
    mov dword ptr [ecx + LENGTH_OFFSET], 0
    mov [ecx + BUFFER_OFFSET], edx
    jz .Lreturn
    mov eax, edx
.Lscan:
    cmp word ptr [eax], 0
    je .Llength
    add eax, 2
    jmp .Lscan
.Llength:
    sub eax, edx
    mov edx, 65532
    cmp eax, edx
    cmova eax, edx
    mov [ecx + LENGTH_OFFSET], ax
    add eax, 2
    mov [ecx + CAPACITY_OFFSET], ax
.Lreturn:
    ret 8
#endif
#else
#include <stddef.h>
#include <windows.h>
#include <winternl.h>

_Static_assert(offsetof(UNICODE_STRING, Length) == LENGTH_OFFSET, "Length");
_Static_assert(offsetof(UNICODE_STRING, MaximumLength) == CAPACITY_OFFSET, "MaximumLength");
_Static_assert(offsetof(UNICODE_STRING, Buffer) == BUFFER_OFFSET, "Buffer");
_Static_assert(sizeof(WCHAR) == 2, "WCHAR size");
#endif
