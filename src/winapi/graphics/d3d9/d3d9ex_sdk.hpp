// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file d3d9ex_sdk.hpp
/// @brief D3D9Ex constants, IIDs and structure layouts, GENERATED from
///        the Windows SDK 10.0.26100 shared\d3d9.h / d3d9types.h by
///        tools/oracle_probe/d3d9ex_sdk_generate.py. Do not edit by hand.

#include <vitreo/common.hpp>
#include <array>

namespace vitreo::winapi::inline d3d9::sdk {

inline constexpr u32 D3DERR_WASSTILLDRAWING = 0x8876021Cu;
inline constexpr u32 D3DERR_DEVICEREMOVED = 0x88760870u;
inline constexpr u32 D3DERR_DEVICEHUNG = 0x88760874u;
inline constexpr u32 D3DERR_UNSUPPORTEDOVERLAY = 0x8876087Bu;
inline constexpr u32 D3DERR_UNSUPPORTEDOVERLAYFORMAT = 0x8876087Cu;
inline constexpr u32 D3DERR_CANNOTPROTECTCONTENT = 0x8876087Du;
inline constexpr u32 D3DERR_UNSUPPORTEDCRYPTO = 0x8876087Eu;
inline constexpr u32 D3DERR_PRESENT_STATISTICS_DISJOINT = 0x88760884u;
inline constexpr u32 S_NOT_RESIDENT = 0x08760875u;
inline constexpr u32 S_RESIDENT_IN_SHARED_MEMORY = 0x08760876u;
inline constexpr u32 S_PRESENT_MODE_CHANGED = 0x08760877u;
inline constexpr u32 S_PRESENT_OCCLUDED = 0x08760878u;
inline constexpr u32 D3DERR_DRIVERINTERNALERROR = 0x88760827u;
inline constexpr u32 D3DCREATE_DISABLE_PSGP_THREADING = 0x00002000u;
inline constexpr u32 D3DCREATE_ENABLE_PRESENTSTATS = 0x00004000u;
inline constexpr u32 D3DCREATE_DISABLE_PRINTSCREEN = 0x00008000u;
inline constexpr u32 D3DCREATE_SCREENSAVER = 0x10000000u;
inline constexpr u32 D3DCREATE_ADAPTERGROUP_DEVICE = 0x00000200u;
inline constexpr u32 D3DCREATE_PUREDEVICE = 0x00000010u;
inline constexpr u32 D3DENUM_NO_DRIVERVERSION = 0x00000004u;
inline constexpr u32 D3DPRESENT_BACK_BUFFERS_MAX = 0x00000003u;
inline constexpr u32 D3DPRESENT_BACK_BUFFERS_MAX_EX = 0x0000001Eu;
inline constexpr u32 D3DPRESENT_DONOTWAIT = 0x00000001u;
inline constexpr u32 D3DPRESENT_LINEAR_CONTENT = 0x00000002u;
inline constexpr u32 D3DPRESENT_DONOTFLIP = 0x00000004u;
inline constexpr u32 D3DPRESENT_FLIPRESTART = 0x00000008u;
inline constexpr u32 D3DPRESENT_VIDEO_RESTRICT_TO_MONITOR = 0x00000010u;
inline constexpr u32 D3DPRESENT_UPDATEOVERLAYONLY = 0x00000020u;
inline constexpr u32 D3DPRESENT_HIDEOVERLAY = 0x00000040u;
inline constexpr u32 D3DPRESENT_UPDATECOLORKEY = 0x00000080u;
inline constexpr u32 D3DPRESENT_FORCEIMMEDIATE = 0x00000100u;
inline constexpr u32 D3DSWAPEFFECT_DISCARD = 0x00000001u;
inline constexpr u32 D3DSWAPEFFECT_FLIP = 0x00000002u;
inline constexpr u32 D3DSWAPEFFECT_COPY = 0x00000003u;
inline constexpr u32 D3DSWAPEFFECT_OVERLAY = 0x00000004u;
inline constexpr u32 D3DSWAPEFFECT_FLIPEX = 0x00000005u;
inline constexpr u32 D3DPRESENTFLAG_LOCKABLE_BACKBUFFER = 0x00000001u;
inline constexpr u32 D3DPRESENTFLAG_DISCARD_DEPTHSTENCIL = 0x00000002u;
inline constexpr u32 D3DPRESENTFLAG_DEVICECLIP = 0x00000004u;
inline constexpr u32 D3DPRESENTFLAG_VIDEO = 0x00000010u;
inline constexpr u32 D3DPRESENTFLAG_NOAUTOROTATE = 0x00000020u;
inline constexpr u32 D3DPRESENTFLAG_UNPRUNEDMODE = 0x00000040u;
inline constexpr u32 D3DPRESENTFLAG_OVERLAY_LIMITEDRGB = 0x00000080u;
inline constexpr u32 D3DPRESENTFLAG_OVERLAY_YCbCr_BT709 = 0x00000100u;
inline constexpr u32 D3DPRESENTFLAG_OVERLAY_YCbCr_xvYCC = 0x00000200u;
inline constexpr u32 D3DPRESENTFLAG_RESTRICTED_CONTENT = 0x00000400u;
inline constexpr u32 D3DPRESENTFLAG_RESTRICT_SHARED_RESOURCE_DRIVER = 0x00000800u;
inline constexpr u32 D3DUSAGE_NONSECURE = 0x00800000u;
inline constexpr u32 D3DUSAGE_TEXTAPI = 0x10000000u;
inline constexpr u32 D3DUSAGE_RESTRICTED_CONTENT = 0x00000800u;
inline constexpr u32 D3DUSAGE_RESTRICT_SHARED_RESOURCE = 0x00002000u;
inline constexpr u32 D3DUSAGE_RESTRICT_SHARED_RESOURCE_DRIVER = 0x00001000u;
inline constexpr u32 D3DFMT_A1 = 0x00000076u;
inline constexpr u32 D3DFMT_D32_LOCKABLE = 0x00000054u;
inline constexpr u32 D3DFMT_S8_LOCKABLE = 0x00000055u;
inline constexpr u32 D3DFMT_A2B10G10R10_XR_BIAS = 0x00000077u;
inline constexpr u32 D3DFMT_BINARYBUFFER = 0x000000C7u;
inline constexpr u32 D3DTEXF_CONVOLUTIONMONO = 0x00000008u;
inline constexpr u32 D3DCOMPOSERECTS_COPY = 0x00000001u;
inline constexpr u32 D3DCOMPOSERECTS_OR = 0x00000002u;
inline constexpr u32 D3DCOMPOSERECTS_AND = 0x00000003u;
inline constexpr u32 D3DCOMPOSERECTS_NEG = 0x00000004u;
inline constexpr u32 D3DCOMPOSERECTS_MAXNUMRECTS = 0x0000FFFFu;
inline constexpr u32 D3DCONVOLUTIONMONO_MAXWIDTH = 0x00000007u;
inline constexpr u32 D3DCONVOLUTIONMONO_MAXHEIGHT = 0x00000007u;
inline constexpr u32 D3DFMT_A1_SURFACE_MAXWIDTH = 0x00002000u;
inline constexpr u32 D3DFMT_A1_SURFACE_MAXHEIGHT = 0x00000800u;
inline constexpr u32 D3DSCANLINEORDERING_UNKNOWN = 0x00000000u;
inline constexpr u32 D3DSCANLINEORDERING_PROGRESSIVE = 0x00000001u;
inline constexpr u32 D3DSCANLINEORDERING_INTERLACED = 0x00000002u;
inline constexpr u32 D3DDISPLAYROTATION_IDENTITY = 0x00000001u;
inline constexpr u32 D3DDISPLAYROTATION_90 = 0x00000002u;
inline constexpr u32 D3DDISPLAYROTATION_180 = 0x00000003u;
inline constexpr u32 D3DDISPLAYROTATION_270 = 0x00000004u;
inline constexpr u32 D3DQUERYTYPE_MEMORYPRESSURE = 0x00000013u;

inline constexpr usize D3DDISPLAYMODEEX_SIZE_X86 = 24;
inline constexpr usize D3DDISPLAYMODEEX_Size_X86 = 0;
inline constexpr usize D3DDISPLAYMODEEX_Width_X86 = 4;
inline constexpr usize D3DDISPLAYMODEEX_Height_X86 = 8;
inline constexpr usize D3DDISPLAYMODEEX_RefreshRate_X86 = 12;
inline constexpr usize D3DDISPLAYMODEEX_Format_X86 = 16;
inline constexpr usize D3DDISPLAYMODEEX_ScanLineOrdering_X86 = 20;
inline constexpr usize D3DDISPLAYMODEEX_SIZE_X64 = 24;
inline constexpr usize D3DDISPLAYMODEEX_Size_X64 = 0;
inline constexpr usize D3DDISPLAYMODEEX_Width_X64 = 4;
inline constexpr usize D3DDISPLAYMODEEX_Height_X64 = 8;
inline constexpr usize D3DDISPLAYMODEEX_RefreshRate_X64 = 12;
inline constexpr usize D3DDISPLAYMODEEX_Format_X64 = 16;
inline constexpr usize D3DDISPLAYMODEEX_ScanLineOrdering_X64 = 20;
inline constexpr usize D3DDISPLAYMODEFILTER_SIZE_X86 = 12;
inline constexpr usize D3DDISPLAYMODEFILTER_Size_X86 = 0;
inline constexpr usize D3DDISPLAYMODEFILTER_Format_X86 = 4;
inline constexpr usize D3DDISPLAYMODEFILTER_ScanLineOrdering_X86 = 8;
inline constexpr usize D3DDISPLAYMODEFILTER_SIZE_X64 = 12;
inline constexpr usize D3DDISPLAYMODEFILTER_Size_X64 = 0;
inline constexpr usize D3DDISPLAYMODEFILTER_Format_X64 = 4;
inline constexpr usize D3DDISPLAYMODEFILTER_ScanLineOrdering_X64 = 8;
inline constexpr usize D3DPRESENTSTATS_SIZE_X86 = 28;
inline constexpr usize D3DPRESENTSTATS_PresentCount_X86 = 0;
inline constexpr usize D3DPRESENTSTATS_PresentRefreshCount_X86 = 4;
inline constexpr usize D3DPRESENTSTATS_SyncRefreshCount_X86 = 8;
inline constexpr usize D3DPRESENTSTATS_SyncQPCTime_X86 = 12;
inline constexpr usize D3DPRESENTSTATS_SyncGPUTime_X86 = 20;
inline constexpr usize D3DPRESENTSTATS_SIZE_X64 = 32;
inline constexpr usize D3DPRESENTSTATS_PresentCount_X64 = 0;
inline constexpr usize D3DPRESENTSTATS_PresentRefreshCount_X64 = 4;
inline constexpr usize D3DPRESENTSTATS_SyncRefreshCount_X64 = 8;
inline constexpr usize D3DPRESENTSTATS_SyncQPCTime_X64 = 16;
inline constexpr usize D3DPRESENTSTATS_SyncGPUTime_X64 = 24;
inline constexpr usize D3DCOMPOSERECTDESC_SIZE_X86 = 8;
inline constexpr usize D3DCOMPOSERECTDESC_X_X86 = 0;
inline constexpr usize D3DCOMPOSERECTDESC_Y_X86 = 2;
inline constexpr usize D3DCOMPOSERECTDESC_Width_X86 = 4;
inline constexpr usize D3DCOMPOSERECTDESC_Height_X86 = 6;
inline constexpr usize D3DCOMPOSERECTDESC_SIZE_X64 = 8;
inline constexpr usize D3DCOMPOSERECTDESC_X_X64 = 0;
inline constexpr usize D3DCOMPOSERECTDESC_Y_X64 = 2;
inline constexpr usize D3DCOMPOSERECTDESC_Width_X64 = 4;
inline constexpr usize D3DCOMPOSERECTDESC_Height_X64 = 6;
inline constexpr usize D3DCOMPOSERECTDESTINATION_SIZE_X86 = 8;
inline constexpr usize D3DCOMPOSERECTDESTINATION_SrcRectIndex_X86 = 0;
inline constexpr usize D3DCOMPOSERECTDESTINATION_Reserved_X86 = 2;
inline constexpr usize D3DCOMPOSERECTDESTINATION_X_X86 = 4;
inline constexpr usize D3DCOMPOSERECTDESTINATION_Y_X86 = 6;
inline constexpr usize D3DCOMPOSERECTDESTINATION_SIZE_X64 = 8;
inline constexpr usize D3DCOMPOSERECTDESTINATION_SrcRectIndex_X64 = 0;
inline constexpr usize D3DCOMPOSERECTDESTINATION_Reserved_X64 = 2;
inline constexpr usize D3DCOMPOSERECTDESTINATION_X_X64 = 4;
inline constexpr usize D3DCOMPOSERECTDESTINATION_Y_X64 = 6;
inline constexpr usize D3DPRESENT_PARAMETERS_SIZE_X86 = 56;
inline constexpr usize D3DPRESENT_PARAMETERS_hDeviceWindow_X86 = 28;
inline constexpr usize D3DPRESENT_PARAMETERS_Windowed_X86 = 32;
inline constexpr usize D3DPRESENT_PARAMETERS_PresentationInterval_X86 = 52;
inline constexpr usize D3DPRESENT_PARAMETERS_SIZE_X64 = 64;
inline constexpr usize D3DPRESENT_PARAMETERS_hDeviceWindow_X64 = 32;
inline constexpr usize D3DPRESENT_PARAMETERS_Windowed_X64 = 40;
inline constexpr usize D3DPRESENT_PARAMETERS_PresentationInterval_X64 = 60;
inline constexpr usize D3DMEMORYPRESSURE_SIZE_X86 = 20;
inline constexpr usize D3DMEMORYPRESSURE_BytesEvictedFromProcess_X86 = 0;
inline constexpr usize D3DMEMORYPRESSURE_SizeOfInefficientAllocation_X86 = 8;
inline constexpr usize D3DMEMORYPRESSURE_LevelOfEfficiency_X86 = 16;
inline constexpr usize D3DMEMORYPRESSURE_SIZE_X64 = 24;
inline constexpr usize D3DMEMORYPRESSURE_BytesEvictedFromProcess_X64 = 0;
inline constexpr usize D3DMEMORYPRESSURE_SizeOfInefficientAllocation_X64 = 8;
inline constexpr usize D3DMEMORYPRESSURE_LevelOfEfficiency_X64 = 16;

inline constexpr std::array<u8, 16> IID_IDirect3D9Ex_BYTES{0x41, 0x72, 0x17, 0x02, 0xFC, 0x69, 0x0C, 0x40, 0x8F, 0xF1, 0x93, 0xA4, 0x4D, 0xF6, 0x86, 0x1D};
inline constexpr std::array<u8, 16> IID_IDirect3DDevice9Ex_BYTES{0xCE, 0x10, 0x8B, 0xB1, 0x49, 0x26, 0x5A, 0x40, 0x87, 0x0F, 0x95, 0xF7, 0x77, 0xD4, 0x31, 0x3A};
inline constexpr std::array<u8, 16> IID_IDirect3DSwapChain9Ex_BYTES{0xAF, 0x6C, 0x88, 0x91, 0x3D, 0x1C, 0x2E, 0x4D, 0xA0, 0xAB, 0x3E, 0x4C, 0x7D, 0x8D, 0x33, 0x03};
inline constexpr std::array<u8, 16> IID_IDirect3D9ExOverlayExtension_BYTES{0x13, 0xEB, 0x7A, 0x18, 0xF5, 0xAA, 0x59, 0x4C, 0x87, 0x6D, 0xE0, 0x59, 0x08, 0x8C, 0x0D, 0xF8};
inline constexpr std::array<u8, 16> IID_IDirect3DDevice9Video_BYTES{0x61, 0x45, 0xDC, 0x26, 0xEE, 0xA1, 0xE7, 0x4A, 0x96, 0xDA, 0x11, 0x8A, 0x36, 0xC0, 0xEC, 0x95};

} // namespace vitreo::winapi::d3d9::sdk
