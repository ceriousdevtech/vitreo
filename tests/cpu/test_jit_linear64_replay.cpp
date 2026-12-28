// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
//
// The captured prefix/loop replay harnesses and the global-scope regressions
// that follow them. Split from test_jit_linear.cpp; shared fixtures and
// matchers live in jit_linear_fixture.hpp.

#include "jit_linear_fixture.hpp"
#include "core/cpu/state/context64_record.hpp"
#include <unordered_map>
#include "core/cpu/interpreter/ops/helpers.hpp"

using namespace vitreo;
using namespace vitreo::cpu;
using namespace vitreo::cpu::jit;
using namespace vitreo::cpu::jit::test;

// The input is a local capture named by VITREO_PREFIX_REPLAY. This measures
// initialized-state prefixes, not whole guest functions.
TEST_F(JitLinear64Test, DISABLED_CapturedPrefixReplay) {
    const char* path = std::getenv("VITREO_PREFIX_REPLAY");
    ASSERT_NE(path, nullptr);
    std::ifstream input(path);
    ASSERT_TRUE(input.good());
    std::string name, hex;
    u64 samples = 0, zero_mask = 0;
    usize rows = 0;
    while (input >> name >> samples >> zero_mask >> hex) {
        SCOPED_TRACE(name);
        const GuestAddr replay_addr = kCode64 + rows * 0x200;
        ASSERT_EQ(hex.size() % 2, 0u);
        std::vector<u8> code;
        for (usize i = 0; i < hex.size(); i += 2) {
            code.push_back(static_cast<u8>(std::stoul(hex.substr(i, 2), nullptr, 16)));
        }
        ASSERT_FALSE(code.empty());
        ASSERT_TRUE(m_memory->write_bytes(replay_addr, code.data(), code.size()));
        ASSERT_LT(code.size(), 0x200u);
        ASSERT_LT(rows, 32u);
        auto block = build64(code);
        block.start_addr = replay_addr;
        ASSERT_EQ(block.byte_length, code.size());
        auto* compiled = m_jit->compile(block);
        ASSERT_NE(compiled, nullptr);
        ASSERT_EQ(compiled->guest_size, code.size());
        std::array<u8, 0x4000> seed{};
        for (usize i = 0; i < seed.size(); i += sizeof(GuestAddr)) {
            const GuestAddr pointer = kData64;
            std::memcpy(seed.data() + i, &pointer, sizeof(pointer));
        }
        auto initial = cpu64(kData64);
        initial.rip = replay_addr;
        for (u8 r = 0; r < 16; ++r) {
            initial.gpr.set64(r, (zero_mask & (u64{1} << r)) ? 0 : kData64);
        }
        initial.gpr.set64(ESP, kData64 + 0x3008);
        ASSERT_TRUE(m_memory->write_bytes(kData64, seed.data(), seed.size()));
        auto reference = initial;
        Interpreter interp(reference, *m_memory);
        for (u32 i = 0; i < block.instruction_count; ++i) {
            ASSERT_EQ(interp.step(), ExecResult::Continue);
        }
        reference.materialize_lazy_flags();
        std::array<u8, 0x4000> expected{};
        ASSERT_TRUE(m_memory->read_bytes(kData64, expected.data(), expected.size()));
        ASSERT_TRUE(m_memory->write_bytes(kData64, seed.data(), seed.size()));
        auto actual = initial;
        ASSERT_EQ(test::execute_like_dispatcher(*m_jit, *compiled, actual), JitExecResult::Continue);
        ASSERT_FALSE(actual.pending_raise.active);
        actual.materialize_lazy_flags();
        ASSERT_EQ(actual.rip, replay_addr + code.size());
        for (u8 r = 0; r < 16; ++r) EXPECT_EQ(actual.gpr.get64(r), reference.gpr.get64(r));
        for (usize r = 0; r < 16; ++r) {
            for (usize i = 0; i < 16; ++i) {
                EXPECT_EQ(actual.sse.xmm[r].u8_[i], reference.sse.xmm[r].u8_[i]);
            }
        }
        EXPECT_EQ(actual.flags.cf(), reference.flags.cf());
        EXPECT_EQ(actual.flags.pf(), reference.flags.pf());
        EXPECT_EQ(actual.flags.zf(), reference.flags.zf());
        EXPECT_EQ(actual.flags.sf(), reference.flags.sf());
        EXPECT_EQ(actual.flags.of(), reference.flags.of());
        std::array<u8, 0x4000> got{};
        ASSERT_TRUE(m_memory->read_bytes(kData64, got.data(), got.size()));
        ASSERT_EQ(got, expected);
        ASSERT_FALSE(HasFailure());

        // Reset only bytes changed by this deterministic prefix. The reset
        // and CpuState copy are measured separately; raw time includes both.
        std::vector<usize> changed;
        for (usize i = 0; i < seed.size(); ++i) {
            if (seed[i] != expected[i]) changed.push_back(i);
        }
        auto* host = m_memory->get_region_info_cached(kData64).host_ptr;
        ASSERT_NE(host, nullptr);
        constexpr int iterations = 200000;
        bool valid = true;
        auto measure = [&](bool execute) {
            const auto start = std::chrono::steady_clock::now();
            for (int i = 0; i < iterations; ++i) {
                for (const usize offset : changed) host[offset] = seed[offset];
                actual = initial;
                asm volatile("" : : "r"(&actual) : "memory");
                if (execute) {
                    valid &= test::execute_like_dispatcher(*m_jit, *compiled, actual) == JitExecResult::Continue &&
                             !actual.pending_raise.active && actual.rip == replay_addr + code.size();
                }
            }
            return std::chrono::duration<double, std::nano>(
                std::chrono::steady_clock::now() - start).count() / iterations;
        };
        const double reset_ns = measure(false);
        const double raw_ns = measure(true);
        EXPECT_TRUE(valid);
        std::printf("PREFIX_REPLAY guest=%s samples=%llu instructions=%u native_bytes=%u raw_ns=%.3f reset_ns=%.3f net_ns=%.3f iterations=%d\n",
                    name.c_str(), static_cast<unsigned long long>(samples),
                    block.instruction_count, compiled->code_size, raw_ns, reset_ns,
                    raw_ns - reset_ns, iterations);
        ++rows;
    }
    EXPECT_GT(rows, 0u);
}


