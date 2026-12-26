// SPDX-License-Identifier: LGPL-2.1-only

/// @file d3d10.cpp
/// @brief d3d10.dll, d3d10_1.dll, d3d10core.dll and d3d10_1core.dll: the
/// module exports.
///
/// Names, ordinals and x86 stdcall cleanup come from the SDK import libraries
/// (d3d10.lib / d3d10_1.lib, dumpbin /headers) and the real DLLs' export
/// tables on Windows (dumpbin /exports, x86 and x64 agree); the core DLLs'
/// cleanup from their x86 disassembly (`ret N`). The device, object, blob and
/// state-block entry points run in D3D11Manager (d3d10_device.cpp); what
/// needs no device state is here.

#include "winapi/graphics/d3d10/d3d10.hpp"
#include "winapi/graphics/d3d10/d3d10_switches.hpp"
#include "winapi/graphics/d3d11/d3d11.hpp"
#include "winapi/graphics/common/graphics_locks.hpp"
#include "winapi/common/locally_unique_id.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "core/memory/guest_memory.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <set>
#include <string>

namespace vitreo::winapi::inline d3d10 {
namespace {

constexpr u32 kSOk = 0x00000000u;
constexpr u32 kENotImpl = 0x80004001u;
constexpr u32 kEInvalidArg = 0x80070057u;
constexpr u32 kStatusSuccess = 0x00000000u;
constexpr u32 kStatusUnsuccessful = 0xC0000001u;
constexpr u32 kStatusNotImplemented = 0xC0000002u;
constexpr u32 kStatusInvalidParameter = 0xC000000Du;

/// One `[vitreo] UNIMPLEMENTED` line per entry point.
void unimplemented_once(const char* dll, const char* api, const char* what) {
    static std::mutex mutex;
    static std::set<std::string> reported;
    std::scoped_lock lock(mutex);
    if (!reported.insert(api).second) return;
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED %s!%s: %s\n", dll, api,
                 what);
}

/// A fail-loudly entry point: NULL every COM out-parameter (at the argument
/// indices given) and return E_NOTIMPL.
ApiHandler fail_loudly(
    const char* dll, const char* api, const char* what,
    std::initializer_list<usize> outputs) {
    std::vector<usize> out(outputs);
    return [dll, api, what, out](Marshaler& m) {
        for (const usize index : out) {
            const GuestAddr address = m.arg_ptr(index);
            if (address != 0) (void)m.write_ptr(address, 0);
        }
        unimplemented_once(dll, api, what);
        m.set_return(kENotImpl);
    };
}

// -- D3D10StateBlockMask* (d3d10effect.h) -------------------------------------
//
// Pure functions of a D3D10_STATE_BLOCK_MASK, measured on Windows
// (d3d10_contract_probe [sb]): every NULL mask is E_INVALIDARG; Enable/
// DisableCapture take a state type 1..24 and an entry range inside it (count
// 0, or one past the type's last entry, is E_INVALIDARG and changes
// nothing); GetSetting answers the raw masked bit (0x80 for entry 7) and 0
// for anything invalid; Difference is XOR, Intersect AND, Union OR.

[[nodiscard]] bool read_mask(GuestMemory& memory, GuestAddr address,
                             std::array<u8, d3d10::STATE_BLOCK_MASK_BYTES>&
                                 mask) {
    return address != 0 &&
           memory.read_bytes(address, mask.data(), mask.size()).is_ok();
}

void mask_all(Marshaler& m, u8 value) {
    const GuestAddr mask = m.arg_ptr(0);
    if (mask == 0) {
        m.set_return(kEInvalidArg);
        return;
    }
    std::array<u8, d3d10::STATE_BLOCK_MASK_BYTES> bytes{};
    bytes.fill(value);
    m.set_return(m.memory().write_bytes(mask, bytes.data(), bytes.size())
                         .is_ok()
                     ? kSOk
                     : kEInvalidArg);
}

void mask_capture(Marshaler& m, bool enable) {
    const GuestAddr mask = m.arg_ptr(0);
    const u32 type = m.arg32(1);
    const u32 start = m.arg32(2);
    const u32 count = m.arg32(3);
    std::array<u8, d3d10::STATE_BLOCK_MASK_BYTES> bytes{};
    if (!read_mask(m.memory(), mask, bytes) || type == 0 ||
        type >= d3d10::kStateMaskRanges.size() || count == 0 ||
        start >= d3d10::kStateMaskRanges[type].entries ||
        count > d3d10::kStateMaskRanges[type].entries - start) {
        m.set_return(kEInvalidArg);
        return;
    }
    const d3d10::StateMaskRange range = d3d10::kStateMaskRanges[type];
    for (u32 index = start; index < start + count; ++index) {
        u8& byte = bytes[range.offset + index / 8];
        const u8 bit = static_cast<u8>(1u << (index % 8));
        byte = enable ? static_cast<u8>(byte | bit)
                      : static_cast<u8>(byte & ~bit);
    }
    m.set_return(
        m.memory().write_bytes(mask, bytes.data(), bytes.size()).is_ok()
            ? kSOk
            : kEInvalidArg);
}

void mask_get_setting(Marshaler& m) {
    std::array<u8, d3d10::STATE_BLOCK_MASK_BYTES> bytes{};
    const u32 type = m.arg32(1);
    const u32 index = m.arg32(2);
    if (!read_mask(m.memory(), m.arg_ptr(0), bytes) || type == 0 ||
        type >= d3d10::kStateMaskRanges.size() ||
        index >= d3d10::kStateMaskRanges[type].entries) {
        m.set_return(0);
        return;
    }
    const d3d10::StateMaskRange range = d3d10::kStateMaskRanges[type];
    m.set_return(bytes[range.offset + index / 8] & (1u << (index % 8)));
}

enum class MaskOp { Difference, Intersect, Union };

void mask_binary(Marshaler& m, MaskOp op) {
    std::array<u8, d3d10::STATE_BLOCK_MASK_BYTES> x{}, y{};
    const GuestAddr result = m.arg_ptr(2);
    if (!read_mask(m.memory(), m.arg_ptr(0), x) ||
        !read_mask(m.memory(), m.arg_ptr(1), y) || result == 0) {
        m.set_return(kEInvalidArg);
        return;
    }
    for (usize i = 0; i < x.size(); ++i) {
        switch (op) {
        case MaskOp::Difference: x[i] = static_cast<u8>(x[i] ^ y[i]); break;
        case MaskOp::Intersect: x[i] = static_cast<u8>(x[i] & y[i]); break;
        case MaskOp::Union: x[i] = static_cast<u8>(x[i] | y[i]); break;
        }
    }
    m.set_return(m.memory().write_bytes(result, x.data(), x.size()).is_ok()
                     ? kSOk
                     : kEInvalidArg);
}

/// The exports d3d10.dll and d3d10_1.dll share, at their ordinals (both
/// modules number the same 29 names alphabetically; ordinals 4 and 5 are
/// D3D10CreateDevice(AndSwapChain) in d3d10.dll and the `1` pair in
/// d3d10_1.dll).
/// One device lock for every entry, as d3d11.dll's.
void d3d10_device_locked(void* wctx, HostCall inner, Marshaler& m) {
    auto& manager = *static_cast<D3D11Manager*>(wctx);
    if (graphics_locks::split_locks()) {
        // A non-COM export takes the DXGI lock (EntryLocks).
        const D3D11Manager::EntryLocks locks(
            manager, D3D11Manager::EntryClass::Export, 0, 0, "d3d10");
        inner(m);
        return;
    }
    std::scoped_lock lock(manager.api_mutex());
    ++manager.api_lock_depth();
    struct DepthGuard {
        D3D11Manager& manager;
        ~DepthGuard() { --manager.api_lock_depth(); }
    } depth_guard{manager};
    inner(m);
}

void d3d10_D3D10GetGeometryShaderProfile(Marshaler& m, D3D11Manager& manager) {
    manager.impl_D3D10GetShaderProfile(m, 'g');
}

void d3d10_D3D10GetInputAndOutputSignatureBlob(Marshaler& m,
                                               D3D11Manager& manager) {
    manager.impl_D3D10GetSignatureBlob(m, true, true);
}

void d3d10_D3D10GetInputSignatureBlob(Marshaler& m, D3D11Manager& manager) {
    manager.impl_D3D10GetSignatureBlob(m, true, false);
}

void d3d10_D3D10GetOutputSignatureBlob(Marshaler& m, D3D11Manager& manager) {
    manager.impl_D3D10GetSignatureBlob(m, false, true);
}

void d3d10_D3D10GetPixelShaderProfile(Marshaler& m, D3D11Manager& manager) {
    manager.impl_D3D10GetShaderProfile(m, 'p');
}

void d3d10_D3D10GetVersion(Marshaler& m) {
    m.set_return_i64(d3d10::RUNTIME_VERSION);
}

void d3d10_D3D10GetVertexShaderProfile(Marshaler& m, D3D11Manager& manager) {
    manager.impl_D3D10GetShaderProfile(m, 'v');
}

void d3d10_D3D10RegisterLayers(Marshaler& m) { m.set_return(kENotImpl); }

void d3d10_D3D10StateBlockMaskDifference(Marshaler& m) {
    mask_binary(m, MaskOp::Difference);
}

void d3d10_D3D10StateBlockMaskDisableAll(Marshaler& m) { mask_all(m, 0x00); }

void d3d10_D3D10StateBlockMaskDisableCapture(Marshaler& m) {
    mask_capture(m, false);
}

void d3d10_D3D10StateBlockMaskEnableAll(Marshaler& m) { mask_all(m, 0xFF); }

void d3d10_D3D10StateBlockMaskEnableCapture(Marshaler& m) {
    mask_capture(m, true);
}

void d3d10_D3D10StateBlockMaskGetSetting(Marshaler& m) { mask_get_setting(m); }

void d3d10_D3D10StateBlockMaskIntersect(Marshaler& m) {
    mask_binary(m, MaskOp::Intersect);
}

void d3d10_D3D10StateBlockMaskUnion(Marshaler& m) {
    mask_binary(m, MaskOp::Union);
}

// The rows of common_exports between its fail-loudly entries (which keep
// their per-DLL handlers), in statement order.
constexpr ExportRow<D3D11Manager> kCreateBlobExports[] = {
    row<D3D11Manager, &D3D11Manager::impl_D3D10CreateBlob>("D3D10CreateBlob",
                                                           3, 8),
};

constexpr ExportRow<D3D11Manager> kCreateDevice1Exports[] = {
    row<D3D11Manager, &D3D11Manager::impl_D3D10CreateDevice1>(
        "D3D10CreateDevice1", 4, 28),
    row<D3D11Manager, &D3D11Manager::impl_D3D10CreateDeviceAndSwapChain1>(
        "D3D10CreateDeviceAndSwapChain1", 5, 36),
};

constexpr ExportRow<D3D11Manager> kCreateDeviceExports[] = {
    row<D3D11Manager, &D3D11Manager::impl_D3D10CreateDevice>(
        "D3D10CreateDevice", 4, 24),
    row<D3D11Manager, &D3D11Manager::impl_D3D10CreateDeviceAndSwapChain>(
        "D3D10CreateDeviceAndSwapChain", 5, 32),
};

constexpr ExportRow<D3D11Manager> kCreateStateBlockExports[] = {
    row<D3D11Manager, &D3D11Manager::impl_D3D10CreateStateBlock>(
        "D3D10CreateStateBlock", 8, 12),
};

constexpr ExportRow<D3D11Manager> kShaderInfoExports[] = {
    row<D3D11Manager, d3d10_D3D10GetGeometryShaderProfile>(
        "D3D10GetGeometryShaderProfile", 11, 4),
    row<D3D11Manager, d3d10_D3D10GetInputAndOutputSignatureBlob>(
        "D3D10GetInputAndOutputSignatureBlob", 12, 12),
    row<D3D11Manager, d3d10_D3D10GetInputSignatureBlob>(
        "D3D10GetInputSignatureBlob", 13, 12),
    row<D3D11Manager, d3d10_D3D10GetOutputSignatureBlob>(
        "D3D10GetOutputSignatureBlob", 14, 12),
    row<D3D11Manager, d3d10_D3D10GetPixelShaderProfile>(
        "D3D10GetPixelShaderProfile", 15, 4),
};

constexpr ExportRow<D3D11Manager> kVersionExports[] = {
    // d3d10.dll's export jumps to d3d10core!D3D10CoreGetVersion: a 64-bit
    // result.
    row<D3D11Manager, d3d10_D3D10GetVersion>("D3D10GetVersion", 17, 0),
    row<D3D11Manager, d3d10_D3D10GetVertexShaderProfile>(
        "D3D10GetVertexShaderProfile", 18, 4),
};

constexpr ExportRow<D3D11Manager> kStateBlockMaskExports[] = {
    // Measured: E_NOTIMPL on Windows too (the export jumps to
    // d3d10core!D3D10CoreRegisterLayers, "mov eax,80004001h; ret").
    row<D3D11Manager, d3d10_D3D10RegisterLayers>("D3D10RegisterLayers", 21, 0),
    row<D3D11Manager, d3d10_D3D10StateBlockMaskDifference>(
        "D3D10StateBlockMaskDifference", 22, 12),
    row<D3D11Manager, d3d10_D3D10StateBlockMaskDisableAll>(
        "D3D10StateBlockMaskDisableAll", 23, 4),
    row<D3D11Manager, d3d10_D3D10StateBlockMaskDisableCapture>(
        "D3D10StateBlockMaskDisableCapture", 24, 16),
    row<D3D11Manager, d3d10_D3D10StateBlockMaskEnableAll>(
        "D3D10StateBlockMaskEnableAll", 25, 4),
    row<D3D11Manager, d3d10_D3D10StateBlockMaskEnableCapture>(
        "D3D10StateBlockMaskEnableCapture", 26, 16),
    row<D3D11Manager, d3d10_D3D10StateBlockMaskGetSetting>(
        "D3D10StateBlockMaskGetSetting", 27, 12),
    row<D3D11Manager, d3d10_D3D10StateBlockMaskIntersect>(
        "D3D10StateBlockMaskIntersect", 28, 12),
    row<D3D11Manager, d3d10_D3D10StateBlockMaskUnion>(
        "D3D10StateBlockMaskUnion", 29, 12),
};

DllExports common_exports(D3D11Manager& manager, const char* dll,
                          bool d3d10_1) {
    DllExports exports;
    const auto add = [&](const char* name, u16 ordinal, u16 stdcall_bytes,
                         ApiHandler handler) {
        exports.entries.push_back(
            {name, ordinal, std::move(handler), stdcall_bytes});
    };
    add("D3D10CompileEffectFromMemory", 1, 36,
        fail_loudly(dll, "D3D10CompileEffectFromMemory",
                    "the Effects compiler is not provided", {7, 8}));
    add("D3D10CompileShader", 2, 40,
        fail_loudly(dll, "D3D10CompileShader",
                    "the HLSL compiler is not provided", {8, 9}));
    append_rows(exports, kCreateBlobExports, manager);
    if (d3d10_1) {
        append_rows(exports, kCreateDevice1Exports, manager);
    } else {
        append_rows(exports, kCreateDeviceExports, manager);
    }
    add("D3D10CreateEffectFromMemory", 6, 24,
        fail_loudly(dll, "D3D10CreateEffectFromMemory",
                    "the Effects framework is not provided", {5}));
    add("D3D10CreateEffectPoolFromMemory", 7, 20,
        fail_loudly(dll, "D3D10CreateEffectPoolFromMemory",
                    "the Effects framework is not provided", {4}));
    append_rows(exports, kCreateStateBlockExports, manager);
    add("D3D10DisassembleEffect", 9, 12,
        fail_loudly(dll, "D3D10DisassembleEffect",
                    "the Effects framework is not provided", {2}));
    add("D3D10DisassembleShader", 10, 20,
        fail_loudly(dll, "D3D10DisassembleShader",
                    "the shader disassembler is not provided", {4}));
    append_rows(exports, kShaderInfoExports, manager);
    add("D3D10GetShaderDebugInfo", 16, 12,
        fail_loudly(dll, "D3D10GetShaderDebugInfo",
                    "shader debug information is not provided", {2}));
    append_rows(exports, kVersionExports, manager);
    add("D3D10PreprocessShader", 19, 28,
        fail_loudly(dll, "D3D10PreprocessShader",
                    "the HLSL preprocessor is not provided", {5, 6}));
    add("D3D10ReflectShader", 20, 12,
        fail_loudly(dll, "D3D10ReflectShader",
                    "shader reflection is not provided", {2}));
    append_rows(exports, kStateBlockMaskExports, manager);
    // One device lock for every entry, as d3d11.dll's: the device entry
    // points touch D3D11Manager.
    wrap_each(exports, &d3d10_device_locked, &manager, &wrap_every_entry);
    return exports;
}

/// d3d10core's fixed-value entry points: answer @p Value.
template <u32 Value>
void d3d10core_returns(Marshaler& m) {
    m.set_return(Value);
}

void d3d10core_D3D10CoreGetVersion(Marshaler& m) {
    m.set_return_i64(d3d10::RUNTIME_VERSION);
}

// D3DKMTGetDeviceState(D3DKMT_GETDEVICESTATE*): StateType (+4) 1
// (EXECUTION) writes D3DKMT_DEVICEEXECUTION_ACTIVE at +8; 2 (PRESENT)
// zeroes the 40-byte present state at +8; anything else
// STATUS_UNSUCCESSFUL.
void d3d10core_D3DKMTGetDeviceState(Marshaler& m) {
    const GuestAddr state = m.arg_ptr(0);
    const auto type = m.read_u32(state + 4);
    if (state == 0 || type.is_err()) {
        m.set_return(kStatusInvalidParameter);
        return;
    }
    if (type.value() == 1) {
        (void)m.write_u32(state + 8, 1);
        m.set_return(kStatusSuccess);
    } else if (type.value() == 2) {
        const std::array<u8, 40> zero{};
        (void)m.memory().write_bytes(state + 8, zero.data(), zero.size());
        m.set_return(kStatusSuccess);
    } else {
        m.set_return(kStatusUnsuccessful);
    }
}

/// The access violation the core DLLs take on an unusable pointer
/// (d3dkmt_core_query_probe "null" rows); without a CPU to raise it in,
/// STATUS_INVALID_PARAMETER.
void d3d10core_fault(Marshaler& m, bool write, GuestAddr address) {
    if (!m.raise_access_violation(write, address)) {
        m.set_return(kStatusInvalidParameter);
    }
}

// D3DKMTOpenAdapterFromHdc(D3DKMT_OPENADAPTERFROMHDC*): hAdapter = 0xF0F
// and the next AllocateLocallyUniqueId LUID, STATUS_SUCCESS, whatever the
// HDC; hDc and VidPnSourceId are left as they were (d3dkmt_pair_probe,
// d3dkmt_core_query_probe). The fields follow the HDC, so they sit 4 bytes
// later on x64.
void d3d10core_D3DKMTOpenAdapterFromHdc(Marshaler& m) {
    const GuestAddr adapter = m.arg_ptr(0) + (m.cpu_is_64bit() ? 8u : 4u);
    if (m.write_u32(adapter, 0xF0Fu).is_err()) {
        d3d10core_fault(m, true, adapter);
        return;
    }
    const u64 luid = allocate_locally_unique_id();
    (void)m.write_u32(adapter + 4, static_cast<u32>(luid));
    (void)m.write_u32(adapter + 8, static_cast<u32>(luid >> 32));
    m.set_return(kStatusSuccess);
}

// D3DKMTQueryAdapterInfo(D3DKMT_QUERYADAPTERINFO*), measured
// (d3dkmt_core_query_probe): hAdapter is not looked at. Type 1
// (KMTQAITYPE_UMDRIVERNAME) with Version 1 (KMTUMDVERSION_DX10) writes the
// module's own GetModuleFileNameW path and its terminator at +4, whatever
// PrivateDriverDataSize says; another Version is STATUS_NOT_IMPLEMENTED.
// Type 11 writes a 0 DWORD, again ignoring the size. Every other type
// succeeds without writing.
void d3d10core_query_adapter_info(Marshaler& m, const char* dll) {
    const GuestAddr query = m.arg_ptr(0);
    const auto type = m.read_u32(query + 4);
    if (type.is_err()) {
        d3d10core_fault(m, false, query + 4);
        return;
    }
    if (type.value() != 1 && type.value() != 11) {
        m.set_return(kStatusSuccess);
        return;
    }
    const auto data = m.read_ptr(query + 8);
    if (data.is_err()) {
        d3d10core_fault(m, false, query + 8);
        return;
    }
    const GuestAddr out = static_cast<GuestAddr>(data.value());
    if (type.value() == 11) {
        if (m.write_u32(out, 0).is_err()) {
            d3d10core_fault(m, true, out);
            return;
        }
        m.set_return(kStatusSuccess);
        return;
    }
    const auto version = m.read_u32(out);
    if (version.is_err()) {
        d3d10core_fault(m, false, out);
        return;
    }
    if (version.value() != 1) {
        m.set_return(kStatusNotImplemented);
        return;
    }
    const std::string path =
        std::string("C:\\Windows\\System32\\") + dll + ".dll";
    std::u16string wide(path.begin(), path.end());
    wide.push_back(u'\0');
    if (m.memory().write_bytes(out + 4,
                               reinterpret_cast<const u8*>(wide.data()),
                               wide.size() * sizeof(char16_t)).is_err()) {
        d3d10core_fault(m, true, out + 4);
        return;
    }
    m.set_return(kStatusSuccess);
}

constexpr ExportRow<void> kCoreCreateDevice1Exports[] = {
    row<void, d3d10core_returns<kENotImpl>>("D3D10CoreCreateDevice1", 14, 28),
};

constexpr ExportRow<void> kCoreCreateDeviceExports[] = {
    row<void, d3d10core_returns<kENotImpl>>("D3D10CoreCreateDevice", 14, 20),
};

constexpr ExportRow<void> kCoreExports[] = {
    row<void, d3d10core_returns<kENotImpl>>("D3D10CoreGetSupportedVersions",
                                             15, 12),
    row<void, d3d10core_D3D10CoreGetVersion>("D3D10CoreGetVersion", 16, 0),
    row<void, d3d10core_returns<kENotImpl>>("D3D10CoreRegisterLayers", 17, 0),
    // The shared stub: "xor eax,eax; ret 4".
    row<void, d3d10core_returns<kStatusSuccess>>("D3DKMTCloseAdapter", 1, 4),
    row<void, d3d10core_returns<kStatusSuccess>>("D3DKMTCreateAllocation", 18,
                                                  4),
    row<void, d3d10core_returns<kStatusSuccess>>("D3DKMTCreateContext", 19, 4),
    row<void, d3d10core_returns<kStatusSuccess>>("D3DKMTCreateDevice", 20, 4),
    row<void, d3d10core_returns<kStatusSuccess>>(
        "D3DKMTCreateSynchronizationObject", 21, 4),
    row<void, d3d10core_returns<kStatusSuccess>>("D3DKMTDestroyAllocation", 2,
                                                  4),
    row<void, d3d10core_returns<kStatusSuccess>>("D3DKMTDestroyContext", 3, 4),
    row<void, d3d10core_returns<kStatusSuccess>>("D3DKMTDestroyDevice", 4, 4),
    row<void, d3d10core_returns<kStatusSuccess>>(
        "D3DKMTDestroySynchronizationObject", 5, 4),
    row<void, d3d10core_returns<kStatusSuccess>>("D3DKMTEscape", 22, 4),
    row<void, d3d10core_returns<kStatusSuccess>>(
        "D3DKMTGetContextSchedulingPriority", 23, 4),
    row<void, d3d10core_returns<kStatusSuccess>>("D3DKMTGetDisplayModeList",
                                                  25, 4),
    row<void, d3d10core_returns<kStatusSuccess>>(
        "D3DKMTGetMultisampleMethodList", 26, 4),
    row<void, d3d10core_returns<kStatusSuccess>>("D3DKMTGetRuntimeData", 27,
                                                  4),
    row<void, d3d10core_returns<kStatusSuccess>>(
        "D3DKMTGetSharedPrimaryHandle", 28, 4),
    row<void, d3d10core_returns<kStatusSuccess>>("D3DKMTLock", 29, 4),
    row<void, d3d10core_returns<kStatusSuccess>>("D3DKMTPresent", 6, 4),
    row<void, d3d10core_returns<kStatusSuccess>>(
        "D3DKMTQueryAllocationResidency", 32, 4),
    row<void, d3d10core_returns<kStatusSuccess>>("D3DKMTRender", 34, 4),
    row<void, d3d10core_returns<kStatusSuccess>>(
        "D3DKMTSetAllocationPriority", 35, 4),
    row<void, d3d10core_returns<kStatusSuccess>>(
        "D3DKMTSetContextSchedulingPriority", 36, 4),
    row<void, d3d10core_returns<kStatusSuccess>>("D3DKMTSetDisplayMode", 37,
                                                  4),
    row<void, d3d10core_returns<kStatusSuccess>>(
        "D3DKMTSetDisplayPrivateDriverFormat", 8, 4),
    row<void, d3d10core_returns<kStatusSuccess>>("D3DKMTSetGammaRamp", 38, 4),
    row<void, d3d10core_returns<kStatusSuccess>>("D3DKMTSetVidPnSourceOwner",
                                                  39, 4),
    row<void, d3d10core_returns<kStatusSuccess>>(
        "D3DKMTSignalSynchronizationObject", 9, 4),
    row<void, d3d10core_returns<kStatusSuccess>>("D3DKMTUnlock", 10, 4),
    row<void, d3d10core_returns<kStatusSuccess>>(
        "D3DKMTWaitForSynchronizationObject", 11, 4),
    row<void, d3d10core_returns<kStatusSuccess>>(
        "D3DKMTWaitForVerticalBlankEvent", 40, 4),
    row<void, d3d10core_D3DKMTGetDeviceState>("D3DKMTGetDeviceState", 24, 4),
    row<void, d3d10core_D3DKMTOpenAdapterFromHdc>("D3DKMTOpenAdapterFromHdc",
                                                  30, 4),
    row<void, d3d10core_returns<kStatusInvalidParameter>>("D3DKMTOpenResource",
                                                          31, 4),
    row<void, d3d10core_returns<kStatusInvalidParameter>>(
        "D3DKMTQueryResourceInfo", 33, 4),
};

// OpenAdapter10 / OpenAdapter10_2 forward to d3d11.dll's exports of the
// same names, which this runtime's d3d11.dll does not provide; the thunk
// then answers E_NOTIMPL itself.
constexpr ExportRow<void> kCoreOpenAdapterExports[] = {
    row<void, d3d10core_returns<kENotImpl>>("OpenAdapter10", 12, 4),
    row<void, d3d10core_returns<kENotImpl>>("OpenAdapter10_2", 13, 4),
};

} // namespace

