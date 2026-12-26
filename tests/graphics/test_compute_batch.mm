// SPDX-License-Identifier: LGPL-2.1-only
#import <Metal/Metal.h>
#include <gtest/gtest.h>
#include "graphics/common/frame_profile.hpp"
#include "graphics/metal/metal_command.hpp"
#include "graphics/metal/metal_device.hpp"
#include "graphics/metal/metal_gpu_profile.hpp"
#include "graphics/metal/graphics_metal_switches.hpp"
#include "graphics/metal/metal_residency.hpp"
#include "graphics/metal/metal_submit_queue.hpp"
#include <cstdio>
#include <cstdlib>
#include <future>
#include <thread>

using namespace vitreo;
using namespace vitreo::graphics;

TEST(ComputeBatch, SerialRecorderDispatchesPublishBufferWrites) {
    auto& backend = MetalDevice::instance();
    ASSERT_TRUE(backend.available());
    id<MTLDevice> device = (__bridge id<MTLDevice>)backend.device_ptr();
    NSError* error = nil;
    id<MTLLibrary> library = [device newLibraryWithSource:@"#include <metal_stdlib>\n"
        "using namespace metal; kernel void twice(device uint* v [[buffer(0)]],"
        "uint i [[thread_position_in_grid]]) { v[i] *= 2u; }"
        options:nil error:&error];
    ASSERT_NE(library, nil) << error.localizedDescription.UTF8String;
    id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithFunction:
        [library newFunctionWithName:@"twice"] error:&error];
    ASSERT_NE(pipeline, nil) << error.localizedDescription.UTF8String;
    id<MTLBuffer> values = [device newBufferWithLength:1024 * sizeof(u32)
                                           options:MTLResourceStorageModeShared];
    ASSERT_NE(values, nil);
    auto* numbers = static_cast<u32*>(values.contents);
    for (unsigned i = 0; i < 1024; ++i) numbers[i] = 1;
    MetalCommandRecorder recorder(backend.command_queue_ptr());
    recorder.begin();
    recorder.begin_compute();
    recorder.set_compute_pipeline((__bridge void*)pipeline);
    recorder.set_compute_buffer((__bridge void*)values, 0, 0);
    for (unsigned n = 0; n < 30; ++n) {
        if (n != 0) recorder.memory_barrier_compute();
        recorder.dispatch(16, 1, 1, 64, 1, 1);
    }
    recorder.end_compute();
    recorder.commit_and_wait();
    // Thirty doublings of one, not a result obtained from the implementation.
    for (unsigned i = 0; i < 1024; ++i) EXPECT_EQ(numbers[i], 1073741824u);
}

// The GPU profile measures the encoder the program gets: a batch that runs
// concurrent without the profile runs concurrent with it.
TEST(ComputeBatch, ProfiledEncoderKeepsTheDispatchType) {
    auto& backend = MetalDevice::instance();
    ASSERT_TRUE(backend.available());
    id<MTLCommandQueue> queue = (__bridge id<MTLCommandQueue>)backend.command_queue_ptr();
    for (const bool concurrent : {false, true}) {
        id<MTLCommandBuffer> commands = [queue commandBuffer];
        gpu_profile::RecordingPtr recording;
        id<MTLComputeCommandEncoder> encoder =
            (__bridge id<MTLComputeCommandEncoder>)gpu_profile::begin_compute(
                recording, (__bridge void*)queue, (__bridge void*)commands, concurrent);
        if (encoder == nil) GTEST_SKIP() << "no stage-boundary timestamp counters";
        EXPECT_EQ(encoder.dispatchType,
                  concurrent ? MTLDispatchTypeConcurrent : MTLDispatchTypeSerial);
        [encoder endEncoding];
        [encoder release];  // begin_compute returns it retained; no ARC here
        [commands commit];
        [commands waitUntilCompleted];
        EXPECT_EQ(commands.status, MTLCommandBufferStatusCompleted);
    }
}