TEST_F(JitLinear64Test, WideConstantsPreserveValueAndFlags) {
    // Arm MOVZ/MOVN/MOVK (D2.106-108) only write their destination.
    // Sweep every arrangement of zero, all-one and mixed 16-bit lanes.
    const std::array<u16, 3> lanes{0, 0xffff, 0x8123};
    usize index = 0;
    for (u16 a : lanes) for (u16 b : lanes)
    for (u16 c : lanes) for (u16 d : lanes) {
        const u64 value = u64{a} | (u64{b} << 16) | (u64{c} << 32) | (u64{d} << 48);
        SCOPED_TRACE(value);
        // movabs rax,imm64; mov [rbx],rax
        std::vector<u8> code{0x48, 0xb8};
        for (unsigned shift = 0; shift < 64; shift += 8)
            code.push_back(static_cast<u8>(value >> shift));
        code.insert(code.end(), {0x48, 0x89, 0x03});
        const GuestAddr address = kCode64 + index++ * 0x20;
        ASSERT_TRUE(m_memory->write_bytes(address, code.data(), code.size()));
        auto block = build64(code);
        block.start_addr = address;
        auto* compiled = m_jit->compile(block);
        ASSERT_NE(compiled, nullptr);
        for (const u64 flags : {u64{0x202}, u64{0xad7}}) {
            auto cpu = cpu64(kData64);
            cpu.rip = address;
            cpu.gpr.rax = ~value;
            cpu.flags.rflags = flags;
            EXPECT_EQ(test::execute_like_dispatcher(*m_jit, *compiled, cpu), JitExecResult::Continue);
            EXPECT_FALSE(cpu.pending_raise.active);
            EXPECT_EQ(cpu.gpr.rax, value);
            EXPECT_EQ(m_memory->read_u64(kData64).value(), value);
            cpu.materialize_lazy_flags();
            EXPECT_EQ(cpu.flags.rflags, flags);
            EXPECT_EQ(cpu.rip, address + code.size());
        }
    }
}

