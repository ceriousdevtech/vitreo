// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file d3d12_sm5_tokens.hpp
/// @brief Hand-assembled shader model 5.0 / 5.1 token streams in a DXBC
/// container, for tests that need a declared binding shape without fxc.
///
/// Encodings follow the D3D10/D3D11 tokenized program format
/// (d3d11TokenizedProgramFormat.hpp): an opcode token holds the opcode in
/// bits 0-10, opcode-specific control in bits 11-23 and the instruction
/// length in dwords in bits 24-30; an operand token holds the component
/// count (bits 0-1), the selection mode (bits 2-3: mask, swizzle, select-1),
/// the mask / swizzle / component (bits 4-11), the operand type (bits 12-19)
/// and the index dimension (bits 20-21), each index an immediate dword. Every
/// form used here is one fxc emits; tests/oracle_data/d3d12_frame_bench has
/// fxc's tokens for the same declarations and instructions.
///
/// Shader model 5.1 (tests/oracle_data/d3d12_sm51) names a resource, sampler
/// or constant buffer by a range: a declaration's operand has three indices
/// (range id, first and last register) and a register-space dword follows
/// the declaration; an instruction's operand has two (range id, register),
/// three for a constant buffer (range id, register, vector), and fxc emits
/// no extended resource-dimension tokens on sample. Here a range id is its
/// register, which is fxc's numbering for ranges declared in register order.
///
/// The input and output signatures come from an fxc-compiled container (the
/// stage linkage is fxc's), the token stream replaces its SHEX/SHDR chunk, and
/// the container checksum is recomputed. RDEF and STAT are dropped: they
/// describe the original program.

#include "graphics/shaders/dxbc_parser.hpp"

#include <vitreo/common.hpp>

#include <cstring>
#include <initializer_list>
#include <vector>