bool d3d10_enabled() {
    static const bool enabled = switches::d3d10::d3d10.enabled();
    return enabled;
}

} // namespace vitreo::winapi::d3d10

namespace vitreo::winapi {

DllExports d3d11::create_d3d10_thunks(D3D11Manager& manager) {
    return common_exports(manager, "d3d10", false);
}

DllExports d3d11::create_d3d10_1_thunks(D3D11Manager& manager) {
    return common_exports(manager, "d3d10_1", true);
}

DllExports d3d11::create_d3d10core_thunks(bool d3d10_1) {
    // d3d10core.dll / d3d10_1core.dll on Windows 8+ are thunks: D3D10Core*
    // answer E_NOTIMPL, D3D10CoreGetVersion the runtime version, and the
    // D3DKMT* exports are the stubs below (x86 disassembly on Windows; the
    // x64 build answers the same values, d3d10_contract_probe notes).
    DllExports exports;
    const char* dll = d3d10_1 ? "d3d10_1core" : "d3d10core";
    const auto add = [&](const char* name, u16 ordinal, u16 stdcall_bytes,
                         ApiHandler handler) {
        exports.entries.push_back(
            {name, ordinal, std::move(handler), stdcall_bytes});
    };
    if (d3d10_1) {
        append_rows(exports, kCoreCreateDevice1Exports);
    } else {
        append_rows(exports, kCoreCreateDeviceExports);
    }
    append_rows(exports, kCoreExports);
    // A lambda: it keeps the module name it captured.
    add("D3DKMTQueryAdapterInfo", 7, 4, [dll](Marshaler& m) {
        d3d10core_query_adapter_info(m, dll);
    });
    append_rows(exports, kCoreOpenAdapterExports);
    return exports;
}

} // namespace vitreo::winapi
