#pragma once

/// @file guest_mapped_reader.hpp
/// @brief ByteReader over a mapped GuestMemory window.
///
/// Intel SDM Vol. 2: an x86 instruction is at most 15 bytes. Prefetch a
/// contiguous mapped window so a cold basic-block decode is one host_ptr,
/// not one lookup per instruction. Callers that decode a whole block should
/// reuse one reader; the window refills at page boundaries.

#include "core/cpu/decode/decoder.hpp"
#include "core/memory/guest_memory.hpp"
#include <vitreo/hash.hpp>

#include <cstring>
#include <memory>
#include <new>

namespace vitreo::cpu {

class GuestMappedByteReader final : public ByteReader {
public:
    static constexpr usize kDefaultWindow = 1024;
    static constexpr usize kMaxInsn = kMaxInstructionLength;

    GuestMappedByteReader(GuestMemory& memory, u64 address,
                          usize window = kDefaultWindow) noexcept
        : m_memory(memory), m_start(address), m_buf_base(address),
          m_window(window < kMaxInsn ? kMaxInsn : window) {
        if (m_window > sizeof(m_buf)) m_window = sizeof(m_buf);
        fill_window(address);
    }

    [[nodiscard]] bool read_u8(u8& out) noexcept override {
        const u64 abs = m_start + m_pos;
        if (in_window(abs)) {
            out = m_buf[abs - m_buf_base];
            ++m_pos;
            return true;
        }
        fill_window(abs);
        if (in_window(abs)) {
            out = m_buf[abs - m_buf_base];
            ++m_pos;
            return true;
        }
        auto result = m_memory.fetch_u8(static_cast<GuestAddr>(abs));
        if (!result) return false;
        out = result.value();
        ++m_pos;
        return true;
    }

    [[nodiscard]] usize position() const noexcept override { return m_pos; }

    /// Go on @p n bytes further. The next read checks that address.
    [[nodiscard]] bool skip(usize n) noexcept { m_pos += n; return true; }

    /// FNV-1a of the first @p size bytes from the start address as this reader
    /// took them from memory, whatever was written there since. False when it
    /// does not have them all: some were skipped past the window's end, or
    /// lie where only single bytes could be fetched.
    [[nodiscard]] bool hash_read(usize size, u64& out) const noexcept {
        const u64 end = m_start + size;
        if (!m_hash_whole || end < m_buf_base || end > m_buf_base + m_len) return false;
        out = fnv1a64_bytes(m_buf, static_cast<usize>(end - m_buf_base), m_hash);
        return true;
    }

    // Decoding records displacements, not resolved targets. Match the mode
    // and every consumed byte in this fetch-checked snapshot before reuse.
    // A shorter window may refill m_buf, so delegate without saving a pointer.
    [[nodiscard]] DecodeError decode_cached(DecodeMode mode, DecodedInstruction& out) noexcept {
        struct Entry {
            u8 bytes[kMaxInsn];
            DecodeMode mode;
            DecodedInstruction instr;
        };
        // Only threads that decode allocate the table.
        static thread_local const std::unique_ptr<Entry[]> table{
            new (std::nothrow) Entry[256]{}};
        const u64 addr = m_start + m_pos;
        if (!table || !in_window(addr) || m_len - (addr - m_buf_base) < kMaxInsn)
            return decode_instruction(*this, mode, out);
        const u8* p = m_buf + (addr - m_buf_base);
        auto& e = table[(p[0] ^ (p[1] * 31u) ^ (p[2] * 17u)) & 255];
        if (e.instr.length && e.mode == mode && !std::memcmp(p, e.bytes, e.instr.length)) {
            m_pos += e.instr.length;
            out = e.instr;
            return DecodeError::Success;
        }
        const auto before = m_pos;
        const auto result = decode_instruction(*this, mode, out);
        if (result == DecodeError::Success && out.length && out.length <= kMaxInsn &&
            m_pos - before == out.length) {
            e.mode = mode;
            e.instr = out;
            std::memcpy(e.bytes, p, out.length);
        }
        return result;
    }

private:
    [[nodiscard]] bool in_window(u64 abs) const noexcept {
        return m_len != 0 && abs >= m_buf_base && abs < m_buf_base + m_len;
    }

    void fill_window(u64 abs) noexcept {
        // hash_read: what leaves the window goes into the running hash.
        if (m_hash_whole && abs >= m_buf_base && abs <= m_buf_base + m_len) {
            m_hash = fnv1a64_bytes(m_buf, static_cast<usize>(abs - m_buf_base), m_hash);
        } else {
            m_hash_whole = false;
        }
        m_buf_base = abs;
        m_len = 0;
        usize page_left = 0x1000u - static_cast<usize>(abs & 0xFFFu);
        usize n = page_left < m_window ? page_left : m_window;
        if (n < kMaxInsn) n = kMaxInsn;
        if (!m_memory.fetch_bytes(static_cast<GuestAddr>(abs), m_buf, n)) {
            if (n == kMaxInsn) return;
            n = kMaxInsn;
            if (!m_memory.fetch_bytes(static_cast<GuestAddr>(abs), m_buf, n)) return;
        }
        m_len = n;
    }

    GuestMemory& m_memory;
    u64 m_start;
    u64 m_buf_base;
    usize m_pos{0};
    usize m_len{0};
    usize m_window;
    u64 m_hash{kFnv1a64OffsetBasis};  ///< of [m_start, m_buf_base)
    bool m_hash_whole{true};
    u8 m_buf[kDefaultWindow];
};

}  // namespace vitreo::cpu
