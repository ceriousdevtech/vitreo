// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include "bcrypt.hpp"

namespace vitreo::winapi::inline bcrypt::ecc_host {

using Key = BcryptManager::EccKeyContext;

[[nodiscard]] bool generate_ecdsa(u32 bits, Key& key);
[[nodiscard]] bool load_ecdsa(u32 bits, std::span<const u8> private_blob, Key& key);
[[nodiscard]] std::optional<std::vector<u8>> ecdsa_blob(const Key& key,
                                                        std::u16string_view type);
[[nodiscard]] std::optional<std::vector<u8>> sign(const Key& key,
                                                   const std::vector<u8>& digest);
[[nodiscard]] std::optional<bool> verify(const Key& key, const std::vector<u8>& digest,
                                            const std::vector<u8>& signature);

} // namespace vitreo::winapi::bcrypt::ecc_host
