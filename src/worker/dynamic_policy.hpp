#pragma once

#include <algorithm>
#include <cstddef>

namespace pv::detail {

// Pure admission calculation, shared by the event loop and deterministic tests.
// A queue of sub-millisecond tiles should not pay for another process launch.
inline std::size_t growth_target(std::size_t current, std::size_t maximum,
                                 std::size_t queued, double wait_per_tile_ms,
                                 double startup_ms, double minimum_backlog_ms) {
    if (current >= maximum || queued < current || wait_per_tile_ms <= 0)
        return current;
    const double drain_ms = static_cast<double>(queued) * wait_per_tile_ms / current;
    if (drain_ms <= std::max(minimum_backlog_ms, 2 * startup_ms))
        return current;
    return std::min(maximum, current + std::min(current, queued));
}

} // namespace pv::detail
