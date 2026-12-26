// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include <vitreo/common.hpp>

#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace vitreo::winapi::inline ncrypt {

enum class KeyStoreResult { Success, Missing, Failure };

/// One locked software-KSP container in the host-only capsule runtime tree.
/// The caller seals and authenticates the record before writing it here.
class KeyStoreFile {
public:
    KeyStoreFile(const std::string& capsule_root, std::span<const u8> identity);
    ~KeyStoreFile();
    KeyStoreFile(const KeyStoreFile&) = delete;
    KeyStoreFile& operator=(const KeyStoreFile&) = delete;

    [[nodiscard]] KeyStoreResult read(std::vector<u8>& out) const;
    [[nodiscard]] KeyStoreResult write(std::span<const u8> record) const;
    [[nodiscard]] KeyStoreResult erase() const;

private:
    int m_directory{-1};
    int m_lock{-1};
    std::string m_name;
};

[[nodiscard]] std::string key_store_digest(std::span<const u8> bytes);

} // namespace vitreo::winapi::ncrypt
