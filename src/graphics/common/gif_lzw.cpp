// SPDX-License-Identifier: LGPL-2.1-only
#include "gif_lzw.hpp"

#include <cstring>

namespace vitreo::graphics {

bool gif_lzw_decode(std::span<const u8> data, u8 min_size, usize count, std::vector<u8>& out) {
    if (min_size < 2 || min_size > 11) return false;
    const u32 clear = 1u << min_size, eoi = clear + 1;
    std::vector<u16> prefix(4096);
    std::vector<u8> suffix(4096), stack;
    u32 size = min_size + 1, next = eoi + 1, prev = 0xFFFF;
    u8 first = 0;
    u32 acc = 0, nbits = 0;
    out.clear();
    for (usize i = 0; i < data.size() && out.size() < count; ++i) {
        acc |= u32{data[i]} << nbits;
        nbits += 8;
        while (nbits >= size && out.size() < count) {
            u32 code = acc & ((1u << size) - 1);
            acc >>= size;
            nbits -= size;
            if (code == clear) { size = min_size + 1; next = eoi + 1; prev = 0xFFFF; continue; }
            if (code == eoi) return true;
            if (prev == 0xFFFF) {
                if (code >= clear) return false;
                out.push_back(static_cast<u8>(code));
                first = static_cast<u8>(code);
                prev = code;
                continue;
            }
            if (code > next) return false;
            u32 c = code;
            stack.clear();
            if (code == next) { stack.push_back(first); c = prev; }
            while (c >= clear) { if (c >= 4096) return false; stack.push_back(suffix[c]); c = prefix[c]; }
            stack.push_back(static_cast<u8>(c));
            first = static_cast<u8>(c);
            for (auto it = stack.rbegin(); it != stack.rend(); ++it) out.push_back(*it);
            if (next < 4096) {
                prefix[next] = static_cast<u16>(prev);
                suffix[next] = first;
                ++next;
                if (next == (1u << size) && size < 12) ++size;
            }
            prev = code;
        }
    }
    return true;
}

void gif_deinterlace(std::vector<u8>& indices, usize width, usize height) {
    static constexpr usize start[4] = {0, 4, 2, 1}, step[4] = {8, 8, 4, 2};
    if (!width) return;
    std::vector<u8> rows(indices.size());
    usize source = 0;
    for (usize pass = 0; pass < 4; ++pass)
        for (usize y = start[pass]; y < height; y += step[pass], ++source)
            std::memcpy(rows.data() + y * width, indices.data() + source * width, width);
    indices.swap(rows);
}

}  // namespace vitreo::graphics
