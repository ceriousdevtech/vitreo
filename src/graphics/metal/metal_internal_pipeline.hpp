// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file metal_internal_pipeline.hpp
/// @brief A compute pipeline of a Vitreo-internal kernel, labelled
///        "vitreo:<function name>" so the GPU profile and captures name it
///        (MTLComputePipelineState.label is set only through a descriptor).
///
/// Private to vitreo_graphics_metal: included only by .mm files, after
/// <Metal/Metal.h> (the layering check keeps Apple imports out of headers).

namespace vitreo::graphics {

[[nodiscard]] inline id<MTLComputePipelineState> new_internal_compute_pipeline(
    id<MTLDevice> device, id<MTLFunction> function, NSError** error) {
    if (device == nil || function == nil) return nil;
    MTLComputePipelineDescriptor* desc = [MTLComputePipelineDescriptor new];
    desc.computeFunction = function;
    desc.label = [@"vitreo:" stringByAppendingString:function.name];
    return [device newComputePipelineStateWithDescriptor:desc
                                                 options:MTLPipelineOptionNone
                                              reflection:nil
                                                   error:error];
}

}  // namespace vitreo::graphics
