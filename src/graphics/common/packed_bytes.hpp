// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file packed_bytes.hpp
/// @brief Translated shader text and bytecode as pipelines keep them:
///        compressed, and one copy for every holder in the process.
///
/// A program may create tens of thousands of pipelines over tens of
/// thousands of distinct shaders and draw with few of them. What a pipeline
/// keeps of its shaders is read when its Metal functions are compiled and
/// when a draw needs another variant, and otherwise never again. The first
/// 64 MB stay in memory; what comes after them goes to a temporary file that
/// has no name and ends with the process.
///
/// The thread that brings content in does not wait for the packing: a copy
/// is plain until the background worker (background_work.hpp) has packed it.
/// Content that was read from the translation cache is not packed again; its
/// copy is the compressed block the cache had.

#include <vitreo/common.hpp>

#include <os/lock.h>

#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace vitreo::graphics {

/// Where content already is in compressed form: a part of what an LZ4 block
/// (Apple's COMPRESSION_LZ4) decodes to.
struct StoredSlice {
    std::vector<u8> lz4;
    usize decoded{0};  ///< bytes the block decodes to; 0: there is no block
    usize offset{0};   ///< of the content in them
};

class PackedBytes {
public:
    /// A plain copy; pack() packs it.
    explicit PackedBytes(std::shared_ptr<const std::string> content);
    /// @p size bytes of what @p stored decodes to.
    PackedBytes(usize size, const StoredSlice& stored);
    ~PackedBytes();
    PackedBytes(const PackedBytes&) = delete;
    PackedBytes& operator=(const PackedBytes&) = delete;
    /// The content, unpacked now.
    [[nodiscard]] std::string str() const;
    [[nodiscard]] std::vector<u8> bytes() const;
    /// The unpacked size.
    [[nodiscard]] usize size() const { return m_size; }
    /// What is kept: the content's size while it is plain.
    [[nodiscard]] usize packed_size() const;
    [[nodiscard]] bool holds(std::string_view content) const;
    /// Replaces the plain copy; once, by one thread. @p quick packs with LZ4
    /// in a tenth of the time and to about 1.7 times the size.
    void pack(bool quick);

private:
    enum class Form : u8 { Raw, Lzfse, Lz4 };
    [[nodiscard]] std::shared_ptr<const std::string> plain() const;
    void keep(const u8* packed, usize size, Form form);
    void unpack(u8* out) const;
    /// Guards m_plain. The members after it are written before m_plain goes
    /// and read only once it is gone.
    mutable os_unfair_lock m_lock = OS_UNFAIR_LOCK_INIT;
    Form m_form{Form::Raw};
    std::shared_ptr<const std::string> m_plain;
    std::unique_ptr<u8[]> m_packed;  ///< null when it is in the file
    u64 m_file_offset{0};
    usize m_packed_size{0};
    usize m_size{0};
    /// The content's place in what the packed bytes decode to.
    usize m_decoded_size{0};
    usize m_offset{0};
};

/// The process's one copy of @p content: a live one when there is one, else a
/// new one. It is freed with its last holder.
[[nodiscard]] std::shared_ptr<const PackedBytes> intern_packed(std::string_view content);
[[nodiscard]] std::shared_ptr<const PackedBytes> intern_packed(std::string&& content);
/// The same for content that @p stored holds too.
[[nodiscard]] std::shared_ptr<const PackedBytes> intern_packed(std::string_view content,
                                                               const StoredSlice& stored);

/// Where the live copies are.
struct PackedUsage {
    u64 plain_bytes{0};  ///< not packed yet
    u64 memory_bytes{0};
    u64 file_bytes{0};  ///< whole 4 KB blocks
    u64 file_size{0};
};
[[nodiscard]] PackedUsage packed_usage();
/// What stays in memory before the file is used; returns the old limit.
u64 set_packed_memory_limit_for_test(u64 bytes);

}  // namespace vitreo::graphics
