// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file d3d12_drawn_pipelines.hpp
/// @brief The pipelines a program used in its earlier runs.
///
/// An engine creates every pipeline it might draw with and draws with a few
/// percent of them. Which ones is only known from the runs before: this list
/// keeps their digests (PipelineState::cache_digest) in a small file per
/// program beside the shader caches, and the build pool compiles a listed
/// pipeline before the rest. One that is drawn through several Metal
/// pipelines has an entry for each of those too.
///
/// The file is a hint. A missing, cut short or damaged one costs the order of
/// the compiles and nothing else, and it can be deleted at any time.

#include <vitreo/common.hpp>

#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

namespace vitreo::winapi::inline d3d12 {

class DrawnPipelineList {
public:
    /// 16 bytes each on disk. Past it the ones not used for longest go.
    static constexpr usize MAX_ENTRIES = 32768;

    /// This program's list. Its new entries are written in batches, some
    /// seconds after they were noted, on a background queue.
    static DrawnPipelineList& instance();

    /// The list in @p path, read now. Empty: nothing is known or kept.
    /// Written by flush() only.
    explicit DrawnPipelineList(std::string path);
    DrawnPipelineList(const DrawnPipelineList&) = delete;
    DrawnPipelineList& operator=(const DrawnPipelineList&) = delete;

    /// What variant @p key of the pipeline @p digest is listed under.
    [[nodiscard]] static constexpr u64 variant(u64 digest, u64 key) noexcept {
        const u64 mixed = (digest ^ (key + 1)) * 0x9E3779B97F4A7C15ull;
        return mixed ^ (mixed >> 32);
    }
    /// An earlier run used the pipeline. Takes no lock.
    [[nodiscard]] bool listed(u64 digest) const { return m_known.contains(digest); }
    /// Entries read from the file.
    [[nodiscard]] usize size() const noexcept { return m_known.size(); }
    /// This run uses the pipeline (once per pipeline, not per draw).
    void note(u64 digest);
    /// Writes what was noted since the last time.
    void flush();

private:
    void rewrite();

    const std::string m_path;
    bool m_writes_itself{false};
    /// The file's entries, oldest first; fixed once read.
    std::vector<u64> m_order;
    std::unordered_set<u64> m_known;
    std::mutex m_mutex;
    /// Used in this run; `m_pending`: of those, not in the file yet.
    std::unordered_set<u64> m_used;
    std::vector<u64> m_pending;
    std::vector<u64> m_added;
    bool m_flush_scheduled{false};
    /// The file must be written whole: it is missing, damaged or too long.
    bool m_rewrite{false};
};

}  // namespace vitreo::winapi::inline d3d12