namespace vitreo::winapi::sm5 {

// D3D10_SB_OPERAND_TYPE
constexpr u32 kTemp = 0;
constexpr u32 kInput = 1;
constexpr u32 kOutput = 2;
constexpr u32 kImm32 = 4;
constexpr u32 kSampler = 6;
constexpr u32 kResource = 7;
constexpr u32 kConstantBuffer = 8;

// D3D10_SB_OPCODE_TYPE / D3D11_SB_OPCODE_TYPE (dxbc_to_spirv_sm4.hpp)
constexpr u32 kAdd = 0;
constexpr u32 kLd = 45;
constexpr u32 kMad = 50;
constexpr u32 kMov = 54;
constexpr u32 kMul = 56;
constexpr u32 kRet = 62;
constexpr u32 kSample = 69;
constexpr u32 kDclResource = 88;
constexpr u32 kDclConstantBuffer = 89;
constexpr u32 kDclSampler = 90;
constexpr u32 kDclInput = 95;
constexpr u32 kDclInputPs = 98;
constexpr u32 kDclOutput = 101;
constexpr u32 kDclOutputSiv = 103;
constexpr u32 kDclTemps = 104;
constexpr u32 kDclGlobalFlags = 106;
constexpr u32 kDclResourceRaw = 161;
constexpr u32 kDclResourceStructured = 162;
constexpr u32 kDclUavRaw = 157;
constexpr u32 kLdRaw = 165;
constexpr u32 kLdStructured = 167;

// D3D10_SB_RESOURCE_DIMENSION (dcl_resource control, bits 11-15)
constexpr u32 kDimBuffer = 1;
constexpr u32 kDimTexture2D = 3;
// D3D10_SB_INTERPOLATION_MODE (dcl_input_ps control, bits 11-14)
constexpr u32 kInterpolationConstant = 1;
constexpr u32 kInterpolationLinear = 2;
// D3D10_SB_NAME for dcl_output_siv
constexpr u32 kNamePosition = 1;
// Return type 0x5555: four components of D3D10_SB_RETURN_TYPE_FLOAT (5).
constexpr u32 kReturnFloat4 = 0x5555u;

/// Version tokens: program type in bits 16-31 (0 pixel, 1 vertex), major in
/// bits 4-7, minor in bits 0-3.
constexpr u32 kPs50 = 0x00000050u;
constexpr u32 kVs50 = 0x00010050u;
constexpr u32 kPs51 = 0x00000051u;
constexpr u32 kVs51 = 0x00010051u;
constexpr u32 kCs50 = 0x00050050u;
constexpr u32 kCs51 = 0x00050051u;

[[nodiscard]] constexpr u32 opcode(u32 op, u32 length, u32 control = 0) {
    return op | (control << 11) | (length << 24);
}
[[nodiscard]] constexpr u32 swizzle(u32 x, u32 y, u32 z, u32 w) {
    return x | (y << 2) | (z << 4) | (w << 6);
}
constexpr u32 kXyzw = swizzle(0, 1, 2, 3);
constexpr u32 kXxxx = swizzle(0, 0, 0, 0);

/// One operand: its token and index dwords.
struct Operand {
    std::vector<u32> words;
};

/// A four-component operand of @p type in mask mode (a destination).
[[nodiscard]] inline Operand dst(u32 type, u32 reg, u32 mask) {
    return {{2u | (mask << 4) | (type << 12) | (1u << 20), reg}};
}
/// A four-component source of @p type, register @p reg, in swizzle mode.
[[nodiscard]] inline Operand src(u32 type, u32 reg, u32 swz) {
    return {{2u | (1u << 2) | (swz << 4) | (type << 12) | (1u << 20), reg}};
}
/// A four-component source of @p type, one component (select-1 mode).
[[nodiscard]] inline Operand sel(u32 type, u32 reg, u32 component) {
    return {{2u | (2u << 2) | (component << 4) | (type << 12) | (1u << 20), reg}};
}
/// cb@p reg[@p index] with a swizzle (two-dimensional index).
[[nodiscard]] inline Operand cb(u32 reg, u32 index, u32 swz) {
    return {{2u | (1u << 2) | (swz << 4) | (kConstantBuffer << 12) | (2u << 20), reg, index}};
}
/// cb@p reg[@p index].component (select-1).
[[nodiscard]] inline Operand cbc(u32 reg, u32 index, u32 component) {
    return {{2u | (2u << 2) | (component << 4) | (kConstantBuffer << 12) | (2u << 20), reg,
             index}};
}
/// l(@p value): a one-component 32-bit immediate.
[[nodiscard]] inline Operand imm(float value) {
    u32 bits = 0;
    std::memcpy(&bits, &value, 4);
    return {{1u | (kImm32 << 12), bits}};
}
[[nodiscard]] inline Operand immu(u32 bits) { return {{1u | (kImm32 << 12), bits}}; }
/// l(@p a, @p b, @p c, @p d): a four-component 32-bit immediate (raw bits).
[[nodiscard]] inline Operand imm4(u32 a, u32 b, u32 c, u32 d) {
    return {{2u | (kImm32 << 12), a, b, c, d}};
}
[[nodiscard]] inline u32 fbits(float value) {
    u32 bits = 0;
    std::memcpy(&bits, &value, 4);
    return bits;
}
/// Shader model 5.1: source of @p type, range @p id register @p reg.
[[nodiscard]] inline Operand src51(u32 type, u32 id, u32 reg, u32 swz) {
    return {{2u | (1u << 2) | (swz << 4) | (type << 12) | (2u << 20), id, reg}};
}
/// Shader model 5.1: cb@p id[@p reg][@p index] with a swizzle.
[[nodiscard]] inline Operand cb51(u32 id, u32 reg, u32 index, u32 swz) {
    return {{2u | (1u << 2) | (swz << 4) | (kConstantBuffer << 12) | (3u << 20), id, reg,
             index}};
}
/// Shader model 5.1: cb@p id[@p reg][@p index].component (select-1).
[[nodiscard]] inline Operand cbc51(u32 id, u32 reg, u32 index, u32 component) {
    return {{2u | (2u << 2) | (component << 4) | (kConstantBuffer << 12) | (3u << 20), id,
             reg, index}};
}
/// A resource or sampler register as a declaration names it (no
/// components).
[[nodiscard]] inline Operand decl_reg(u32 type, u32 reg) {
    return {{(type << 12) | (1u << 20), reg}};
}

/// A token stream under construction: version, length, then instructions.
class Program {
public:
    explicit Program(u32 version) : m_words{version, 0u} {}

    /// An instruction of @p op (with @p control) over @p operands; its
    /// length is computed.
    void op(u32 code, std::initializer_list<Operand> operands, u32 control = 0) {
        u32 length = 1;
        for (const Operand& operand : operands) length += static_cast<u32>(operand.words.size());
        m_words.push_back(opcode(code, length, control));
        for (const Operand& operand : operands) {
            m_words.insert(m_words.end(), operand.words.begin(), operand.words.end());
        }
    }
    void raw(std::initializer_list<u32> words) { m_words.insert(m_words.end(), words); }

    /// Shader model 5.1 or later (the version token's major and minor).
    [[nodiscard]] bool sm51() const {
        const u32 major = (m_words[0] >> 4) & 0xFu;
        return major > 5 || (major == 5 && (m_words[0] & 0xFu) >= 1);
    }