TEST_F(JitLinear64Test, DISABLED_CapturedLoopReplay) {
    const char* path = std::getenv("VITREO_LOOP_REPLAY");
    ASSERT_NE(path, nullptr);
    std::ifstream input(path);
    ASSERT_TRUE(input.good());
    struct RestoreLinks {
        bool previous = JitCompiler::jit_link_enabled();
        ~RestoreLinks() {
            if (previous) JitCompiler::enable_jit_link();
            else JitCompiler::disable_jit_link();
        }
    } restore;
    std::string kind, guest, hex, split;
    u64 samples = 0;
    usize row = 0;
    while (input >> kind >> guest >> samples >> hex >> split) {
        ASSERT_TRUE(kind == "fill" || kind == "scan");
        ASSERT_LT(row, 3u);
        SCOPED_TRACE(guest);
        std::vector<u8> code;
        ASSERT_EQ(hex.size() % 2, 0u);
        for (usize i = 0; i < hex.size(); i += 2)
            code.push_back(static_cast<u8>(std::stoul(hex.substr(i, 2), nullptr, 16)));
        ASSERT_LT(code.size(), 0x400u);
        std::vector<usize> cuts;
        std::istringstream parts(split);
        std::string part;
        while (std::getline(parts, part, ',')) cuts.push_back(std::stoul(part));
        ASSERT_GE(cuts.size(), 2u);
        ASSERT_EQ(cuts.front(), 0u);
        ASSERT_EQ(cuts.back(), code.size());
        for (usize i = 1; i < cuts.size(); ++i) ASSERT_GT(cuts[i], cuts[i-1]);
        for (const int mode : {0, 1, 2}) {
            const bool linked = mode != 0;
            const bool trace = mode == 2;
            const std::vector<usize> block_cuts = trace ? std::vector<usize>{0, code.size()} : cuts;
            SCOPED_TRACE(mode);
            if (linked) JitCompiler::enable_jit_link();
            else JitCompiler::disable_jit_link();
            const GuestAddr address = kCode64 + row * 0x1000 + mode * 0x400;
            const GuestAddr end = address + code.size();
            ASSERT_TRUE(m_memory->write_bytes(address, code.data(), code.size()));
            std::vector<CompiledBlock> compiled;
            for (usize i = 1; i < block_cuts.size(); ++i) {
                std::vector<u8> bytes(code.begin() + block_cuts[i-1], code.begin() + block_cuts[i]);
                auto block = build64(bytes);
                block.start_addr = address + block_cuts[i-1];
                ASSERT_EQ(block.byte_length, bytes.size());
                auto* cached = m_cache->insert(block);
                auto* native = m_jit->compile(*cached);
                ASSERT_NE(native, nullptr);
                m_jit->publish_compiled_block(*cached, *native);
                compiled.push_back(*native);
                if (const char* dump = std::getenv("VITREO_LOOP_NATIVE_DUMP")) {
                    std::ofstream output(std::string(dump) + "-" + kind + "-" +
                                         std::to_string(mode) + "-" + std::to_string(i) + ".bin",
                                         std::ios::binary);
                    output.write(reinterpret_cast<const char*>(native->code), native->code_size);
                    ASSERT_TRUE(output.good());
                }
            }
            constexpr u64 count = 128;
            for (const int match : {-1, 0, 127}) {
                if (kind == "fill" && match != -1) continue;
                SCOPED_TRACE(match);
                std::array<u8, 0x4000> seed{};
                for (usize i = 0; i < seed.size() / sizeof(u64); ++i) {
                    const u64 value = i + 1;
                    std::memcpy(seed.data() + i * sizeof(value), &value, sizeof(value));
                }
                auto initial = cpu64(kData64);
                initial.rip = address;
                initial.gpr.rax = kind == "fill" ? kData64 : 0;
                initial.gpr.rcx = count;
                initial.gpr.rdx = count;
                initial.gpr.set64(9, kData64);
                initial.gpr.set64(11, match < 0 ? ~u64{0} : static_cast<u64>(match + 1));
                ASSERT_TRUE(m_memory->write_bytes(kData64, seed.data(), seed.size()));
                auto reference = initial;
                Interpreter interpreter(reference, *m_memory);
                usize steps = 0;
                while (reference.rip != end && steps < 4096) {
                    const auto result = interpreter.step();
                    ASSERT_TRUE(result == ExecResult::Continue || result == ExecResult::Branch);
                    ++steps;
                }
                ASSERT_EQ(reference.rip, end);
                reference.materialize_lazy_flags();
                std::array<u8, 0x4000> expected{}, got{};
                ASSERT_TRUE(m_memory->read_bytes(kData64, expected.data(), expected.size()));
                ASSERT_TRUE(m_memory->write_bytes(kData64, seed.data(), seed.size()));
                auto actual = initial;
                auto run = [&](u64& dispatches) {
                    while (actual.rip != end && dispatches < 2048) {
                        auto it = std::find_if(compiled.begin(), compiled.end(), [&](const auto& b) {
                            return b.guest_addr == actual.rip;
                        });
                        if (it == compiled.end()) return false;
                        ++dispatches;
                        if (test::execute_like_dispatcher(*m_jit, *it, actual) != JitExecResult::Continue ||
                            actual.pending_raise.active) return false;
                    }
                    return actual.rip == end;
                };
                u64 dispatches = 0;
                ASSERT_TRUE(run(dispatches));
                actual.materialize_lazy_flags();
                for (u8 r = 0; r < 16; ++r) EXPECT_EQ(actual.gpr.get64(r), reference.gpr.get64(r));
                EXPECT_EQ(actual.flags.cf(), reference.flags.cf());
                EXPECT_EQ(actual.flags.pf(), reference.flags.pf());
                EXPECT_EQ(actual.flags.zf(), reference.flags.zf());
                EXPECT_EQ(actual.flags.sf(), reference.flags.sf());
                EXPECT_EQ(actual.flags.of(), reference.flags.of());
                ASSERT_TRUE(m_memory->read_bytes(kData64, got.data(), got.size()));
                ASSERT_EQ(got, expected);
                ASSERT_FALSE(HasFailure());
                const char* repetitions = std::getenv("VITREO_LOOP_ITERATIONS");
                const int iterations = repetitions ? std::stoi(repetitions) : 5000;
                ASSERT_GE(iterations, 5000);
                ASSERT_LE(iterations, 1000000);
                u64 total_dispatches = 0;
                bool valid = true;
                const auto start = std::chrono::steady_clock::now();
                for (int i = 0; i < iterations; ++i) {
                    actual = initial;
                    u64 calls = 0;
                    valid &= run(calls);
                    total_dispatches += calls;
                    for (u8 r = 0; r < 16; ++r)
                        valid &= actual.gpr.get64(r) == reference.gpr.get64(r);
                }
                const double ns = std::chrono::duration<double, std::nano>(
                    std::chrono::steady_clock::now() - start).count() / iterations;
                EXPECT_TRUE(valid);
                std::printf("LOOP_REPLAY case=%s guest=%s linked=%d trace=%d match=%d elements=%llu steps=%zu blocks=%zu dispatches_per_run=%.3f ns_per_run=%.3f iterations=%d\n",
                            kind.c_str(), guest.c_str(), linked, trace, match,
                            static_cast<unsigned long long>(count), steps, compiled.size(),
                            static_cast<double>(total_dispatches) / iterations, ns, iterations);
            }
        }
        ++row;
    }
    EXPECT_GT(row, 0u);
}

