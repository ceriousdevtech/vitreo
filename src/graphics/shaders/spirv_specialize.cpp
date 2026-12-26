// SPDX-License-Identifier: LGPL-2.1-only
#include "graphics/shaders/spirv_specialize.hpp"

#include <spirv.hpp>

#include <cstring>
#include <unordered_map>

namespace vitreo::graphics {

SpecializeResult apply_specialization(std::span<const u32> words, std::span<const Specialization> values) {
    SpecializeResult result;
    if (words.size() < 5 || words[0] != spv::MagicNumber) {
        result.failure = "not a SPIR-V module";
        return result;
    }
    // SpecId of each id, and each type's bit width (OpTypeInt / OpTypeFloat).
    std::unordered_map<u32, u32> spec_id, width;
    std::unordered_map<u32, bool> is_signed;
    for (usize at = 5; at < words.size();) {
        const u32 count = words[at] >> spv::WordCountShift;
        const auto op = static_cast<spv::Op>(words[at] & spv::OpCodeMask);
        if (!count || at + count > words.size()) {
            result.failure = "truncated instruction stream";
            return result;
        }
        if (op == spv::OpDecorate && count >= 4 && words[at + 2] == spv::DecorationSpecId) spec_id[words[at + 1]] = words[at + 3];
        if ((op == spv::OpTypeInt || op == spv::OpTypeFloat) && count >= 3) width[words[at + 1]] = words[at + 2];
        if (op == spv::OpTypeInt && count >= 4) is_signed[words[at + 1]] = words[at + 3] != 0;
        at += count;
    }
    std::unordered_map<u32, const Specialization*> by_id;
    for (const auto& value : values) by_id[value.constant_id] = &value;
    result.words.assign(words.begin(), words.end());
    for (usize at = 5; at < result.words.size();) {
        u32& head = result.words[at];
        const u32 count = head >> spv::WordCountShift;
        const auto op = static_cast<spv::Op>(head & spv::OpCodeMask);
        if ((op == spv::OpSpecConstant || op == spv::OpSpecConstantTrue || op == spv::OpSpecConstantFalse) && count >= 3) {
            const u32 id = result.words[at + 2];
            const auto sid = spec_id.find(id);
            const auto value = sid == spec_id.end() ? by_id.end() : by_id.find(sid->second);
            if (value != by_id.end()) {
                const auto& bytes = value->second->bytes;
                if (op == spv::OpSpecConstant) {
                    const u32 type = result.words[at + 1];
                    const auto type_width = width.find(type);
                    const u32 bits = type_width == width.end() ? 32 : type_width->second;
                    const u32 literal_words = bits > 32 ? bits / 32 : 1;
                    // VUID-VkSpecializationMapEntry-constantID-00776: the size matches.
                    if (bytes.size() * 8 != bits || count != 3 + literal_words) {
                        result.words.clear();
                        result.failure = "a specialization entry's size does not match its constant";
                        return result;
                    }
                    if (bits < 32) {
                        // SPIR-V "Literal": a narrower value sits in the low-order bits, and a
                        // signed integer is sign-extended through the word.
                        u32 value = 0;
                        std::memcpy(&value, bytes.data(), bytes.size());
                        const auto sign = is_signed.find(type);
                        if (sign != is_signed.end() && sign->second && (value >> (bits - 1)) & 1u) value |= ~0u << bits;
                        result.words[at + 3] = value;
                    } else {
                        std::memcpy(&result.words[at + 3], bytes.data(), bytes.size());
                    }
                } else {
                    if (bytes.size() != 4) {
                        result.words.clear();
                        result.failure = "a boolean specialization is not a VkBool32";
                        return result;
                    }
                    u32 flag;
                    std::memcpy(&flag, bytes.data(), 4);
                    const auto op_new = flag ? spv::OpSpecConstantTrue : spv::OpSpecConstantFalse;
                    head = (count << spv::WordCountShift) | op_new;
                }
            }
        }
        at += count;
    }
    return result;
}

} // namespace vitreo::graphics