    void global_flags_refactoring_allowed() { raw({0x0100086Au}); }
    // The declarations below name register @p reg in space 0; at 5.1 its
    // range is CB/T/S/U@p reg[@p reg:@p reg].
    void dcl_constant_buffer(u32 reg, u32 vectors) {
        // dcl_constantbuffer cb#[vectors], immediateIndexed
        if (sm51()) {
            raw({opcode(kDclConstantBuffer, 7), 0x00308E46u, reg, reg, reg, vectors, 0u});
        } else {
            raw({opcode(kDclConstantBuffer, 4), 0x00208E46u, reg, vectors});
        }
    }
    void dcl_sampler(u32 reg) {
        if (sm51()) {
            raw({opcode(kDclSampler, 6), 0x00306E46u, reg, reg, reg, 0u});
        } else {
            raw({opcode(kDclSampler, 3), 0x00106000u, reg});
        }
    }
    void dcl_texture2d(u32 reg) { dcl_typed(reg, kDimTexture2D); }
    void dcl_typed_buffer(u32 reg) { dcl_typed(reg, kDimBuffer); }
    void dcl_structured(u32 reg, u32 stride) {
        if (sm51()) {
            raw({opcode(kDclResourceStructured, 7), 0x00307E46u, reg, reg, reg, stride, 0u});
        } else {
            raw({opcode(kDclResourceStructured, 4), 0x00107000u, reg, stride});
        }
    }
    void dcl_raw(u32 reg) {
        if (sm51()) {
            raw({opcode(kDclResourceRaw, 6), 0x00307E46u, reg, reg, reg, 0u});
        } else {
            raw({opcode(kDclResourceRaw, 3), 0x00107000u, reg});
        }
    }
    /// dcl_uav_raw u@p reg.
    void dcl_uav_raw(u32 reg) {
        if (sm51()) {
            raw({opcode(kDclUavRaw, 6), 0x0031EE46u, reg, reg, reg, 0u});
        } else {
            raw({opcode(kDclUavRaw, 3), 0x0011E000u, reg});
        }
    }
    void dcl_input(u32 reg, u32 mask) {
        raw({opcode(kDclInput, 3), 2u | (mask << 4) | (kInput << 12) | (1u << 20), reg});
    }
    void dcl_input_ps(u32 reg, u32 mask, u32 interpolation) {
        raw({opcode(kDclInputPs, 3, interpolation),
             2u | (mask << 4) | (kInput << 12) | (1u << 20), reg});
    }
    void dcl_output(u32 reg, u32 mask) {
        raw({opcode(kDclOutput, 3), 2u | (mask << 4) | (kOutput << 12) | (1u << 20), reg});
    }
    void dcl_output_position(u32 reg) {
        raw({opcode(kDclOutputSiv, 4), 0x001020F2u, reg, kNamePosition});
    }
    void dcl_temps(u32 count) { raw({opcode(kDclTemps, 2), count}); }

    /// sample r@p dst.xyzw, @p coord, t@p texture.xyzw, s@p sampler, in
    /// fxc's form: at 5.0 the extended opcode tokens name the resource
    /// dimension (Texture2D) and its return type (float x4).
    void sample(Operand dest, Operand coord, u32 texture, u32 sampler) {
        if (sm51()) {
            op(kSample, {std::move(dest), std::move(coord),
                         src51(kResource, texture, texture, kXyzw),
                         Operand{{(kSampler << 12) | (2u << 20), sampler, sampler}}});
            return;
        }
        u32 length = 3 + static_cast<u32>(dest.words.size() + coord.words.size()) + 2 + 2;
        m_words.push_back(opcode(kSample, length) | 0x80000000u);
        m_words.push_back(0x800000C2u);  // resource dimension: Texture2D (continued)
        m_words.push_back(0x00155543u);  // return type: float x4
        m_words.insert(m_words.end(), dest.words.begin(), dest.words.end());
        m_words.insert(m_words.end(), coord.words.begin(), coord.words.end());
        const Operand t = src(kResource, texture, kXyzw);
        m_words.insert(m_words.end(), t.words.begin(), t.words.end());
        m_words.push_back(0x00106000u);
        m_words.push_back(sampler);
    }
    void ret() { raw({opcode(kRet, 1)}); }

private:
    void dcl_typed(u32 reg, u32 dimension) {
        if (sm51()) {
            raw({opcode(kDclResource, 7, dimension), 0x00307E46u, reg, reg, reg, kReturnFloat4,
                 0u});
        } else {
            raw({opcode(kDclResource, 4, dimension), 0x00107000u, reg, kReturnFloat4});
        }
    }

public:

