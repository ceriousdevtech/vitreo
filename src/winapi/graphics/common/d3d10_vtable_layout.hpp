// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file d3d10_vtable_layout.hpp
/// @brief Slot counts shared by the Direct3D 10 facets and their object owner.

#include <vitreo/types.hpp>

namespace vitreo::winapi::inline graphics {

/// ID3D10Device1: ID3D10Device is its first 98 slots, and one table serves both.
constexpr usize kD3d10DeviceMethodCount = 101;
/// ID3D10Buffer.
constexpr usize kD3d10BufferMethodCount = 13;
/// ID3D10Texture1D / 2D / 3D: the same slots and the same stdcall cleanup (the
/// audit checks all three), so one table serves every dimension.
constexpr usize kD3d10TextureMethodCount = 13;
/// ID3D10ShaderResourceView1 (the newest interface the view answers).
constexpr usize kD3d10ShaderResourceViewMethodCount = 10;
/// ID3D10RenderTargetView.
constexpr usize kD3d10RenderTargetViewMethodCount = 9;
/// ID3D10DepthStencilView.
constexpr usize kD3d10DepthStencilViewMethodCount = 9;
/// ID3D10BlendState1 (every D3D10 blend state answers it, measured).
constexpr usize kD3d10BlendStateMethodCount = 9;
/// ID3D10DepthStencilState.
constexpr usize kD3d10DepthStencilStateMethodCount = 8;
/// ID3D10RasterizerState.
constexpr usize kD3d10RasterizerStateMethodCount = 8;
/// ID3D10SamplerState.
constexpr usize kD3d10SamplerStateMethodCount = 8;
/// ID3D10InputLayout / VertexShader / GeometryShader / PixelShader: no methods
/// beyond ID3D10DeviceChild, so one table serves all four.
constexpr usize kD3d10DeviceChildMethodCount = 7;
/// ID3D10Query / ID3D10Predicate.
constexpr usize kD3d10QueryMethodCount = 12;
/// ID3D10Blob (= ID3DBlob).
constexpr usize kD3d10BlobMethodCount = 5;
/// ID3D10StateBlock.
constexpr usize kD3d10StateBlockMethodCount = 7;

} // namespace vitreo::winapi::graphics
