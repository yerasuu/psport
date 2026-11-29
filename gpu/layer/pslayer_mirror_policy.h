// SPDX-License-Identifier: GPL-2.0-or-later
// psport layer: when a mirror is worth making again over its valid blocks only, and from which
// of its valid runs (BufferCache::LayerCompactMirrors). Pure: no Vulkan, no guest.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace PsLayer::MirrorPolicy {

/// A run of blocks [first, end).
struct Run {
    std::uint64_t first = 0;
    std::uint64_t end = 0;
};

inline constexpr std::uint64_t CB_MIN_WASTE = 1ull << 20;
inline constexpr std::uint64_t CB_MAX_WASTE = 8ull << 20;
/// The waste one extra mirror must free: below it, the copy and the extra binding range cost more.
inline constexpr std::uint64_t CB_SEGMENT_PAYS = 1ull << 20;
/// A mirror cut into many pieces costs more to bind than its holes free.
inline constexpr std::uint32_t MAX_SEGMENTS = 8;
/// After a pass that freed nothing: the same mirrors would fail the same way until their waste
/// grows, and each retry scans every mirror and may try VRAM allocations that cannot succeed.
inline constexpr std::uint32_t RETRY_SECONDS = 30;

/// The waste (bytes without valid blocks) a mirror of `cb_mirror` needs before it is made again:
/// a quarter of it, 1 to 8 MiB. A fixed 8 MiB never compacted the mirrors of 8 MiB or less (223
/// mirrors of 7.8 MiB held 612 MiB of waste between them, SrShadowy's measurement).
inline std::uint64_t ComputeMinWaste(std::uint64_t cb_mirror) {
    return std::clamp(cb_mirror / 4, CB_MIN_WASTE, CB_MAX_WASTE);
}

/// The smallest hole between two valid runs worth a mirror boundary: a thirty-second of the
/// mirror, 256 KiB to 4 MiB.
inline std::uint64_t ComputeMinHole(std::uint64_t cb_mirror) {
    return std::clamp(cb_mirror / 32, std::uint64_t{256} << 10, std::uint64_t{4} << 20);
}

/// The segments a mirror is made again from. `runs` are its valid runs, sorted and disjoint. The
/// head and the tail always come off (no extra mirror); the biggest holes of at least `cb_min_hole`
/// are split out while there are at most MAX_SEGMENTS pieces and the holes split so far free
/// CB_SEGMENT_PAYS per extra piece. Every valid block stays inside a segment.
inline std::vector<Run> SplitIntoSegments(const std::vector<Run>& runs, std::uint32_t block_shift,
                                          std::uint64_t cb_min_hole) {
    std::vector<Run> segments;
    if (runs.empty()) {
        return segments;
    }
    const auto cb_hole = [&](std::size_t i) {
        return (runs[i + 1].first - runs[i].end) << block_shift;
    };
    std::vector<std::size_t> holes;
    for (std::size_t i = 0; i + 1 < runs.size(); ++i) {
        if (cb_hole(i) >= cb_min_hole) {
            holes.push_back(i);
        }
    }
    std::ranges::sort(holes, std::greater{}, cb_hole);
    std::vector<bool> is_split(runs.size(), false);
    std::uint64_t cb_freed = 0;
    std::uint32_t c_pieces = 1;
    for (const std::size_t i : holes) {
        // Biggest first: once one does not pay, no smaller one can.
        if (c_pieces == MAX_SEGMENTS || cb_freed + cb_hole(i) < c_pieces * CB_SEGMENT_PAYS) {
            break;
        }
        is_split[i] = true;
        cb_freed += cb_hole(i);
        ++c_pieces;
    }
    segments.reserve(c_pieces);
    segments.push_back(runs.front());
    for (std::size_t i = 0; i + 1 < runs.size(); ++i) {
        if (is_split[i]) {
            segments.push_back(runs[i + 1]);
        } else {
            segments.back().end = runs[i + 1].end;
        }
    }
    return segments;
}

} // namespace PsLayer::MirrorPolicy