TEST(ComputeBatch, EmptySubmitDoesNotWaitForGpuListCapacity) {
    auto& backend = MetalDevice::instance();
    ASSERT_TRUE(backend.available());
    auto& queue = MetalSubmitQueue::instance();
    queue.drain();
    id<MTLDevice> device = (__bridge id<MTLDevice>)backend.device_ptr();
    id<MTLSharedEvent> gate = [device newSharedEvent];
    id<MTLBuffer> buffer = [device newBufferWithLength:4 options:MTLResourceStorageModeShared];
    ASSERT_NE(gate, nil);
    ASSERT_NE(buffer, nil);
    gate.signaledValue = 0;
    std::atomic<bool> released{false};
    std::thread safety([&] {
        for (unsigned n = 0; n < 900; ++n) {
            if (released.load(std::memory_order_acquire)) return;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        gate.signaledValue = 1;
    });
    std::atomic<unsigned> encoded{0};
    unsigned queued = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(8000);
    const auto handoff = [&] {
        const unsigned marker = ++queued;
        queue.record_encode([&, marker](void*) {
            encoded.store(marker, std::memory_order_release);
        });
        const u64 generation = queue.submit();
        while (encoded.load(std::memory_order_acquire) < marker &&
               std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
        return generation;
    };
    queue.record_wait_fence((__bridge void*)gate, 1);
    u64 last = handoff();
    // The CPU marker establishes encoding progress independently of GPU
    // completion (wait_encoded also waits for GPU completion). Saturation
    // below is the GPU bound, not transient pending work.
    unsigned submitted = 0;
    // More than MetalSubmitQueue's bound on GPU-incomplete lists (768).
    while (!queue.submit_would_block() && submitted < 1536 &&
           std::chrono::steady_clock::now() < deadline) {
        queue.record_fill_buffer((__bridge void*)buffer, 0, 4, 0x42);
        last = handoff();
        ++submitted;
    }
    const bool saturated = queue.submit_would_block();
    auto empty = std::async(std::launch::async, [&] { return queue.submit(); });
    const bool returned = empty.wait_for(std::chrono::milliseconds(150)) ==
                          std::future_status::ready;
    const u64 completed_while_blocked = queue.completed_generation();
    // Always unblock before assertions or future destruction, including RED.
    gate.signaledValue = 1;
    released.store(true, std::memory_order_release);
    safety.join();
    const u64 empty_generation = empty.get();
    queue.drain();
    EXPECT_TRUE(saturated);
    EXPECT_TRUE(returned) << "an empty submit waited for unrelated GPU work";
    EXPECT_LT(completed_while_blocked, last);
    EXPECT_EQ(empty_generation, last);
}

TEST(ComputeBatch, PollableCompletionStopsAtItsOwnSubmission) {
    auto& device = MetalDevice::instance();
    ASSERT_TRUE(device.available());
    auto& queue = MetalSubmitQueue::instance();
    queue.drain();
    id<MTLDevice> native = (__bridge id<MTLDevice>)device.device_ptr();
    id<MTLSharedEvent> first_gate = [native newSharedEvent];
    id<MTLSharedEvent> later_gate = [native newSharedEvent];
    ASSERT_TRUE(first_gate != nil && later_gate != nil);
    const u64 generation = queue.recording_generation();
    auto empty = device.flush_pollable_completion();
    ASSERT_TRUE(empty && empty->ready());
    EXPECT_EQ(queue.recording_generation(), generation);
    queue.record_wait_fence((__bridge void*)first_gate, 1);
    auto first = device.flush_pollable_completion();
    queue.record_wait_fence((__bridge void*)later_gate, 1);
    auto later = device.flush_pollable_completion();
    EXPECT_TRUE(first && !first->ready());
    EXPECT_TRUE(later && !later->ready());
    first_gate.signaledValue = 1;
    auto first_wait = std::async(std::launch::async, [&] { return first && first->wait(); });
    const bool independent = first_wait.wait_for(std::chrono::seconds(1)) ==
                             std::future_status::ready;
    EXPECT_TRUE(first && first->ready());
    EXPECT_TRUE(later && !later->ready());
    later_gate.signaledValue = 1;
    EXPECT_TRUE(independent);
    EXPECT_TRUE(first_wait.get());
    ASSERT_TRUE(later && later->wait());
    EXPECT_TRUE(later->ready());

    id<MTLSharedEvent> immediate_gate = [native newSharedEvent];
    ASSERT_NE(immediate_gate, nil);
    {
        auto lease = device.begin_immediate_execution();
        ASSERT_TRUE(lease);
        queue.record_wait_fence((__bridge void*)immediate_gate, 1);
        auto completion = device.flush_pollable_completion();
        EXPECT_TRUE(completion && !completion->ready());
        immediate_gate.signaledValue = 1;
        ASSERT_TRUE(completion && completion->wait());
        EXPECT_TRUE(completion->ready());
    }
    queue.drain();

    const char* bench = std::getenv("VITREO_TEST_PRESENT_COMPLETION_BENCH");
    if (bench == nullptr) return;
    const bool use_timestamp = bench[0] == '0';
    constexpr u32 frames = 256;
    const u64 begin_generation = queue.recording_generation();
    const u64 start = frame_profile::now_ns();
    for (u32 i = 0; i < frames; ++i) {
        if (use_timestamp) {
            auto stamp = device.record_timestamp();
            auto completion = device.flush_completion();
            ASSERT_TRUE(stamp && completion && completion->wait() && stamp->ready());
        } else {
            auto completion = device.flush_pollable_completion();
            ASSERT_TRUE(completion && completion->ready());
        }
    }
    const u64 elapsed = frame_profile::now_ns() - start;
    const u64 submissions = queue.recording_generation() - begin_generation;
    EXPECT_EQ(submissions, use_timestamp ? frames : 0u);
    std::printf("[present-completion-bench] submissions=%llu wall-us=%.3f\n",
                static_cast<unsigned long long>(submissions),
                static_cast<double>(elapsed) / (1000.0 * frames));
}

TEST(ComputeBatch, HostOnlyListsRetireWithThePrecedingGpuWork) {
    using namespace frame_profile;
    auto& device = MetalDevice::instance();
    ASSERT_TRUE(device.available());
    auto& queue = MetalSubmitQueue::instance();
    queue.drain();
    id<MTLDevice> native = (__bridge id<MTLDevice>)device.device_ptr();
    id<MTLSharedEvent> first_gate = [native newSharedEvent];
    id<MTLSharedEvent> second_gate = [native newSharedEvent];
    ASSERT_TRUE(first_gate != nil && second_gate != nil);
    struct ProfileScope {
        bool was_enabled = enabled();
        ProfileScope() { set_enabled_for_testing(true); }
        ~ProfileScope() { set_enabled_for_testing(was_enabled); }
    } profile;
    (void)take();
    queue.record_wait_fence((__bridge void*)first_gate, 1);
    const u64 first_gpu = queue.submit();
    queue.record_ordering_barrier();
    const u64 first_host = queue.submit();
    queue.record_ordering_barrier();
    const u64 second_host = queue.submit();
    queue.record_wait_fence((__bridge void*)second_gate, 1);
    const u64 second_gpu = queue.submit();
    queue.record_ordering_barrier();
    const u64 third_host = queue.submit();
    EXPECT_EQ(first_host, first_gpu + 1u);
    EXPECT_EQ(second_host, first_host + 1u);
    EXPECT_EQ(second_gpu, second_host + 1u);
    EXPECT_EQ(third_host, second_gpu + 1u);
    auto first_done = std::async(std::launch::async, [&] {
        return queue.wait_for_generation(second_host);
    });
    EXPECT_EQ(first_done.wait_for(std::chrono::milliseconds(20)),
              std::future_status::timeout);
    first_gate.signaledValue = 1;
    const bool first_ready = first_done.wait_for(std::chrono::seconds(1)) ==
                             std::future_status::ready;
    const u64 still_blocked = queue.completed_generation();
    second_gate.signaledValue = 1;
    EXPECT_TRUE(first_ready);
    EXPECT_TRUE(first_done.get());
    EXPECT_GE(still_blocked, second_host);
    EXPECT_LT(still_blocked, second_gpu);
    ASSERT_TRUE(queue.wait_for_generation(third_host));
    queue.drain();
    const bool enabled = switches::graphics_metal::metal_retire_host_only_lists.enabled();
    const usize host_counter = static_cast<usize>(Counter::HostOnlyLists);
    EXPECT_EQ(take().counters[host_counter], enabled ? 3u : 0u);
    auto& residency = MetalResidency::instance();
    if (residency.available()) {
        id<MTLBuffer> buffer = [native newBufferWithLength:4096 options:MTLResourceStorageModePrivate];
        ASSERT_NE(buffer, nil);
        void* const resource = (__bridge void*)buffer;
        residency.change(nullptr, resource);
        residency.change(resource, nullptr);
        ASSERT_TRUE(residency.has_pending_removals());
        queue.record_ordering_barrier();
        ASSERT_TRUE(queue.wait_for_generation(queue.submit()));
        EXPECT_FALSE(residency.has_pending_removals());
        EXPECT_EQ(take().counters[host_counter], 0u);
    }

    if (std::getenv("VITREO_TEST_HOST_ONLY_LIST_BENCH") == nullptr) return;
    constexpr u32 frames = 64;
    constexpr u32 lists = 23;
    const u64 start = now_ns();
    for (u32 frame = 0; frame < frames; ++frame) {
        u64 generation = 0;
        for (u32 list = 0; list < lists; ++list) {
            queue.record_ordering_barrier();
            generation = queue.submit();
        }
        ASSERT_TRUE(queue.wait_for_generation(generation));
    }
    queue.drain();
    const u64 end = now_ns();
    const auto stats = take();
    EXPECT_EQ(stats.counters[host_counter], enabled ? frames * lists : 0u);
    std::printf("[host-only-list-bench] lists=%u native=%llu encode-ms=%.6f wall-ms=%.6f\n",
                lists, static_cast<unsigned long long>(
                    frames * lists - stats.counters[host_counter]) / frames,
                static_cast<double>(stats.times[static_cast<usize>(Time::Encode)]) /
                    (1e6 * frames), static_cast<double>(end - start) / (1e6 * frames));
}

TEST(ComputeBatch, QueueAdjacentDispatchesPublishTheirWrites) {
    auto& device = MetalDevice::instance();
    ASSERT_TRUE(device.available());
    BackendComputePipelineDesc pipeline_desc{};
    pipeline_desc.compute_entry_point = "twice";
    pipeline_desc.compute_shader_msl = "#include <metal_stdlib>\nusing namespace metal; "
        "kernel void twice(device uint* values [[buffer(0)]], uint i [[thread_position_in_grid]]) { values[i] *= 2u; }";
    auto pipeline = device.create_compute_pipeline(pipeline_desc);
    ASSERT_TRUE(pipeline && pipeline->valid());
    std::vector<u32> words(1024, 1u);
    BackendBufferDesc buffer_desc{};
    buffer_desc.byte_width = words.size() * sizeof(u32); buffer_desc.unordered_access = true;
    auto buffer = device.create_buffer(buffer_desc, words.data());
    ASSERT_TRUE(buffer && buffer->valid());
    BackendDispatchCall call{};
    call.pipeline = pipeline.get(); call.buffers[0] = buffer.get();
    call.group_count_x = 16; call.group_count_y = call.group_count_z = 1;
    call.threads_per_group_x = 64;
    for (unsigned n = 0; n < 30; ++n) ASSERT_TRUE(device.dispatch(call));
    ASSERT_TRUE(device.wait_idle());
    ASSERT_TRUE(buffer->read(0, words.data(), words.size() * sizeof(u32)));
    for (u32 value : words) EXPECT_EQ(value, 1073741824u);
}

#include "graphics/metal/metal_submit_queue.hpp"
#include "graphics/metal/metal_backend_buffer.hpp"
#include <array>
#include <cstring>

namespace {
std::unique_ptr<BackendComputePipeline> batch_pipeline(const std::string& body) {
    BackendComputePipelineDesc d{}; d.compute_entry_point = "main0";
    d.compute_shader_msl = "#include <metal_stdlib>\nusing namespace metal;\n" + body;
    static u64 key = 0xCBB00000u; d.cache_key = ++key;
    return MetalDevice::instance().create_compute_pipeline(d);
}
std::unique_ptr<BackendBuffer> batch_buffer(const std::vector<u32>& initial) {
    BackendBufferDesc d{}; d.byte_width = initial.size() * sizeof(u32);
    d.unordered_access = d.shader_resource = true;
    return MetalDevice::instance().create_buffer(d, initial.data());
}
BackendDispatchCall batch_call(const BackendComputePipeline* pipeline, unsigned groups = 1) {
    BackendDispatchCall c{}; c.pipeline = pipeline;
    c.group_count_x = groups; c.group_count_y = c.group_count_z = 1;
    return c;
}
}

TEST(ComputeBatch, QueuePreservesRawWarAndWawAcrossBuffers) {
    auto& d = MetalDevice::instance(); ASSERT_TRUE(d.available());
    auto copy = batch_pipeline("kernel void main0(device uint* dst [[buffer(0)]], const device uint* src [[buffer(1)]], uint i [[thread_position_in_grid]]) { dst[i] = src[i]; }");
    auto twice = batch_pipeline("kernel void main0(device uint* v [[buffer(0)]], uint i [[thread_position_in_grid]]) { v[i] *= 2u; }");
    ASSERT_TRUE(copy && twice);
    std::vector<u32> ones(4096, 1u), zeros(4096, 0u);
    auto a = batch_buffer(ones), b = batch_buffer(zeros), c = batch_buffer(zeros);
    ASSERT_TRUE(a && b && c);
    auto op = batch_call(copy.get(), 4096); op.buffers[0] = b.get(); op.buffers[1] = a.get();
    ASSERT_TRUE(d.dispatch(op)); // B reads the old A, before A is overwritten.
    op = batch_call(twice.get(), 4096); op.buffers[0] = a.get(); ASSERT_TRUE(d.dispatch(op));
    op = batch_call(copy.get(), 4096); op.buffers[0] = c.get(); op.buffers[1] = b.get(); ASSERT_TRUE(d.dispatch(op));
    op = batch_call(twice.get(), 4096); op.buffers[0] = a.get(); ASSERT_TRUE(d.dispatch(op));
    ASSERT_TRUE(d.wait_idle());
    ASSERT_TRUE(a->read(0, zeros.data(), zeros.size() * sizeof(u32)));
    for (u32 value : zeros) EXPECT_EQ(value, 4u);
    ASSERT_TRUE(c->read(0, zeros.data(), zeros.size() * sizeof(u32)));
    for (u32 value : zeros) EXPECT_EQ(value, 1u);
}

TEST(ComputeBatch, QueueOrdersTextureViewAliasesBeforeLaterWrites) {
    auto& d = MetalDevice::instance(); ASSERT_TRUE(d.available());
    auto red = batch_pipeline("kernel void main0(texture2d<float, access::write> dst [[texture(0)]], uint2 p [[thread_position_in_grid]]) { dst.write(float4(1,0,0,1),p); }");
    auto green = batch_pipeline("kernel void main0(texture2d<float, access::write> dst [[texture(0)]], uint2 p [[thread_position_in_grid]]) { dst.write(float4(0,1,0,1),p); }");
    auto copy = batch_pipeline("kernel void main0(texture2d<float, access::read> src [[texture(0)]], texture2d<float, access::write> dst [[texture(1)]], uint2 p [[thread_position_in_grid]]) { dst.write(src.read(p),p); }");
    ASSERT_TRUE(red && green && copy);
    BackendTexture2DDesc td{}; td.width = td.height = 8; td.mip_levels = td.array_size = 1;
    td.pixel_format = PixelFormat::RGBA8Unorm; td.shader_resource = td.unordered_access = true;
    auto source = d.create_texture_2d(td, nullptr, 0), result = d.create_texture_2d(td, nullptr, 0);
    ASSERT_TRUE(source && result);
    auto op = batch_call(red.get(), 8); op.group_count_y = 8; op.textures[0] = source.get(); ASSERT_TRUE(d.dispatch(op));
    op = batch_call(copy.get(), 8); op.group_count_y = 8; op.textures[0] = source.get(); op.textures[1] = result.get();
    op.texture_views[0].swizzle = BackendViewSwizzle::GBAR; ASSERT_TRUE(d.dispatch(op));
    op = batch_call(green.get(), 8); op.group_count_y = 8; op.textures[0] = source.get(); ASSERT_TRUE(d.dispatch(op));
    std::array<u8, 8 * 8 * 4> bytes{}; ASSERT_TRUE(result->readback(0, bytes.data(), 8 * 4));
    for (usize i = 0; i < bytes.size(); i += 4) {
        EXPECT_EQ(bytes[i], 0u); EXPECT_EQ(bytes[i+1], 0u); EXPECT_EQ(bytes[i+2], 255u); EXPECT_EQ(bytes[i+3], 255u);
    }
}

TEST(ComputeBatch, QueueComputeWrittenIndirectArgumentsAreVisible) {
    auto& d = MetalDevice::instance(); ASSERT_TRUE(d.available());
    auto args_writer = batch_pipeline("kernel void main0(device uint* args [[buffer(0)]]) { args[0]=3; args[1]=1; args[2]=1; }");
    auto writer = batch_pipeline("kernel void main0(device uint* out [[buffer(0)]], uint i [[thread_position_in_grid]]) { out[i]=i+1; }");
    ASSERT_TRUE(args_writer && writer);
    auto args = batch_buffer({0,0,0}), output = batch_buffer({0,0,0}); ASSERT_TRUE(args && output);
    id<MTLBuffer> native_args = (__bridge id<MTLBuffer>)static_cast<const MetalBackendBuffer&>(*args).native_handle();
    id<MTLBuffer> native_output = (__bridge id<MTLBuffer>)static_cast<const MetalBackendBuffer&>(*output).native_handle();
    std::fprintf(stderr, "[backend-indirect] args_hazard=%lu output_hazard=%lu\n",
        static_cast<unsigned long>(native_args.hazardTrackingMode), static_cast<unsigned long>(native_output.hazardTrackingMode));
    auto op = batch_call(args_writer.get()); op.buffers[0] = args.get(); ASSERT_TRUE(d.dispatch(op));
    op = batch_call(writer.get()); op.buffers[0] = output.get(); op.indirect.buffer = args.get(); ASSERT_TRUE(d.dispatch(op));
    ASSERT_TRUE(d.wait_idle()); std::array<u32,3> words{};
    ASSERT_TRUE(output->read(0, words.data(), sizeof(words)));
    EXPECT_EQ(words, (std::array<u32,3>{1,2,3}));
}

TEST(ComputeBatch, QueueClearsUnusedBindingsAndPreservesEffectivePrecedence) {
    auto& backend = MetalDevice::instance(); ASSERT_TRUE(backend.available());
    id<MTLDevice> device = (__bridge id<MTLDevice>)backend.device_ptr();
    const auto pipeline = [&](const std::string& body) -> id<MTLComputePipelineState> {
        NSString* text = [NSString stringWithUTF8String:("#include <metal_stdlib>\nusing namespace metal;\n"+body).c_str()];
        NSError* error = nil; id<MTLLibrary> lib = [device newLibraryWithSource:text options:nil error:&error];
        EXPECT_NE(lib,nil) << error.localizedDescription.UTF8String;
        return lib ? [device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"main0"] error:&error] : nil;
    };
    id<MTLComputePipelineState> inline_reader = pipeline("kernel void main0(constant uint& x [[buffer(0)]], device uint* out [[buffer(14)]]) {out[0]=x;}");
    id<MTLComputePipelineState> direct_reader = pipeline("kernel void main0(const device uint* x [[buffer(0)]], device uint* out [[buffer(14)]]) {out[1]=x[0];}");
    const std::string slot = std::to_string(BACKEND_DESCRIPTOR_TABLE_BUFFER_BASE);
    id<MTLComputePipelineState> table_to_direct = pipeline("kernel void main0(const device uint* x [[buffer("+slot+")]], device uint* out [[buffer(14)]]) {out[3]=x[0];}");
    id<MTLComputePipelineState> noop = pipeline("kernel void main0() {}");
    ASSERT_TRUE(inline_reader && direct_reader && table_to_direct && noop);
    id<MTLBuffer> input = [device newBufferWithLength:256 options:MTLResourceStorageModeShared];
    id<MTLBuffer> output = [device newBufferWithLength:256 options:MTLResourceStorageModeShared];
    id<MTLBuffer> dummy_table = [device newBufferWithLength:256 options:MTLResourceStorageModeShared];
    *static_cast<u32*>(input.contents)=7; std::memset(output.contents,0,256);
    MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:1 height:1 mipmapped:NO];
    td.usage=MTLTextureUsageShaderRead;
    id<MTLTexture> texture=[device newTextureWithDescriptor:td];
    id<MTLSamplerState> sampler=[device newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
    auto make = [&](id<MTLComputePipelineState> p) {
        CsCompute op{}; op.pipeline=(__bridge void*)p; op.gx=op.gy=op.gz=1;
        op.buffers[14]=(__bridge void*)output; return op;
    };
    auto& queue=MetalSubmitQueue::instance();
    auto op=make(inline_reader); op.buffers[0]=(__bridge void*)input;
    op.textures[0]=(__bridge void*)texture; op.samplers[0]=(__bridge void*)sampler;
    const u32 eleven=11; op.constants.resize(sizeof(eleven)); std::memcpy(op.constants.data(),&eleven,sizeof(eleven));
    queue.record_compute(std::move(op));
    op=make(direct_reader); op.buffers[0]=(__bridge void*)input; queue.record_compute(std::move(op));
    // Active unbound buffer arguments are rejected by Metal validation even
    // when the kernel checks nullptr. Exercise clearing with an inactive slot.
    op=make(noop); queue.record_compute(std::move(op));
    op=make(noop);
    // descriptor_tables/indirect/resident ownership is transferred by the
    // frontend; ordinary buffer/texture/sampler handles are retained by record_compute.
    op.descriptor_tables[0]=(__bridge_retained void*)dummy_table; queue.record_compute(std::move(op));
    op=make(table_to_direct); op.buffers[BACKEND_DESCRIPTOR_TABLE_BUFFER_BASE]=(__bridge void*)input; queue.record_compute(std::move(op));
    ASSERT_TRUE(backend.wait_idle());
    const auto* words=static_cast<const u32*>(output.contents);
    EXPECT_EQ(words[0],11u); EXPECT_EQ(words[1],7u); EXPECT_EQ(words[2],0u);
    EXPECT_EQ(words[3],7u); EXPECT_EQ(words[4],0u);
}

TEST(ComputeBatch, QueueBudgetInvalidPipelineAndListBoundariesKeepState) {
    auto& d=MetalDevice::instance(); ASSERT_TRUE(d.available());
    auto increment=batch_pipeline("kernel void main0(device uint* out [[buffer(0)]]) {++out[0];}");
    ASSERT_TRUE(increment); auto output=batch_buffer({0}); ASSERT_TRUE(output);
    auto op=batch_call(increment.get()); op.buffers[0]=output.get();
    for (unsigned i=0;i<600;++i) ASSERT_TRUE(d.dispatch(op));
    MetalSubmitQueue::instance().record_compute(CsCompute{}); // invalid pipeline is a boundary
    ASSERT_TRUE(d.dispatch(op)); ASSERT_TRUE(d.wait_idle()); // end-list closes
    ASSERT_TRUE(d.dispatch(op)); ASSERT_TRUE(d.wait_idle());
    u32 value=0; ASSERT_TRUE(output->read(0,&value,sizeof(value))); EXPECT_EQ(value,602u);
}

TEST(ComputeBatch, OrderingBarriersKeepComputeVisibilityAndAvoidNewEncoders) {
    auto& device = MetalDevice::instance();
    ASSERT_TRUE(device.available());
    auto increment = batch_pipeline(
        "kernel void main0(device atomic_uint* out [[buffer(0)]], "
        "uint i [[thread_position_in_grid]]) { "
        "atomic_fetch_add_explicit(out+i, 1u, memory_order_relaxed); }");
    auto indirect = batch_pipeline(
        "kernel void main0(device uint* out [[buffer(0)]], "
        "uint i [[thread_position_in_grid]]) { out[i] = i+1; }");
    auto args_writer = batch_pipeline(
        "kernel void main0(device uint* a [[buffer(0)]]) { a[0]=1024;a[1]=1;a[2]=1; }");
    auto output = batch_buffer(std::vector<u32>(1024, 0));
    auto args = batch_buffer({0, 0, 0});
    ASSERT_TRUE(increment && indirect && args_writer && output && args);
    ASSERT_TRUE(device.wait_idle());
    using namespace frame_profile;
    struct ProfileScope {
        bool was_enabled = enabled();
        ProfileScope() { set_enabled_for_testing(true); }
        ~ProfileScope() { set_enabled_for_testing(was_enabled); }
    } profile;
    (void)take();
    const bool bench = std::getenv("VITREO_TEST_COMPUTE_BARRIER_BENCH") != nullptr;
    auto start = bench ? device.record_timestamp() : nullptr;
    const u64 wall_start = bench ? now_ns() : 0;
    // Settle any ordering group left by the prior test before the measured
    // dispatches. They start with no earlier encoder in their group.
    device.ordering_barrier();
    auto write = batch_call(args_writer.get());
    write.buffers[0] = args.get();
    ASSERT_TRUE(device.dispatch(write));
    device.ordering_barrier();
    device.ordering_barrier();
    auto first = batch_call(indirect.get());
    first.buffers[0] = output.get();
    first.indirect.buffer = args.get();
    ASSERT_TRUE(device.dispatch(first));
    auto add = batch_call(increment.get(), 1024);
    add.buffers[0] = output.get();
    for (u32 i = 0; i < 63; ++i) {
        if (i % 2 == 0) device.attachment_barrier();
        device.ordering_barrier();
        ASSERT_TRUE(device.dispatch(add));
    }
    auto end = bench ? device.record_timestamp() : nullptr;
    ASSERT_TRUE(device.wait_idle());
    const auto snapshot = take();
    const bool batched = switches::graphics_metal::metal_compute_batch.enabled() &&
        switches::graphics_metal::metal_compute_batch_barriers.enabled() &&
        !switches::graphics_metal::gpu_watch_split.enabled() &&
        !(switches::graphics_metal::gpu_profile.enabled() &&
          switches::graphics_metal::gpu_profile_dispatch.enabled());
    EXPECT_EQ(snapshot.counters[static_cast<usize>(Counter::ComputeEncoders)],
              batched ? 1u : 65u);
    if (bench) {
        ASSERT_TRUE(start && end && start->ready() && end->ready());
        std::printf("[compute-barrier-bench] encoders=%llu encode-ms=%.6f gpu-interval-ms=%.6f wall-ms=%.6f\n",
            static_cast<unsigned long long>(
                snapshot.counters[static_cast<usize>(Counter::ComputeEncoders)]),
            static_cast<double>(snapshot.times[static_cast<usize>(Time::Encode)]) / 1e6,
            static_cast<double>(end->gpu_time_ns() - start->gpu_time_ns()) / 1e6,
            static_cast<double>(now_ns() - wall_start) / 1e6);
    }
    std::vector<u32> words(1024);
    ASSERT_TRUE(output->read(0, words.data(), words.size() * sizeof(u32)));
    for (u32 i = 0; i < words.size(); ++i) EXPECT_EQ(words[i], i + 64u);
}

TEST(ComputeBatch, OrderingBarrierWaitsForAnEarlierNonComputeEncoder) {
    auto& device = MetalDevice::instance();
    ASSERT_TRUE(device.available());
    auto no_op = batch_pipeline("kernel void main0() {}");
    auto copy = batch_pipeline(
        "kernel void main0(device uint* dst [[buffer(0)]], "
        "const device uint* src [[buffer(1)]]) { dst[0] = src[0]; }");
    auto input = batch_buffer({0});
    auto output = batch_buffer({0});
    ASSERT_TRUE(no_op && copy && input && output);
    ASSERT_TRUE(device.wait_idle());
    device.ordering_barrier();
    ASSERT_TRUE(device.fill_buffer_region(input.get(), 0, 4, 0x5a));
    ASSERT_TRUE(device.dispatch(batch_call(no_op.get())));
    device.ordering_barrier();
    auto consume = batch_call(copy.get());
    consume.buffers[0] = output.get();
    consume.buffers[1] = input.get();
    ASSERT_TRUE(device.dispatch(consume));
    ASSERT_TRUE(device.wait_idle());
    u32 word = 0;
    ASSERT_TRUE(output->read(0, &word, sizeof(word)));
    EXPECT_EQ(word, 0x5a5a5a5au);
}

TEST(ComputeBatch, IndirectArgumentsSurviveBudgetCrossListAndTimestampBoundaries) {
    auto& d=MetalDevice::instance(); ASSERT_TRUE(d.available());
    auto args_writer=batch_pipeline("kernel void main0(device uint* a [[buffer(0)]]) {a[0]=3;a[1]=1;a[2]=1;}");
    auto consumer=batch_pipeline("kernel void main0(device uint* out [[buffer(0)]], uint i [[thread_position_in_grid]]) {out[i]=i+1;}");
    auto noop=batch_pipeline("kernel void main0() {}"); ASSERT_TRUE(args_writer && consumer && noop);
    for (unsigned boundary=0;boundary<3;++boundary) {
        SCOPED_TRACE(boundary);
        auto args=batch_buffer({0,0,0}), output=batch_buffer({0,0,0}); ASSERT_TRUE(args && output);
        ASSERT_TRUE(d.wait_idle()); // begin with an empty list and reset logical budget
        if (boundary==0) {
            auto empty=batch_call(noop.get());
            for (unsigned i=0;i<255;++i) ASSERT_TRUE(d.dispatch(empty));
        }
        auto op=batch_call(args_writer.get()); op.buffers[0]=args.get(); ASSERT_TRUE(d.dispatch(op));
        if (boundary==1) d.flush(); // publish producer list; do not wait for GPU
        auto point=boundary==2 ? d.record_timestamp() : decltype(d.record_timestamp()){};
        if (boundary==2) ASSERT_TRUE(point);
        op=batch_call(consumer.get()); op.buffers[0]=output.get(); op.indirect.buffer=args.get(); ASSERT_TRUE(d.dispatch(op));
        ASSERT_TRUE(d.wait_idle());
        std::array<u32,3> words{}; ASSERT_TRUE(output->read(0,words.data(),sizeof(words)));
        EXPECT_EQ(words,(std::array<u32,3>{1,2,3}));
        if (point) EXPECT_TRUE(point->ready());
    }
}
