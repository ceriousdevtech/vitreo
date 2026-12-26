/// @file rpcrt4.cpp
/// @brief rpcrt4.dll UUID API implementation.

#include "rpcrt4.hpp"
#include "winapi/common/guid_text.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/kernel32/memory/global_local.hpp"
#include "winapi/com/ole32/task_memory.hpp"
#include "winapi/system/ntdll/nt_uuid_allocator.hpp"

#include <array>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <vitreo/winapi/hresult.hpp>

namespace vitreo::winapi::inline rpcrt4 {

/// Draw 16 cryptographically-arbitrary bytes and stamp them as an RFC 4122
/// version-4 (random) UUID, which is what Windows' UuidCreate produces.
/// Uniqueness is the whole contract here: callers use these as correlation
/// keys, so two calls must never collide.
std::array<u8, kUuidSize> generate_uuid_v4() {
    // Every UUID draws 122 fresh bits from the host CSPRNG, as Windows'
    // UuidCreate draws a random version-4 UUID (tools/oracle_probe/
    // iphlp_misc_probe uuid-create version4=1). A mt19937 seeded with one
    // 32-bit value has only 2^32 possible streams, so two processes collide
    // with birthday probability after ~65k launches and every value is
    // predictable from any earlier one.
    std::array<u8, kUuidSize> uuid{};
    ::arc4random_buf(uuid.data(), uuid.size());

    // These bytes are consumed as a Windows GUID/UUID *struct*, not as an
    // RFC 4122 wire encoding: Data1/Data2/Data3 are little-endian (see
    // format_uuid, which reads them that way). RFC 4122 puts the version in
    // the high nibble of wire octet 6, and that octet is Data3's HIGH byte --
    // which is octet 7 in struct order. Stamping octet 6 instead leaves the
    // version nibble inside Data3's low byte, where no caller looks: the GUID
    // then fails a `(Data3 >> 12) == 4` check even though it is random.
    uuid[7] = static_cast<u8>((uuid[7] & 0x0F) | 0x40);
    // Variant lives in Data4[0], a plain byte array with no swap, so octet 8
    // is octet 8 either way.
    uuid[8] = static_cast<u8>((uuid[8] & 0x3F) | 0x80);
    return uuid;
}

namespace {

/// The next version-1 UUID of this process, in struct byte order. The
/// timestamps come from the system-wide NtAllocateUuids blocks, so no two
/// processes hand out the same one.
std::array<u8, kUuidSize> next_sequential_uuid() {
    // 100 ns intervals from 1582-10-15 (the UUID epoch) to 1601-01-01.
    constexpr u64 kGregorianToFiletime = 0x146BF33E42C000ULL;
    static std::mutex lock;
    static ntdll::UuidAllocation block;
    static u32 used = 0;
    std::lock_guard<std::mutex> guard(lock);
    if (used >= block.range) {
        block = ntdll::allocate_uuids();
        used = 0;
    }
    const u64 t = block.time + used + kGregorianToFiletime;
    ++used;

    std::array<u8, kUuidSize> uuid{};
    const u32 time_low = static_cast<u32>(t);
    const u16 time_mid = static_cast<u16>(t >> 32);
    const u16 time_hi = static_cast<u16>(((t >> 48) & 0x0FFF) | 0x1000);
    for (u32 i = 0; i < 4; ++i) uuid[i] = static_cast<u8>(time_low >> (8 * i));
    uuid[4] = static_cast<u8>(time_mid);
    uuid[5] = static_cast<u8>(time_mid >> 8);
    uuid[6] = static_cast<u8>(time_hi);
    uuid[7] = static_cast<u8>(time_hi >> 8);
    const u32 clock_seq = block.sequence & 0x3FFF;
    uuid[8] = static_cast<u8>(((clock_seq >> 8) & 0x3F) | 0x80);
    uuid[9] = static_cast<u8>(clock_seq);
    for (u32 i = 0; i < 6; ++i) uuid[10 + i] = block.seed[i];
    return uuid;
}

/// Read a guest UUID into host bytes in *little-endian struct order*, i.e. the
/// raw 16 bytes exactly as they sit in guest memory.
bool read_uuid(Marshaler& m, GuestAddr addr, std::array<u8, kUuidSize>& out) {
    for (u32 i = 0; i < kUuidSize; ++i) {
        auto b = m.read_u8(addr + i);
        if (!b.is_ok()) return false;
        out[i] = b.value();
    }
    return true;
}

/// Format to the canonical 8-4-4-4-12 lowercase form.
/// Data1/Data2/Data3 are integers, so they render from their little-endian
/// in-memory bytes; Data4 is a byte array and renders in memory order. Getting
/// that distinction wrong yields a plausible-looking but wrong string.
void format_uuid(const std::array<u8, kUuidSize>& u, char out[kUuidStringLen + 1]) {
    const std::string text = format_guid_text(u, GuidTextForm::PlainLower);
    std::memcpy(out, text.c_str(), kUuidStringLen + 1);
}

/// Parse the canonical 8-4-4-4-12 form (optional enclosing braces) into the
/// guest UUID memory layout. Inverse of format_uuid.
bool parse_uuid_string(const char* text, std::array<u8, kUuidSize>& out) {
    if (text == nullptr) return false;
    // Both braces or none; `out` is written only on success.
    const auto bytes = parse_guid_braced_or_plain(std::string_view(text));
    if (!bytes) return false;
    out = *bytes;
    return true;
}

/// The objects create_rpcrt4_thunks' handlers reach. Every member is one the
/// old lambdas captured by reference, so each already outlives the registry;
/// the table's entries share ownership of the struct itself.
struct Rpcrt4Ctx {
    GlobalLocalManager& heap;
    ComTaskMemoryManager& task_memory;
    NdrProxyRegistrar& proxies;
};

// RPC_STATUS UuidCreate(UUID *Uuid)  -- 1 arg, stdcall_bytes=4.
//
// Returns RPC_S_OK and writes 16 bytes. Windows can also return
// RPC_S_UUID_LOCAL_ONLY (1824) when it falls back to a node-less UUID, but
// that is a *success* code callers treat as OK; a v4 UUID is globally
// unique by construction, so plain RPC_S_OK is the correct answer.
void rpcrt4_UuidCreate(Marshaler& m) {
            const GuestAddr out = m.arg_ptr(0);
            if (out == 0) {
                m.set_return(rpc_status::RPC_S_INVALID_ARG);
                return;
            }
            const auto uuid = generate_uuid_v4();
            for (u32 i = 0; i < kUuidSize; ++i) {
                (void)m.write_u8(out + i, uuid[i]);
            }
            char text[kUuidStringLen + 1];
            format_uuid(uuid, text);
            VITREO_TRACE("[rpcrt4] UuidCreate -> %s\n", text);
            m.set_return(rpc_status::RPC_S_OK);
}

// RPC_STATUS UuidCreateSequential(UUID *Uuid) -- 1 arg, stdcall_bytes=4.
// Measured on Windows 11 x64 and x86 (rpc_uuid_sequential_probe.expected):
//   - RPC_S_OK, version 1, RFC 4122 variant, although the kernel's
//     NtAllocateUuids reports RPC_NT_UUID_LOCAL_ONLY.
//   - The 60-bit timestamp is the NtAllocateUuids block (1601 epoch) plus
//     the 1582-10-15 -> 1601-01-01 offset; consecutive calls step by
//     exactly one, and a fresh block is taken once the 10000 run out.
//   - Clock sequence = Sequence & 0x3FFF; node = the kernel's Seed, the
//     machine-wide random node (multicast bit set), not an adapter MAC.
//   - A NULL Uuid is an access violation in the caller, not a status.
void rpcrt4_UuidCreateSequential(Marshaler& m) {
            const GuestAddr out = m.arg_ptr(0);
            if (out == 0) {
                if (!m.raise_access_violation(true, 0)) {
                    m.set_return(rpc_status::RPC_S_INVALID_ARG);
                }
                return;
            }
            const auto uuid = next_sequential_uuid();
            for (u32 i = 0; i < kUuidSize; ++i) {
                if (!m.write_u8(out + i, uuid[i]).is_ok()) {
                    if (!m.raise_access_violation(true, out + i)) {
                        m.set_return(rpc_status::RPC_S_INVALID_ARG);
                    }
                    return;
                }
            }
            m.set_return(rpc_status::RPC_S_OK);
}

// RPC_STATUS UuidToStringA(const UUID *Uuid, RPC_CSTR *StringUuid)
// 2 args, stdcall_bytes=8.
//
// Allocates the string; the caller releases it with RpcStringFreeA. Both
// sides use GlobalLocalManager so the free actually returns the memory.
template <bool Wide>
void rpcrt4_UuidToString(Marshaler& m, Rpcrt4Ctx& ctx) {
            GlobalLocalManager& heap = ctx.heap;
            const bool wide = Wide;
            const GuestAddr uuid_ptr = m.arg_ptr(0);
            const GuestAddr out_ptr  = m.arg_ptr(1);
            if (uuid_ptr == 0 || out_ptr == 0) {
                m.set_return(rpc_status::RPC_S_INVALID_ARG);
                return;
            }
            std::array<u8, kUuidSize> uuid{};
            if (!read_uuid(m, uuid_ptr, uuid)) {
                m.set_return(rpc_status::RPC_S_INVALID_ARG);
                return;
            }
            char text[kUuidStringLen + 1];
            format_uuid(uuid, text);

            const u32 char_size = wide ? 2u : 1u;
            const u32 bytes = (kUuidStringLen + 1) * char_size;
            const u64 addr = heap.global_alloc(GPTR, bytes);
            if (addr == 0) {
                (void)m.write_ptr(out_ptr, 0);
                m.set_return(rpc_status::RPC_S_OUT_OF_MEMORY);
                return;
            }
            const auto base = static_cast<GuestAddr>(addr);
            for (u32 i = 0; i <= kUuidStringLen; ++i) {
                const auto c = static_cast<u8>(text[i]);
                if (wide) (void)m.write_u16(base + i * 2, c);
                else      (void)m.write_u8(base + i, c);
            }
            (void)m.write_ptr(out_ptr, addr);
            VITREO_TRACE("[rpcrt4] UuidToString%s -> \"%s\" at 0x%llx\n",
                         wide ? "W" : "A", text,
                         static_cast<unsigned long long>(addr));
            m.set_return(rpc_status::RPC_S_OK);
}

// RPC_STATUS UuidFromStringA(RPC_CSTR StringUuid, UUID *Uuid) -- 2 args, 8 bytes.
// Learn: NULL StringUuid writes GUID_NULL and returns RPC_S_OK. Invalid text
// returns RPC_S_INVALID_STRING_UUID (1705). Optional enclosing braces OK.
template <bool Wide>
void rpcrt4_UuidFromString(Marshaler& m) {
            const bool wide = Wide;
            const GuestAddr str_ptr = m.arg_ptr(0);
            const GuestAddr uuid_ptr = m.arg_ptr(1);
            if (uuid_ptr == 0) {
                m.set_return(rpc_status::RPC_S_INVALID_ARG);
                return;
            }
            if (str_ptr == 0) {
                for (u32 i = 0; i < kUuidSize; ++i) {
                    (void)m.write_u8(uuid_ptr + i, 0);
                }
                m.set_return(rpc_status::RPC_S_OK);
                return;
            }
            char text[kUuidStringLen + 4] = {}; // room for braces + NUL
            if (wide) {
                for (u32 i = 0; i < sizeof(text) - 1; ++i) {
                    const u16 ch = m.read_u16(str_ptr + i * 2).value_or(0);
                    if (ch == 0) break;
                    if (ch > 0x7F) {
                        m.set_return(rpc_status::RPC_S_INVALID_STRING_UUID);
                        return;
                    }
                    text[i] = static_cast<char>(ch);
                }
            } else {
                for (u32 i = 0; i < sizeof(text) - 1; ++i) {
                    const u8 ch = m.read_u8(str_ptr + i).value_or(0);
                    if (ch == 0) break;
                    text[i] = static_cast<char>(ch);
                }
            }
            std::array<u8, kUuidSize> uuid{};
            if (!parse_uuid_string(text, uuid)) {
                m.set_return(rpc_status::RPC_S_INVALID_STRING_UUID);
                return;
            }
            for (u32 i = 0; i < kUuidSize; ++i) {
                (void)m.write_u8(uuid_ptr + i, uuid[i]);
            }
            VITREO_TRACE("[rpcrt4] UuidFromString%s(\"%s\") OK\n",
                         wide ? "W" : "A", text);
            m.set_return(rpc_status::RPC_S_OK);
}

// RPC_STATUS RpcStringFreeA(RPC_CSTR *String) -- 1 arg, stdcall_bytes=4.
//
// Frees the buffer and NULLs the caller's pointer. Windows tolerates a
// pointer to NULL (nothing to free) and still reports RPC_S_OK, so callers
// may free twice; only a NULL `String` itself is invalid.
template <bool Wide>
void rpcrt4_RpcStringFree(Marshaler& m, Rpcrt4Ctx& ctx) {
            GlobalLocalManager& heap = ctx.heap;
            const bool wide = Wide;
            const GuestAddr pp = m.arg_ptr(0);
            if (pp == 0) {
                m.set_return(rpc_status::RPC_S_INVALID_ARG);
                return;
            }
            const auto sp = m.read_ptr(pp);
            if (!sp.is_ok()) {
                m.set_return(rpc_status::RPC_S_INVALID_ARG);
                return;
            }
            const u64 addr = sp.value();
            if (addr != 0) {
                (void)heap.global_free(addr);
                (void)m.write_ptr(pp, 0);
            }
            VITREO_TRACE("[rpcrt4] RpcStringFree%s(0x%llx)\n",
                         wide ? "W" : "A",
                         static_cast<unsigned long long>(addr));
            m.set_return(rpc_status::RPC_S_OK);
}

// -------------------------------------------------------------------------
// NdrDll* -- self-registration for MIDL proxy/stub DLLs.
//
// The stdcall_bytes on these matter as much as the return values: as
// missing-export stubs they popped nothing, so DllRegisterServer returned
// through a stack slot 12 bytes off and jumped into its own PE header.
// -------------------------------------------------------------------------

// HRESULT NdrDllRegisterProxy(HMODULE, const ProxyFileInfo **, const CLSID *)
void rpcrt4_NdrDllRegisterProxy(Marshaler& m, Rpcrt4Ctx& ctx) {
    m.set_return(ctx.proxies.register_proxy(m));
}

// HRESULT NdrDllUnregisterProxy(HMODULE, const ProxyFileInfo **, const CLSID *)
void rpcrt4_NdrDllUnregisterProxy(Marshaler& m, Rpcrt4Ctx& ctx) {
    m.set_return(ctx.proxies.unregister_proxy(m));
}

// HRESULT NdrDllGetClassObject(REFCLSID, REFIID, void **ppv,
//                              const ProxyFileInfo **, const CLSID *,
//                              CStdPSFactoryBuffer *)
//
// Learn: returns S_OK with an IPSFactoryBuffer. Initialize the guest
// CStdPSFactoryBuffer the MIDL proxy passes in; CreateProxy/CreateStub
// still return E_NOTIMPL until an NDR wire engine exists.
void rpcrt4_NdrDllGetClassObject(Marshaler& m, Rpcrt4Ctx& ctx) {
    m.set_return(ctx.proxies.get_class_object(m));
}

// HRESULT NdrDllCanUnloadNow(CStdPSFactoryBuffer *)
void rpcrt4_NdrDllCanUnloadNow(Marshaler& m, Rpcrt4Ctx& ctx) {
    m.set_return(ctx.proxies.can_unload_now(m));
}

// IPSFactoryBuffer methods hosted on the CStdPSFactoryBuffer from
// NdrDllGetClassObject (This-call stdcall).
void rpcrt4_PSFactory_QueryInterface(Marshaler& m, Rpcrt4Ctx& ctx) {
    ctx.proxies.psfactory_query_interface(m);
}
void rpcrt4_PSFactory_AddRef(Marshaler& m, Rpcrt4Ctx& ctx) {
    ctx.proxies.psfactory_add_ref(m);
}
void rpcrt4_PSFactory_Release(Marshaler& m, Rpcrt4Ctx& ctx) {
    ctx.proxies.psfactory_release(m);
}
// CreateProxy(This, pUnkOuter, riid, ppProxy, ppv) -- 5 pointer args
void rpcrt4_PSFactory_CreateProxy(Marshaler& m, Rpcrt4Ctx& ctx) {
    ctx.proxies.psfactory_create_proxy(m);
}
// CreateStub(This, riid, pUnkServer, ppStub) -- 4 pointer args
void rpcrt4_PSFactory_CreateStub(Marshaler& m, Rpcrt4Ctx& ctx) {
    ctx.proxies.psfactory_create_stub(m);
}

// ULONG NdrCStdStubBuffer_Release(IRpcStubBuffer *This, IPSFactoryBuffer *pPSF)
//
// MIDL-generated stub vtables point IUnknown::Release here (rpcproxy.h).
// Without a live stub-buffer engine, report refcount 0. Two pointer args
// → 8 stdcall bytes on x86.
void rpcrt4_NdrCStdStubBuffer_Release(Marshaler& m) {
            (void)m.arg_ptr(0);
            (void)m.arg_ptr(1);
            VITREO_TRACE("[rpcrt4] NdrCStdStubBuffer_Release: no stub buffer "
                         "engine -> 0\n");
            m.set_return(0u);
}

// ULONG NdrCStdStubBuffer2_Release(IRpcStubBuffer *This, IPSFactoryBuffer *pPSF)
// Same contract as the non-2 form for the v2 stub buffer layout.
void rpcrt4_NdrCStdStubBuffer2_Release(Marshaler& m) {
            (void)m.arg_ptr(0);
            (void)m.arg_ptr(1);
            VITREO_TRACE("[rpcrt4] NdrCStdStubBuffer2_Release: no stub buffer "
                         "engine -> 0\n");
            m.set_return(0u);
}

// void* NdrOleAllocate(size_t Size) -- CoTaskMemAlloc wrapper (rpcndr.h).
// size_t is 4 bytes on PE32, 8 on PE64; Marshaler::arg(0) covers both.
// Zero size still allocates a valid zero-length block (Learn contract).
void rpcrt4_NdrOleAllocate(Marshaler& m, Rpcrt4Ctx& ctx) {
            ComTaskMemoryManager& task_memory = ctx.task_memory;
            const u64 size = m.arg(0);
            const GuestAddr addr = task_memory.allocate(size);
            VITREO_TRACE("[rpcrt4] NdrOleAllocate(%llu) -> 0x%llx\n",
                         static_cast<unsigned long long>(size),
                         static_cast<unsigned long long>(addr));
            m.set_return(addr);
}

// void NdrOleFree(void *NodeToFree) -- CoTaskMemFree wrapper.
void rpcrt4_NdrOleFree(Marshaler& m, Rpcrt4Ctx& ctx) {
            ComTaskMemoryManager& task_memory = ctx.task_memory;
            const GuestAddr addr = m.arg_ptr(0);
            if (addr != 0) {
                task_memory.free(addr);
            }
            VITREO_TRACE("[rpcrt4] NdrOleFree(0x%llx)\n",
                         static_cast<unsigned long long>(addr));
            m.set_return(0);
}

// ---------------------------------------------------------------------
// CStdStubBuffer_* / IUnknown_*_Proxy -- MIDL stub vtable targets
// (rpcproxy.h). ISSetup.dll GetProcAddress-probes the set during DllMain.
// Vitreo has no NDR stub-buffer engine (NdrDllGetClassObject refuses), so
// these answer the documented HRESULT / refcount shapes without inventing
// a live IRpcStubBuffer. Arity from Learn signatures (ptr = 4 x86 bytes).
// ---------------------------------------------------------------------
using hresult::E_NOINTERFACE;
using hresult::E_NOTIMPL;
constexpr u32 E_NOINTERFACE_OR_NOTIMPL = E_NOINTERFACE;

/// CStdStubBuffer_QueryInterface and IUnknown_QueryInterface_Proxy.
void rpcrt4_qi_fail(Marshaler& m) {
        (void)m.arg_ptr(0);
        (void)m.arg_ptr(1);
        const GuestAddr ppv = m.arg_ptr(2);
        if (ppv != 0) (void)m.write_ptr(ppv, 0);
        m.set_return(E_NOINTERFACE);
}

void rpcrt4_CStdStubBuffer_AddRef(Marshaler& m) { (void)m.arg_ptr(0); m.set_return(1u); }
void rpcrt4_IUnknown_AddRef_Proxy(Marshaler& m) { (void)m.arg_ptr(0); m.set_return(1u); }

void rpcrt4_CStdStubBuffer_Release(Marshaler& m) { (void)m.arg_ptr(0); m.set_return(0u); }
void rpcrt4_IUnknown_Release_Proxy(Marshaler& m) { (void)m.arg_ptr(0); m.set_return(0u); }

void rpcrt4_CStdStubBuffer_Connect(Marshaler& m) {
            (void)m.arg_ptr(0); (void)m.arg_ptr(1);
            m.set_return(E_NOTIMPL);
}
void rpcrt4_CStdStubBuffer_Disconnect(Marshaler& m) { (void)m.arg_ptr(0); m.set_return(0); }
void rpcrt4_CStdStubBuffer_Invoke(Marshaler& m) {
            (void)m.arg_ptr(0); (void)m.arg_ptr(1); (void)m.arg_ptr(2);
            m.set_return(E_NOTIMPL);
}
void rpcrt4_CStdStubBuffer_IsIIDSupported(Marshaler& m) {
            (void)m.arg_ptr(0); (void)m.arg_ptr(1);
            m.set_return(0); // NULL IRpcStubBuffer*
}
void rpcrt4_CStdStubBuffer_CountRefs(Marshaler& m) { (void)m.arg_ptr(0); m.set_return(0u); }
void rpcrt4_CStdStubBuffer_DebugServerQueryInterface(Marshaler& m) {
            (void)m.arg_ptr(0);
            const GuestAddr ppv = m.arg_ptr(1);
            if (ppv != 0) (void)m.write_ptr(ppv, 0);
            m.set_return(E_NOINTERFACE_OR_NOTIMPL);
}
void rpcrt4_CStdStubBuffer_DebugServerRelease(Marshaler& m) {
            (void)m.arg_ptr(0); (void)m.arg_ptr(1);
            m.set_return(0); // void
}

// NdrStub* / NdrProxy* -- MIDL-generated stub/proxy call plumbing
// (rpcndr.h). Same GetProcAddress probe set as CStdStubBuffer_*. Without an
// NDR engine these fail: HRESULT E_NOTIMPL / RPC_E_UNEXPECTED /
// NULL buffer pointers, with correct stdcall pops.
constexpr u32 RPC_E_UNEXPECTED = 0x8001FFFFu;

void rpcrt4_NdrStubForwardingFunction(Marshaler& m) {
            (void)m.arg_ptr(0); (void)m.arg_ptr(1);
            (void)m.arg_ptr(2); (void)m.arg_ptr(3);
            m.set_return(E_NOTIMPL);
}
void rpcrt4_NdrStubInitialize(Marshaler& m) {
            (void)m.arg_ptr(0); (void)m.arg_ptr(1);
            (void)m.arg_ptr(2); (void)m.arg_ptr(3);
            m.set_return(0); // void
}
void rpcrt4_NdrStubGetBuffer(Marshaler& m) {
            (void)m.arg_ptr(0); (void)m.arg_ptr(1); (void)m.arg_ptr(2);
            m.set_return(RPC_E_UNEXPECTED);
}
void rpcrt4_NdrStubCall(Marshaler& m) {
            (void)m.arg_ptr(0); (void)m.arg_ptr(1);
            (void)m.arg_ptr(2); (void)m.arg_ptr(3);
            m.set_return(static_cast<u32>(-1)); // LONG error
}
void rpcrt4_NdrStubCall2(Marshaler& m) {
            (void)m.arg_ptr(0); (void)m.arg_ptr(1);
            (void)m.arg_ptr(2); (void)m.arg_ptr(3);
            m.set_return(static_cast<u32>(-1));
}
void rpcrt4_NdrProxyInitialize(Marshaler& m) {
            (void)m.arg_ptr(0); (void)m.arg_ptr(1);
            (void)m.arg_ptr(2); (void)m.arg_ptr(3); (void)m.arg(4);
            m.set_return(0); // void
}
void rpcrt4_NdrProxyGetBuffer(Marshaler& m) {
            (void)m.arg_ptr(0); (void)m.arg_ptr(1);
            m.set_return(RPC_E_UNEXPECTED);
}
void rpcrt4_NdrProxySendReceive(Marshaler& m) {
            (void)m.arg_ptr(0); (void)m.arg_ptr(1);
            m.set_return(RPC_E_UNEXPECTED);
}
void rpcrt4_NdrProxyFreeBuffer(Marshaler& m) {
            (void)m.arg_ptr(0); (void)m.arg_ptr(1);
            m.set_return(0); // void
}
void rpcrt4_NdrProxyErrorHandler(Marshaler& m) {
            const u32 dw = static_cast<u32>(m.arg(0));
            m.set_return(dw != 0 ? dw : RPC_E_UNEXPECTED);
}

// Remaining MIDL NDR marshalling helpers. ISSetup's DllMain walks a long
// GetProcAddress checklist of these symbols; each missing name aborts with
// a MessageBox before any of them are called. Register the documented x86
// stdcall arities (from public MIDL/rpcndr export tables) and return 0 /
// NULL so a later real call fails visibly rather than corrupting the stack.
// One instantiation per stdcall byte count (the rows below).
template <u16 Bytes>
void rpcrt4_ndr_surface_stub(Marshaler& m) {
                const u16 bytes = Bytes;
                // Consume declared stdcall args so a mistaken call cannot
                // leave the guest stack unbalanced; return 0/NULL.
                const u32 argc = static_cast<u32>(bytes) / 4u;
                for (u32 i = 0; i < argc; ++i) (void)m.arg(i);
                m.set_return(0);
}

// Rpc* / I_Rpc* runtime entry points (same GetProcAddress checklist pattern).
// The old per-row lambda tested its captured name against
// "RpcRaiseException"; the row for that one name instantiates
// IsRpcRaiseException = true, every other row false.
template <u16 Bytes, bool IsRpcRaiseException>
void rpcrt4_rpc_surface_stub(Marshaler& m) {
                const u16 bytes = Bytes;
                const u32 argc = static_cast<u32>(bytes) / 4u;
                for (u32 i = 0; i < argc; ++i) (void)m.arg(i);
                // RpcRaiseException must not return on Windows; without a full
                // RPC exception path, log and leave EAX=status for diagnosis.
                if (IsRpcRaiseException) {
                    VITREO_TRACE("[rpcrt4] RpcRaiseException(0x%x) — no RPC "
                                 "exception engine\n",
                                 static_cast<unsigned>(m.arg(0)));
                }
                m.set_return(0);
}

/// Every rpcrt4 export, in registration order (thunk addresses follow it).
constexpr ExportRow<Rpcrt4Ctx> kRpcrt4Exports[] = {
    row<Rpcrt4Ctx, rpcrt4_UuidCreate>("UuidCreate", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_UuidCreateSequential>("UuidCreateSequential", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_UuidToString<false>>("UuidToStringA", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_UuidToString<true>>("UuidToStringW", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_UuidFromString<false>>("UuidFromStringA", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_UuidFromString<true>>("UuidFromStringW", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_RpcStringFree<false>>("RpcStringFreeA", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_RpcStringFree<true>>("RpcStringFreeW", 0, 4),
    // NdrDll* proxy/stub self-registration and the IPSFactoryBuffer methods.
    row<Rpcrt4Ctx, rpcrt4_NdrDllRegisterProxy>("NdrDllRegisterProxy", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_NdrDllUnregisterProxy>("NdrDllUnregisterProxy", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_NdrDllGetClassObject>("NdrDllGetClassObject", 0, 24),
    row<Rpcrt4Ctx, rpcrt4_NdrDllCanUnloadNow>("NdrDllCanUnloadNow", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_PSFactory_QueryInterface>("Vitreo_PSFactory_QueryInterface", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_PSFactory_AddRef>("Vitreo_PSFactory_AddRef", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_PSFactory_Release>("Vitreo_PSFactory_Release", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_PSFactory_CreateProxy>("Vitreo_PSFactory_CreateProxy", 0, 20),
    row<Rpcrt4Ctx, rpcrt4_PSFactory_CreateStub>("Vitreo_PSFactory_CreateStub", 0, 16),
    // Stub-buffer Release, NdrOle*, CStdStubBuffer_* / IUnknown_*_Proxy,
    // NdrStub* / NdrProxy*.
    row<Rpcrt4Ctx, rpcrt4_NdrCStdStubBuffer_Release>("NdrCStdStubBuffer_Release", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_NdrCStdStubBuffer2_Release>("NdrCStdStubBuffer2_Release", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_NdrOleAllocate>("NdrOleAllocate", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_NdrOleFree>("NdrOleFree", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_qi_fail>("CStdStubBuffer_QueryInterface", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_qi_fail>("IUnknown_QueryInterface_Proxy", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_CStdStubBuffer_AddRef>("CStdStubBuffer_AddRef", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_IUnknown_AddRef_Proxy>("IUnknown_AddRef_Proxy", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_CStdStubBuffer_Release>("CStdStubBuffer_Release", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_IUnknown_Release_Proxy>("IUnknown_Release_Proxy", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_CStdStubBuffer_Connect>("CStdStubBuffer_Connect", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_CStdStubBuffer_Disconnect>("CStdStubBuffer_Disconnect", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_CStdStubBuffer_Invoke>("CStdStubBuffer_Invoke", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_CStdStubBuffer_IsIIDSupported>("CStdStubBuffer_IsIIDSupported", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_CStdStubBuffer_CountRefs>("CStdStubBuffer_CountRefs", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_CStdStubBuffer_DebugServerQueryInterface>("CStdStubBuffer_DebugServerQueryInterface", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_CStdStubBuffer_DebugServerRelease>("CStdStubBuffer_DebugServerRelease", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_NdrStubForwardingFunction>("NdrStubForwardingFunction", 0, 16),
    row<Rpcrt4Ctx, rpcrt4_NdrStubInitialize>("NdrStubInitialize", 0, 16),
    row<Rpcrt4Ctx, rpcrt4_NdrStubGetBuffer>("NdrStubGetBuffer", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_NdrStubCall>("NdrStubCall", 0, 16),
    row<Rpcrt4Ctx, rpcrt4_NdrStubCall2>("NdrStubCall2", 0, 16),
    row<Rpcrt4Ctx, rpcrt4_NdrProxyInitialize>("NdrProxyInitialize", 0, 20),
    row<Rpcrt4Ctx, rpcrt4_NdrProxyGetBuffer>("NdrProxyGetBuffer", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_NdrProxySendReceive>("NdrProxySendReceive", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_NdrProxyFreeBuffer>("NdrProxyFreeBuffer", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_NdrProxyErrorHandler>("NdrProxyErrorHandler", 0, 4),
    // Remaining MIDL NDR marshalling helpers (rpcrt4_ndr_surface_stub).
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<8>>("NdrAllocate", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<4>>("NdrAsyncServerCall", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrByteCountPointerBufferSize", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrByteCountPointerFree", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrByteCountPointerMarshall", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<16>>("NdrByteCountPointerUnmarshall", 0, 16),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrClearOutParameters", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrClientContextMarshall", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrClientContextUnmarshall", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<16>>("NdrClientInitializeNew", 0, 16),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrComplexArrayBufferSize", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrComplexArrayFree", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrComplexArrayMarshall", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<8>>("NdrComplexArrayMemorySize", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<16>>("NdrComplexArrayUnmarshall", 0, 16),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrComplexStructBufferSize", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrComplexStructFree", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrComplexStructMarshall", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<8>>("NdrComplexStructMemorySize", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<16>>("NdrComplexStructUnmarshall", 0, 16),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrConformantArrayBufferSize", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrConformantArrayFree", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrConformantArrayMarshall", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<8>>("NdrConformantArrayMemorySize", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<16>>("NdrConformantArrayUnmarshall", 0, 16),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrConformantStringBufferSize", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrConformantStringMarshall", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<8>>("NdrConformantStringMemorySize", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<16>>("NdrConformantStringUnmarshall", 0, 16),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrConformantStructBufferSize", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrConformantStructFree", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrConformantStructMarshall", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<8>>("NdrConformantStructMemorySize", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<16>>("NdrConformantStructUnmarshall", 0, 16),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrConformantVaryingArrayBufferSize", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrConformantVaryingArrayFree", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrConformantVaryingArrayMarshall", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<8>>("NdrConformantVaryingArrayMemorySize", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<16>>("NdrConformantVaryingArrayUnmarshall", 0, 16),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrConformantVaryingStructBufferSize", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrConformantVaryingStructFree", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrConformantVaryingStructMarshall", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<8>>("NdrConformantVaryingStructMemorySize", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<16>>("NdrConformantVaryingStructUnmarshall", 0, 16),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<8>>("NdrContextHandleInitialize", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrContextHandleSize", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrConvert2", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<8>>("NdrConvert", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<4>>("NdrCorrelationFree", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<16>>("NdrCorrelationInitialize", 0, 16),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<4>>("NdrCorrelationPass", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrEncapsulatedUnionBufferSize", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrEncapsulatedUnionFree", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrEncapsulatedUnionMarshall", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<8>>("NdrEncapsulatedUnionMemorySize", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<16>>("NdrEncapsulatedUnionUnmarshall", 0, 16),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrFixedArrayBufferSize", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrFixedArrayFree", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrFixedArrayMarshall", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<8>>("NdrFixedArrayMemorySize", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<16>>("NdrFixedArrayUnmarshall", 0, 16),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<4>>("NdrFreeBuffer", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<8>>("NdrFullPointerFree", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrFullPointerInsertRefId", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<16>>("NdrFullPointerQueryPointer", 0, 16),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<16>>("NdrFullPointerQueryRefId", 0, 16),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<4>>("NdrFullPointerXlatFree", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<8>>("NdrFullPointerXlatInit", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrGetBuffer", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrGetUserMarshalInfo", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrInterfacePointerBufferSize", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrInterfacePointerFree", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrInterfacePointerMarshall", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<8>>("NdrInterfacePointerMemorySize", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<16>>("NdrInterfacePointerUnmarshall", 0, 16),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<16>>("NdrMapCommAndFaultStatus", 0, 16),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<20>>("NdrMesTypeDecode2", 0, 20),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<20>>("NdrMesTypeEncode2", 0, 20),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<20>>("NdrMesTypeFree2", 0, 20),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrNonConformantStringBufferSize", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrNonConformantStringMarshall", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<8>>("NdrNonConformantStringMemorySize", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<16>>("NdrNonConformantStringUnmarshall", 0, 16),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrNonEncapsulatedUnionBufferSize", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrNonEncapsulatedUnionFree", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrNonEncapsulatedUnionMarshall", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<8>>("NdrNonEncapsulatedUnionMemorySize", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<16>>("NdrNonEncapsulatedUnionUnmarshall", 0, 16),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrPointerBufferSize", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrPointerFree", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrPointerMarshall", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<8>>("NdrPointerMemorySize", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<16>>("NdrPointerUnmarshall", 0, 16),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<16>>("NdrRangeUnmarshall", 0, 16),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<4>>("NdrRpcSmSetClientToOsf", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<8>>("NdrSendReceive", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<4>>("NdrServerCall2", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<4>>("NdrServerCall", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrServerContextMarshall", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<16>>("NdrServerContextNewMarshall", 0, 16),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<8>>("NdrServerContextNewUnmarshall", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<4>>("NdrServerContextUnmarshall", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrServerInitializeNew", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrSimpleStructBufferSize", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrSimpleStructFree", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrSimpleStructMarshall", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<8>>("NdrSimpleStructMemorySize", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<16>>("NdrSimpleStructUnmarshall", 0, 16),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrSimpleTypeMarshall", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrSimpleTypeUnmarshall", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrUserMarshalBufferSize", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrUserMarshalFree", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrUserMarshalMarshall", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<8>>("NdrUserMarshalMemorySize", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<16>>("NdrUserMarshalUnmarshall", 0, 16),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrVaryingArrayBufferSize", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrVaryingArrayFree", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrVaryingArrayMarshall", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<8>>("NdrVaryingArrayMemorySize", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<16>>("NdrVaryingArrayUnmarshall", 0, 16),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrXmitOrRepAsBufferSize", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrXmitOrRepAsFree", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<12>>("NdrXmitOrRepAsMarshall", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<8>>("NdrXmitOrRepAsMemorySize", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_ndr_surface_stub<16>>("NdrXmitOrRepAsUnmarshall", 0, 16),
    // Rpc* / I_Rpc* runtime entry points (rpcrt4_rpc_surface_stub).
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<4, false>>("I_RpcAllocate", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<4, false>>("I_RpcExceptionFilter", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<4, false>>("I_RpcFree", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<4, false>>("I_RpcFreeBuffer", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<4, false>>("I_RpcGetBuffer", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<0, false>>("I_RpcGetCurrentCallHandle", 0, 0),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<4, false>>("I_RpcMapWin32Status", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<4, false>>("I_RpcReceive", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<4, false>>("I_RpcSend", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<4, false>>("I_RpcSendReceive", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<8, false>>("RpcBindingCopy", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<4, false>>("RpcBindingFree", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<8, false>>("RpcBindingFromStringBindingA", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<8, false>>("RpcBindingFromStringBindingW", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<8, false>>("RpcBindingInqObject", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<4, false>>("RpcBindingReset", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<8, false>>("RpcBindingSetObject", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<8, false>>("RpcBindingToStringBindingA", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<8, false>>("RpcBindingToStringBindingW", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<4, false>>("RpcBindingVectorFree", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<8, false>>("RpcEpResolveBinding", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<8, false>>("RpcIfInqId", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<4, false>>("RpcImpersonateClient", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<0, false>>("RpcMgmtEnableIdleCleanup", 0, 0),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<8, false>>("RpcMgmtInqIfIds", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<4, false>>("RpcMgmtIsServerListening", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<4, false>>("RpcMgmtSetCancelTimeout", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<8, false>>("RpcMgmtSetComTimeout", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<4, false>>("RpcMgmtStopServerListening", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<0, false>>("RpcMgmtWaitServerListen", 0, 0),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<4, false>>("RpcNetworkIsProtseqValidA", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<4, false>>("RpcNetworkIsProtseqValidW", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<8, false>>("RpcObjectSetType", 0, 8),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<4, true>>("RpcRaiseException", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<0, false>>("RpcRevertToSelf", 0, 0),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<4, false>>("RpcRevertToSelfEx", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<4, false>>("RpcServerInqBindings", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<12, false>>("RpcServerListen", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<12, false>>("RpcServerRegisterIf", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<28, false>>("RpcServerRegisterIf2", 0, 28),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<24, false>>("RpcServerRegisterIfEx", 0, 24),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<12, false>>("RpcServerUnregisterIf", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<12, false>>("RpcServerUnregisterIfEx", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<12, false>>("RpcServerUseProtseqA", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<16, false>>("RpcServerUseProtseqEpA", 0, 16),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<16, false>>("RpcServerUseProtseqEpW", 0, 16),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<12, false>>("RpcServerUseProtseqW", 0, 12),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<4, false>>("RpcSsDestroyClientContext", 0, 4),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<0, false>>("RpcSsDontSerializeContext", 0, 0),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<24, false>>("RpcStringBindingComposeA", 0, 24),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<24, false>>("RpcStringBindingComposeW", 0, 24),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<24, false>>("RpcStringBindingParseA", 0, 24),
    row<Rpcrt4Ctx, rpcrt4_rpc_surface_stub<24, false>>("RpcStringBindingParseW", 0, 24),
};

} // namespace

DllExports create_rpcrt4_thunks(GlobalLocalManager& heap,
                                ComTaskMemoryManager& task_memory,
                                NdrProxyRegistrar& proxies) {
    DllExports exports;
    auto ctx = std::make_shared<Rpcrt4Ctx>(Rpcrt4Ctx{heap, task_memory, proxies});
    append_rows(exports, kRpcrt4Exports, ctx);
    return exports;
}

} // namespace vitreo::winapi::rpcrt4
