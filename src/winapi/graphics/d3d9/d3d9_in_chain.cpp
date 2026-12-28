// SPDX-License-Identifier: LGPL-2.1-only
/// @file d3d9_in_chain.cpp
/// @brief D3D9 COM method in-chain classes, and the brief form of the state
///        methods (see d3d9_in_chain.hpp).
///
/// Sources: Microsoft Learn, the IDirect3DDevice9, IDirect3DResource9 and
/// IDirect3DStateBlock9 reference pages, and the COM IUnknown contract.
///
/// The invariant a class rests on (winapi::InChainClass): A returns to its
/// caller and runs no guest code; AGuestComRef may also run guest code, but
/// only through run_guest_callback. In D3D9 that is the Release (and AddRef)
/// of an interface the program stored on a resource with
/// SetPrivateData(D3DSPD_IUNKNOWN): Direct3D calls AddRef when it is stored
/// and Release when the private data is destroyed, and the device destroys a
/// resource when it gives up the last reference a binding held. Neither class
/// promises not to block.

#include "winapi/graphics/d3d9/d3d9_in_chain.hpp"

#include "winapi/core/marshaler.hpp"
#include "winapi/graphics/d3d9/d3d9_state.hpp"

#include <mutex>
#include <string_view>

namespace vitreo::winapi::inline d3d9 {

namespace {

using std::string_view_literals::operator""sv;

constexpr usize kAddRef = 1;
constexpr usize kRelease = 2;

struct Rule {
    std::string_view method;
    InChainClass cls{InChainClass::A};
    enum class Form : u8 { Full, Brief, Leaf } form{Form::Full};
};

constexpr Rule::Form B = Rule::Form::Brief;
constexpr Rule::Form L = Rule::Form::Leaf;

constexpr InChainClass A = InChainClass::A;
constexpr InChainClass R = InChainClass::AGuestComRef;

/// IDirect3DDevice9. Not named, so None: Release (a final one tears the
/// window's presentation down), CreateDevice's relatives, Reset, Present, the
/// cursor and dialog-box methods.
constexpr Rule kDeviceRules[] = {
    {"QueryInterface"sv}, {"AddRef"sv, A, L},
    {"TestCooperativeLevel"sv}, {"GetAvailableTextureMem"sv},
    {"EvictManagedResources"sv}, {"GetDirect3D"sv}, {"GetDeviceCaps"sv},
    {"GetDisplayMode"sv}, {"GetCreationParameters"sv}, {"GetSwapChain"sv},
    {"GetNumberOfSwapChains"sv}, {"GetBackBuffer"sv}, {"GetRasterStatus"sv},
    {"SetGammaRamp"sv}, {"GetGammaRamp"sv},
    // Resources: created, copied and cleared; they may wait for the GPU.
    {"CreateTexture"sv}, {"CreateVolumeTexture"sv}, {"CreateCubeTexture"sv},
    {"CreateVertexBuffer"sv}, {"CreateIndexBuffer"sv}, {"CreateRenderTarget"sv},
    {"CreateDepthStencilSurface"sv}, {"UpdateSurface"sv}, {"UpdateTexture"sv},
    {"GetRenderTargetData"sv}, {"GetFrontBufferData"sv}, {"StretchRect"sv},
    {"ColorFill"sv}, {"CreateOffscreenPlainSurface"sv},
    {"SetRenderTarget"sv, R}, {"GetRenderTarget"sv},
    {"SetDepthStencilSurface"sv, R}, {"GetDepthStencilSurface"sv},
    {"BeginScene"sv}, {"EndScene"sv}, {"Clear"sv},
    // State held by value.
    {"SetTransform"sv, A, B}, {"GetTransform"sv},
    {"MultiplyTransform"sv, A, B}, {"SetViewport"sv, A, B},
    {"GetViewport"sv}, {"SetMaterial"sv, A, B}, {"GetMaterial"sv},
    {"SetLight"sv, A, B}, {"GetLight"sv}, {"LightEnable"sv, A, B},
    {"GetLightEnable"sv}, {"SetClipPlane"sv, A, B}, {"GetClipPlane"sv},
    {"SetRenderState"sv, A, L}, {"GetRenderState"sv},
    {"CreateStateBlock"sv}, {"BeginStateBlock"sv}, {"EndStateBlock"sv, R},
    {"SetClipStatus"sv, A, B}, {"GetClipStatus"sv},
    {"GetTexture"sv}, {"SetTexture"sv, R, L},
    {"GetTextureStageState"sv}, {"SetTextureStageState"sv, A, L},
    {"GetSamplerState"sv}, {"SetSamplerState"sv, A, L},
    {"ValidateDevice"sv}, {"SetPaletteEntries"sv}, {"GetPaletteEntries"sv},
    {"SetCurrentTexturePalette"sv}, {"GetCurrentTexturePalette"sv},
    {"SetScissorRect"sv, A, L}, {"GetScissorRect"sv},
    {"SetSoftwareVertexProcessing"sv, A, L},
    {"GetSoftwareVertexProcessing"sv, A, L},
    {"SetNPatchMode"sv, A, B}, {"GetNPatchMode"sv, A, B},
    {"DrawPrimitive"sv}, {"DrawIndexedPrimitive"sv},
    // A Draw*UP call leaves stream 0 (and the indices) unset (Learn,
    // IDirect3DDevice9::DrawPrimitiveUP): bindings are given up.
    {"DrawPrimitiveUP"sv, R}, {"DrawIndexedPrimitiveUP"sv, R},
    {"ProcessVertices"sv},
    {"CreateVertexDeclaration"sv}, {"SetVertexDeclaration"sv, R, L},
    {"GetVertexDeclaration"sv}, {"SetFVF"sv, R, L}, {"GetFVF"sv},
    {"CreateVertexShader"sv}, {"SetVertexShader"sv, R, L},
    {"GetVertexShader"sv},
    {"SetVertexShaderConstantF"sv, A, L}, {"GetVertexShaderConstantF"sv},
    {"SetVertexShaderConstantI"sv, A, L}, {"GetVertexShaderConstantI"sv},
    {"SetVertexShaderConstantB"sv, A, L}, {"GetVertexShaderConstantB"sv},
    {"SetStreamSource"sv, R, L}, {"GetStreamSource"sv},
    {"SetStreamSourceFreq"sv, A, L}, {"GetStreamSourceFreq"sv},
    {"SetIndices"sv, R, L}, {"GetIndices"sv},
    {"CreatePixelShader"sv}, {"SetPixelShader"sv, R, L},
    {"GetPixelShader"sv},
    {"SetPixelShaderConstantF"sv, A, L}, {"GetPixelShaderConstantF"sv},
    {"SetPixelShaderConstantI"sv, A, L}, {"GetPixelShaderConstantI"sv},
    {"SetPixelShaderConstantB"sv, A, L}, {"GetPixelShaderConstantB"sv},
    {"DrawRectPatch"sv}, {"DrawTriPatch"sv}, {"DeletePatch"sv},
    {"CreateQuery"sv},
};

/// Every object a device creates: resources, shaders, declarations, state
/// blocks and queries. Locking a resource may wait for the GPU.
constexpr Rule kChildRules[] = {
    {"QueryInterface"sv}, {"AddRef"sv, A, L}, {"Release"sv, R, L},
    {"GetDevice"sv},
    // The program's own interface can be stored, returned and replaced.
    {"SetPrivateData"sv, R}, {"GetPrivateData"sv, R}, {"FreePrivateData"sv, R},
    {"SetPriority"sv}, {"GetPriority"sv}, {"PreLoad"sv},
    {"GetType"sv},
    {"GetContainer"sv}, {"GetDesc"sv}, {"LockRect"sv}, {"UnlockRect"sv},
    {"SetLOD"sv}, {"GetLOD"sv}, {"GetLevelCount"sv},
    {"SetAutoGenFilterType"sv}, {"GetAutoGenFilterType"sv},
    {"GenerateMipSubLevels"sv}, {"GetLevelDesc"sv}, {"GetSurfaceLevel"sv},
    {"AddDirtyRect"sv}, {"GetCubeMapSurface"sv}, {"GetVolumeLevel"sv},
    {"LockBox"sv}, {"UnlockBox"sv}, {"AddDirtyBox"sv},
    {"Lock"sv}, {"Unlock"sv}, {"GetFunction"sv}, {"GetDeclaration"sv},
    // A state block holds references on what it captured, and applying it
    // replaces the device's bindings.
    {"Capture"sv, R}, {"Apply"sv, R},
    {"GetDataSize"sv}, {"Issue"sv}, {"GetData"sv},
};

template <usize N>
[[nodiscard]] constexpr const Rule* find_rule(const Rule (&rules)[N],
                                              std::string_view method) noexcept {
    for (const Rule& rule : rules) {
        if (rule.method == method) return &rule;
    }
    return nullptr;
}

[[nodiscard]] const Rule* rule_of(D3D9InterfaceId iface, usize slot) noexcept {
    usize count = 0;
    const D3D9MethodDesc* const methods = d3d9_interface_methods(iface, count);
    if (methods == nullptr || slot >= count) return nullptr;
    switch (iface) {
    case D3D9InterfaceId::Direct3D9:
    case D3D9InterfaceId::SwapChain:
    case D3D9InterfaceId::Count:
        return nullptr;
    case D3D9InterfaceId::Device:
        return find_rule(kDeviceRules, methods[slot].name);
    default:
        return find_rule(kChildRules, methods[slot].name);
    }
}

}  // namespace

InChainClass d3d9_method_in_chain_class(D3D9InterfaceId iface,
                                        usize slot) noexcept {
    const Rule* const rule = rule_of(iface, slot);
    return rule != nullptr ? rule->cls : InChainClass::None;
}

bool d3d9_method_is_brief(D3D9InterfaceId iface, usize slot) noexcept {
    const Rule* const rule = rule_of(iface, slot);
    return rule != nullptr && rule->form != Rule::Form::Full;
}

bool d3d9_method_is_leaf(D3D9InterfaceId iface, usize slot) noexcept {
    const Rule* const rule = rule_of(iface, slot);
    return rule != nullptr && rule->form == L;
}

/// The object a binding method would give up its reference to, or 0.
u32 D3D9Manager::binding_replaced_by(const Marshaler& m, usize slot,
                                     const DeviceState& state) const {
    switch (slot) {
    case 65: {  // SetTexture
        const u32 stage = m.arg32(1);
        if (stage < D3D9_MAX_SAMPLERS) return state.textures[stage];
        const u32 vertex_stage = stage - D3D9_VERTEX_TEXTURE_SAMPLER_FIRST;
        return vertex_stage < D3D9_VERTEX_TEXTURE_SAMPLER_COUNT
                   ? state.vertex_textures[vertex_stage]
                   : 0u;
    }
    case 87:  // SetVertexDeclaration
    case 89:  // SetFVF
        return state.vertex_declaration;
    case 92:  // SetVertexShader
        return state.vertex_shader;
    case 100: {  // SetStreamSource
        const u32 stream = m.arg32(1);
        return stream < D3D9_MAX_STREAMS ? state.streams[stream].buffer : 0u;
    }
    case 104:  // SetIndices
        return state.indices;
    case 107:  // SetPixelShader
        return state.pixel_shader;
    default:
        return 0;
    }
}

bool D3D9Manager::brief_method(Marshaler& m, D3D9InterfaceId iface,
                               usize slot) {
    // Whoever holds the lock may hold it for long (a resource's upload, a wait
    // for the GPU): then the full entry waits for it, with the call published.
    const std::unique_lock<RecursiveLock> lock(m_mutex,
                                                      std::try_to_lock);
    if (!lock.owns_lock()) return false;
    const u32 self = static_cast<u32>(m.arg_ptr(0));
    ComObject* const entry = find(self, iface);
    if (entry == nullptr) return false;
    if (slot == kAddRef) {
        m.set_return(++entry->ref_count);
        return true;
    }
    if (iface != D3D9InterfaceId::Device) {
        if (slot == kRelease) {
            // The last reference destroys the object, which can take long and
            // run the program's own Release (private data).
            if (entry->ref_count < 2) return false;
            m.set_return(--entry->ref_count);
            return true;
        }
        return false;
    }
    if (!entry->device_state) return false;
    DeviceState& state = *entry->device_state;
    // The binding a recorded call replaces is the block's.
    if (state.recording) return false;
    if (const u32 replaced = binding_replaced_by(m, slot, state);
        replaced != 0) {
        const ComObject* const object = find_any(replaced);
        if (object != nullptr && object->ref_count < 2) return false;
    }
    if (slot == 65) {  // SetTexture: a paletted texture is expanded when bound
        const ComObject* const next = find_any(m.arg32(2));
        if (next != nullptr && next->texture &&
            d3d9_is_palettized_format(next->texture->format)) {
            return false;
        }
    }
    device_method(m, slot, self, state);
    if (static_cast<u32>(m.return_value()) == D3DERR_INVALIDCALL) [[unlikely]] {
        log_invalid_call(m, iface, slot);
    }
    return true;
}

}  // namespace vitreo::winapi::d3d9