    [[nodiscard]] std::vector<u32> finish() {
        m_words[1] = static_cast<u32>(m_words.size());
        return m_words;
    }

private:
    std::vector<u32> m_words;
};

constexpr u32 kFourccShex = 0x58454853u;  // "SHEX"
constexpr u32 kFourccShdr = 0x52444853u;  // "SHDR"

struct Chunk {
    u32 fourcc{0};
    std::vector<u8> data;
};

/// The chunks of DXBC container @p blob.
[[nodiscard]] inline std::vector<Chunk> container_chunks(const unsigned char* blob, usize size) {
    std::vector<Chunk> out;
    if (size < 32) return out;
    u32 count = 0;
    std::memcpy(&count, blob + 28, 4);
    for (u32 i = 0; i < count && 32 + 4 * i + 4 <= size; ++i) {
        u32 offset = 0;
        std::memcpy(&offset, blob + 32 + 4 * i, 4);
        if (offset + 8 > size) break;
        Chunk c;
        u32 bytes = 0;
        std::memcpy(&c.fourcc, blob + offset, 4);
        std::memcpy(&bytes, blob + offset + 4, 4);
        if (offset + 8 + bytes > size) break;
        c.data.assign(blob + offset + 8, blob + offset + 8 + bytes);
        out.push_back(std::move(c));
    }
    return out;
}

/// The first input ("ISG") or output ("OSG") signature chunk of @p blob.
[[nodiscard]] inline Chunk signature_chunk(const unsigned char* blob, usize size, bool input) {
    for (Chunk& c : container_chunks(blob, size)) {
        const u32 prefix = c.fourcc & 0x00FFFFFFu;
        if (prefix == (input ? 0x00475349u : 0x0047534Fu)) return c;  // "ISG" / "OSG"
    }
    return {};
}

/// A container of @p chunks with its checksum.
[[nodiscard]] inline std::vector<u8> make_container(const std::vector<Chunk>& chunks) {
    const auto put = [](std::vector<u8>& to, u32 v) {
        for (int i = 0; i < 4; ++i) to.push_back(static_cast<u8>(v >> (8 * i)));
    };
    u32 at = 32u + 4u * static_cast<u32>(chunks.size());
    std::vector<u32> offsets;
    for (const Chunk& c : chunks) {
        offsets.push_back(at);
        at += 8u + static_cast<u32>(c.data.size());
    }
    std::vector<u8> blob;
    put(blob, 0x43425844u);  // "DXBC"
    for (int i = 0; i < 4; ++i) put(blob, 0u);
    put(blob, 1u);
    put(blob, at);
    put(blob, static_cast<u32>(chunks.size()));
    for (const u32 offset : offsets) put(blob, offset);
    for (const Chunk& c : chunks) {
        put(blob, c.fourcc);
        put(blob, static_cast<u32>(c.data.size()));
        blob.insert(blob.end(), c.data.begin(), c.data.end());
    }
    u8 hash[16]{};
    ::vitreo::graphics::dxbc_container_checksum(blob.data(), at, hash);
    std::memcpy(blob.data() + 4, hash, sizeof(hash));
    return blob;
}

/// @p tokens in a container whose input signature is @p inputs' and output
/// signature @p outputs' (fxc containers).
[[nodiscard]] inline std::vector<u8> shader(const unsigned char* inputs, usize inputs_size,
                                            const unsigned char* outputs, usize outputs_size,
                                            const std::vector<u32>& tokens) {
    std::vector<Chunk> chunks;
    chunks.push_back(signature_chunk(inputs, inputs_size, true));
    chunks.push_back(signature_chunk(outputs, outputs_size, false));
    Chunk code;
    code.fourcc = kFourccShex;
    code.data.resize(tokens.size() * 4);
    std::memcpy(code.data.data(), tokens.data(), code.data.size());
    chunks.push_back(std::move(code));
    return make_container(chunks);
}

/// The SHEX/SHDR tokens of fxc container @p blob.
[[nodiscard]] inline std::vector<u32> program_tokens(const unsigned char* blob, usize size) {
    for (const Chunk& c : container_chunks(blob, size)) {
        if (c.fourcc != kFourccShex && c.fourcc != kFourccShdr) continue;
        std::vector<u32> words(c.data.size() / 4);
        std::memcpy(words.data(), c.data.data(), words.size() * 4);
        return words;
    }
    return {};
}

}  // namespace vitreo::winapi::sm5
