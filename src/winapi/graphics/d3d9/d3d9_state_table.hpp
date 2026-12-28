#pragma once

/// @file d3d9_state_table.hpp
/// @brief The set values of one D3D9 state enumeration (D3DRENDERSTATETYPE,
///        D3DTEXTURESTAGESTATETYPE, D3DSAMPLERSTATETYPE), indexed by state.
///
/// A renderer sets sampler and render states several times per draw, most of
/// them to the value they already have, and every draw compares or copies the
/// whole table: a flat array makes each of these a few loads. A state that was
/// never set is absent, so that its reader supplies the default.

#include <vitreo/common.hpp>

#include <array>
#include <bit>
#include <map>

namespace vitreo::winapi::inline d3d9 {

/// @tparam Capacity one past the highest state the enumeration defines,
///         rounded up. A state beyond it is kept as well, just not as fast.
template <u32 Capacity>
class D3d9StateTable {
public:
    /// The value of @p state, or null while it was never set.
    [[nodiscard]] const u32* find(u32 state) const noexcept {
        if (state < Capacity) [[likely]] {
            return has(state) ? &m_values[state] : nullptr;
        }
        const auto found = m_undefined.find(state);
        return found != m_undefined.end() ? &found->second : nullptr;
    }

    /// Set @p state; whether that changed the table.
    bool set(u32 state, u32 value) {
        if (state < Capacity) [[likely]] {
            if (has(state) && m_values[state] == value) return false;
            m_present[state / 64] |= u64{1} << (state % 64);
            m_values[state] = value;
            return true;
        }
        const auto [entry, added] = m_undefined.try_emplace(state, value);
        if (!added && entry->second == value) return false;
        entry->second = value;
        return true;
    }

    /// Every state set, in ascending order: @p visit(state, value).
    template <typename Visit>
    void for_each(Visit&& visit) const {
        for (u32 word = 0; word < m_present.size(); ++word) {
            for (u64 left = m_present[word]; left != 0; left &= left - 1) {
                const u32 state =
                    word * 64 + static_cast<u32>(std::countr_zero(left));
                visit(state, m_values[state]);
            }
        }
        for (const auto& [state, value] : m_undefined) visit(state, value);
    }

    [[nodiscard]] usize size() const noexcept {
        usize count = m_undefined.size();
        for (const u64 word : m_present) {
            count += static_cast<usize>(std::popcount(word));
        }
        return count;
    }

    void clear() noexcept { *this = {}; }

    /// The same states set to the same values.
    [[nodiscard]] bool operator==(const D3d9StateTable&) const = default;

private:
    [[nodiscard]] bool has(u32 state) const noexcept {
        return ((m_present[state / 64] >> (state % 64)) & 1u) != 0;
    }

    std::array<u64, (Capacity + 63) / 64> m_present{};
    /// 0 where the state is absent, so that equal tables have equal arrays.
    std::array<u32, Capacity> m_values{};
    std::map<u32, u32> m_undefined;
};

/// D3DRS_* end at 209 (D3DRS_BLENDOPALPHA), D3DTSS_* at 32
/// (D3DTSS_CONSTANT), D3DSAMP_* at 13 (D3DSAMP_DMAPOFFSET).
using D3d9RenderStates = D3d9StateTable<256>;
using D3d9TextureStageStates = D3d9StateTable<64>;
using D3d9SamplerStates = D3d9StateTable<16>;

} // namespace vitreo::winapi::d3d9