TEST_F(JitLinear64Test, ScalarStoreOperandsSurviveColdRipPublication) {
    // Intel SDM MOV: the exact source is written, flags are unchanged. A NOP
    // puts every store after block entry so the cold path must publish RIP.
    // Mixed 4 KiB permissions force the helper on the 16 KiB host page.
    struct Form { std::vector<u8> bytes; u64 value; usize width; };
    const std::vector<Form> forms{
        {{0xc6, 0x03, 0x5a}, 0x5a, 1},
        {{0x66, 0xc7, 0x03, 0x34, 0x12}, 0x1234, 2},
        {{0xc7, 0x03, 0x78, 0x56, 0x34, 0x12}, 0x12345678, 4},
        {{0x48, 0xc7, 0x03, 0x78, 0x56, 0x34, 0x92}, 0xffffffff92345678, 8},
    };
    usize index = 0;
    for (const auto& form : forms) for (unsigned stores : {1u, 2u}) {
        std::vector<u8> code{0x90};
        for (unsigned i = 0; i < stores; ++i)
            code.insert(code.end(), form.bytes.begin(), form.bytes.end());
        auto block = build64(code);
        block.start_addr = kCode64 + index++ * 0x100;
        ASSERT_TRUE(m_memory->write_bytes(block.start_addr, code.data(), code.size()));
        auto* compiled = m_jit->compile(block);
        ASSERT_NE(compiled, nullptr);
        for (bool mixed : {false, true}) {
            ASSERT_TRUE(m_memory->protect_region(kData64 + 0x1000, 0x1000,
                mixed ? MemoryProtection::Read : MemoryProtection::ReadWrite));
            const GuestAddr target = kData64 + 0x2004;
            std::array<u8, 16> bytes{}, expected{};
            bytes.fill(0xa5);
            expected = bytes;
            std::memcpy(expected.data(), &form.value, form.width);
            ASSERT_TRUE(m_memory->write_bytes(target, bytes.data(), bytes.size()));
            auto cpu = cpu64(target);
            cpu.rip = block.start_addr;
            cpu.flags.rflags = 0xad7;
            ASSERT_EQ(test::execute_like_dispatcher(*m_jit, *compiled, cpu), JitExecResult::Continue);
            ASSERT_FALSE(cpu.pending_raise.active);
            ASSERT_EQ(cpu.rip, block.start_addr + code.size());
            ASSERT_TRUE(m_memory->read_bytes(target, bytes.data(), bytes.size()));
            EXPECT_EQ(bytes, expected);
            cpu.materialize_lazy_flags();
            EXPECT_EQ(cpu.flags.rflags, 0xad7u);
        }
    }
}

// Opt-in diagnostic: replay a local debugger capture at original guest
// addresses. Captures are private input artifacts, never test expectations.
TEST_F(JitLinear64Test, DISABLED_CapturedLiveStateReplay) {
    const char* path = std::getenv("VITREO_LIVE_REPLAY");
    ASSERT_NE(path, nullptr);
    const std::string root(path);
    CpuState current;
    std::ifstream cpu_file(root + "/cpu.bin", std::ios::binary);
    ASSERT_TRUE(cpu_file.read(reinterpret_cast<char*>(&current), sizeof(current)));
    // report_watched_block receives the authoritative block entry separately
    // from CpuState.rip, which may still name the preceding linked block.
    if (const char* rip = std::getenv("VITREO_LIVE_REPLAY_RIP"))
        current.rip = std::strtoull(rip, nullptr, 0);
    struct Region { GuestAddr addr; std::vector<u8> before, expected; bool written = false; };
    std::vector<Region> regions;
    std::ifstream index(root + "/regions.txt");
    u64 address = 0; usize size = 0;
    while (index >> std::hex >> address >> std::dec >> size) {
        ASSERT_GT(size, 0u);
        ASSERT_LE(size, 0x4000u);
        ASSERT_EQ(size % 0x1000, 0u);
        if (address == kCode64 || address == kData64)
            ASSERT_TRUE(m_memory->unmap_region(address, 0x4000));
        ASSERT_TRUE(m_memory->map_region(address, size, MemoryProtection::ReadWrite));
        std::ostringstream filename; filename << root << '/' << std::hex << address << ".bin";
        Region region{address, std::vector<u8>(size), std::vector<u8>(size)};
        std::ifstream data(filename.str(), std::ios::binary);
        ASSERT_TRUE(data.read(reinterpret_cast<char*>(region.before.data()), size));
        ASSERT_TRUE(m_memory->write_bytes(address, region.before.data(), size));
        regions.push_back(std::move(region));
    }
    ASSERT_FALSE(regions.empty());
    if (std::getenv("VITREO_LIVE_EXPORT_CONTEXT")) {
        constexpr GuestAddr exported_context = 0x1f1000000;
        ASSERT_TRUE(m_memory->map_region(exported_context, 0x4000, MemoryProtection::ReadWrite));
        current.materialize_lazy_flags();
        ASSERT_EQ(store_context64(*m_memory, exported_context, current,
            kContext64Full | kContext64Segments), Context64Status::Ok);
        std::array<u8, kContext64Size> context{};
        ASSERT_TRUE(m_memory->read_bytes(exported_context, context.data(), context.size()));
        std::ofstream output(root + "/native-context.bin", std::ios::binary);
        ASSERT_TRUE(output.write(reinterpret_cast<const char*>(context.data()), context.size()));
        return;
    }
    if (const char* native_path = std::getenv("VITREO_LIVE_NATIVE_STEPS")) {
        std::ifstream native(native_path, std::ios::binary);
        constexpr GuestAddr record = 0x1f1000000;
        ASSERT_TRUE(m_memory->map_region(record, 0x4000, MemoryProtection::ReadWrite));
        ASSERT_TRUE(m_memory->write_u64(current.gpr.get64(ESP), 0x1f0000000));
        std::array<u8, kContext64Size> bytes{};
        if (const char* shared_path = std::getenv("VITREO_LIVE_NATIVE_SHARED")) {
            std::array<u8,4096> shared{};
            std::ifstream shared_file(shared_path,std::ios::binary);
            ASSERT_TRUE(shared_file.read(reinterpret_cast<char*>(shared.data()),shared.size()));
            ASSERT_TRUE(m_memory->write_bytes(0x7ffe0000,shared.data(),shared.size()));
        }
        unsigned steps = 0;
        while (native.read(reinterpret_cast<char*>(bytes.data()), bytes.size())) {
            const auto start = current.rip;
            ASSERT_TRUE(m_memory->write_bytes(record, bytes.data(), bytes.size()));
            auto expected = current;
            ASSERT_EQ(load_context64(*m_memory, record, expected, false), Context64Status::Ok);
            std::array<u8,15> code{};
            ASSERT_TRUE(m_memory->read_bytes(start, code.data(), code.size()));
            MemoryByteReader reader(code.data(), code.size());
            DecodedInstruction decoded;
            ASSERT_EQ(decode_instruction(reader,DecodeMode::Mode64,decoded),DecodeError::Success);
            Interpreter interpreter(current,*m_memory);
            if (const char* watch = std::getenv("VITREO_LIVE_NATIVE_WATCH_CONTEXT")) {
                const auto base=std::strtoull(watch,nullptr,0);
                auto& context=interpreter.context();
                context.instr_length=decoded.length;
                context.address_size_override=decoded.prefixes.address_size;
                for (const auto& operand: decoded.operands) {
                    if(!is_memory_operand(operand.type)) continue;
                    const auto accessed=ops::calc_effective_address(context,operand.mem);
                    if(accessed && accessed.value()>=base && accessed.value()<base+0x700)
                        std::printf("CONTEXT_ACCESS rip=%llx offset=%llx size=%u\n",start,accessed.value()-base,unsigned(operand_size(operand.type)));
                }
            }
            // Native KUSER data is live. Import only the value read by a
            // decoded MOV from that explicit OS-input page, before executing.
            if ((decoded.opcode == Opcode::MOV_R32_RM32 || decoded.opcode == Opcode::MOV_R64_RM64) && is_memory_operand(decoded.operands[1].type) &&
                !is_memory_operand(decoded.operands[0].type)) {
                auto& context=interpreter.context();
                context.instr_length=decoded.length;
                context.address_size_override=decoded.prefixes.address_size;
                const auto address=ops::calc_effective_address(context,decoded.operands[1].mem);
                const auto size=operand_size(decoded.operands[1].type);
                if(address && address.value()>=0x7ffe0000 && address.value()+size<=0x7ffe1000 && size<=8) {
                    const auto value=expected.gpr.get64(decoded.operands[0].reg);
                    ASSERT_TRUE(m_memory->write_bytes(address.value(),reinterpret_cast<const u8*>(&value),size));
                }
            }
            const auto result = interpreter.step();
            current.materialize_lazy_flags();
            if (decoded.opcode == Opcode::RDTSC || decoded.opcode == Opcode::RDTSCP) {
                current.gpr.set64(0,expected.gpr.get64(0));
                current.gpr.set64(2,expected.gpr.get64(2));
                if (decoded.opcode == Opcode::RDTSCP) current.gpr.set64(1,expected.gpr.get64(1));
            }
            SCOPED_TRACE(::testing::Message() << "native_step=" << steps << " rip=" << std::hex << start);
            if (current.rip != expected.rip) std::printf("NATIVE_STEP divergence start=%llx flags=%llx/%llx result=%u\n",start,current.flags.rflags,expected.flags.rflags,unsigned(result));
            ASSERT_EQ(current.rip,expected.rip);
            for (u8 r=0;r<16;++r) {
                if (current.gpr.get64(r) != expected.gpr.get64(r)) std::printf("NATIVE_STEP divergence start=%llx register=%u flags=%llx/%llx bytes=%02x%02x%02x%02x\n",start,unsigned(r),current.flags.rflags,expected.flags.rflags,code[0],code[1],code[2],code[3]);
                ASSERT_EQ(current.gpr.get64(r),expected.gpr.get64(r)) << "register=" << unsigned(r);
            }
            ASSERT_EQ(std::memcmp(&current.sse.xmm,&expected.sse.xmm,sizeof(current.sse.xmm)),0);
            ++steps;
        }
        std::printf("NATIVE_STEP matched=%u final=%llx\n",steps,current.rip);
        ASSERT_GT(steps,0u);
        return;
    }
    // Track both interpreter writes and native stores. This preserves complete
    // memory comparisons without copying the entire captured image per block.
    struct Watch {
        static constexpr u64 base() { return 0x10000; }
        std::vector<u8> dirty = std::vector<u8>((kReservation64 / 4096 + 7) / 8);
        std::vector<u8> armed = std::vector<u8>(dirty.size());
        Watch() { write_watch::register_region(base(), kReservation64 - base(),
            dirty.data(), armed.data(), false); }
        ~Watch() { write_watch::unregister_region(base()); }
        bool changed(GuestAddr a) const {
            for (unsigned p = 0; p < 4; ++p) {
                const auto page = a + p * 4096;
                if (write_watch::test_bit(dirty.data(), (page - base()) / 4096) ||
                    write_watch::test_linear_page(page)) return true;
            }
            return false;
        }
        void clear(const std::vector<Region>& mapped) {
            std::fill(dirty.begin(), dirty.end(), 0);
            for (const auto& r : mapped) write_watch::clear_linear_pages(r.addr, r.addr + r.before.size());
        }
    } watch;
    struct RestoreLinks {
        bool enabled = JitCompiler::jit_link_enabled();
        ~RestoreLinks() { if (enabled) JitCompiler::enable_jit_link(); }
    } restore_links;
    JitCompiler::disable_jit_link();
    std::unordered_map<GuestAddr, std::pair<std::vector<u8>, CompiledBlock*>> compiled_blocks;
    unsigned completed = 0;
    const unsigned budget = std::getenv("VITREO_LIVE_REPLAY_BLOCKS")
        ? std::min(65536ul, std::strtoul(std::getenv("VITREO_LIVE_REPLAY_BLOCKS"), nullptr, 0)) : 256;
    for (; completed < budget; ++completed) {
        const GuestAddr start = current.rip;
        SCOPED_TRACE(::testing::Message() << "block=" << completed << " rip=" << std::hex << start);
        watch.clear(regions);
        BasicBlock block; block.start_addr = start; block.is_64bit = true;
        auto reference = current;
        Interpreter interp(reference, *m_memory);
        ExecResult result = ExecResult::Continue;
        for (unsigned i = 0; i < 32; ++i) {
            std::array<u8, 15> bytes{};
            usize available = 0;
            for (; available < bytes.size(); ++available) {
                auto byte = m_memory->read_u8(reference.rip + available);
                if (!byte) break;
                bytes[available] = byte.value();
            }
            if (!available) break;
            MemoryByteReader reader(bytes.data(), available);
            DecodedInstruction decoded;
            if (decode_instruction(reader, DecodeMode::Mode64, decoded) != DecodeError::Success) break;
            // Read the hardware clock once and share it as an input boundary.
            // Comparing two independent RDTSC executions cannot prove parity.
            if (decoded.opcode == Opcode::RDTSC || decoded.opcode == Opcode::RDTSCP) {
                if (block.instruction_count == 0) {
                    result = interp.step();
                    current = reference;
                }
                break;
            }
            block.instructions.push_back(decoded);
            block.byte_length += decoded.length;
            ++block.instruction_count;
            result = interp.step();
            if (result != ExecResult::Continue) break;
        }
        if (!block.instruction_count && reference.rip != start) {
            std::printf("LIVE_REPLAY shared clock input rip=%llx\n", start);
            continue;
        }
        if (!block.instruction_count) {
            std::printf("LIVE_REPLAY stop unmapped/undecodable rip=%llx blocks=%u\n", start, completed);
            break;
        }
        block.ends_with_branch = result == ExecResult::Branch;
        reference.materialize_lazy_flags();
        for (auto& r : regions) {
            r.written = watch.changed(r.addr);
            if (!r.written) continue;
            ASSERT_TRUE(m_memory->read_bytes(r.addr, r.expected.data(), r.expected.size()));
            ASSERT_TRUE(m_memory->write_bytes(r.addr, r.before.data(), r.before.size()));
        }
        watch.clear(regions);
        std::vector<u8> code_bytes(block.byte_length);
        ASSERT_TRUE(m_memory->read_bytes(start, code_bytes.data(), code_bytes.size()));
        auto& cached = compiled_blocks[start];
        auto* compiled = cached.first == code_bytes ? cached.second : nullptr;
        if (compiled == nullptr) {
            compiled = m_jit->compile(block);
            if (compiled != nullptr) cached = {std::move(code_bytes), compiled};
        }
        if (compiled == nullptr) {
            std::printf("LIVE_REPLAY shared interpreter fallback rip=%llx instructions=%u result=%u next=%llx\n",
                start, block.instruction_count, unsigned(result), reference.rip);
            for (auto& r : regions) {
                if (!r.written) continue;
                ASSERT_TRUE(m_memory->write_bytes(r.addr, r.expected.data(), r.expected.size()));
                r.before = r.expected;
            }
            current = reference;
            if (result != ExecResult::Continue && result != ExecResult::Branch) break;
            continue;
        }
        auto actual = current;
        const auto jr = test::execute_like_dispatcher(*m_jit, *compiled, actual);
        actual.materialize_lazy_flags();
        if (completed < 256 || completed % 256 == 0) std::printf("LIVE_REPLAY block=%u rip=%llx instructions=%u result=%u jit=%u next=%llx flags=%llx/%llx\n",
            completed, start, block.instruction_count, unsigned(result), unsigned(jr), actual.rip,
            reference.flags.rflags, actual.flags.rflags);
        if (result == ExecResult::Exception || actual.pending_raise.active) {
            std::printf("LIVE_REPLAY exception reference=%u address=%llx error=%x jit_pending=%u code=%x address=%llx\n",
                unsigned(interp.context().exception), interp.context().exception_addr,
                interp.context().exception_error, unsigned(actual.pending_raise.active),
                actual.pending_raise.code, actual.pending_raise.args[1]);
        }
        ASSERT_EQ(actual.rip, reference.rip);
        for (u8 r = 0; r < 16; ++r) ASSERT_EQ(actual.gpr.get64(r), reference.gpr.get64(r)) << "register=" << unsigned(r);
        // Diagnostic only: undefined ISA flags can legitimately differ. Stop
        // at the first difference so the exact instruction can be checked
        // against the SDM rather than silently overlooking a defined flag.
        if (std::getenv("VITREO_LIVE_REPLAY_CHECK_FLAGS") &&
            actual.flags.rflags != reference.flags.rflags) {
            std::printf("LIVE_REPLAY flag difference block=%u rip=%llx next=%llx reference=%llx actual=%llx bytes=",
                completed, start, actual.rip, reference.flags.rflags, actual.flags.rflags);
            for (const auto byte : cached.first) std::printf("%02x", unsigned(byte));
            std::printf("\n");
            break;
        }
        ASSERT_EQ(std::memcmp(&actual.sse, &reference.sse, sizeof(actual.sse)), 0);
        for (auto& r : regions) {
            if (!r.written && !watch.changed(r.addr)) continue;
            std::vector<u8> got(r.before.size());
            ASSERT_TRUE(m_memory->read_bytes(r.addr, got.data(), got.size()));
            ASSERT_EQ(got, r.written ? r.expected : r.before) << "memory region=" << std::hex << r.addr;
            r.before = std::move(got);
        }
        current = actual;
        if (result != ExecResult::Continue && result != ExecResult::Branch) break;
        if (current.rip == 0) break;
    }
    std::printf("LIVE_REPLAY completed=%u budget=%u final_rip=%llx\n", completed, budget, current.rip);
    EXPECT_GT(completed, 0u);
}
