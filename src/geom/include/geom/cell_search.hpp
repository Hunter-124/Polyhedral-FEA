// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <Eigen/Core>

#include <algorithm>
#include <limits>

namespace polymesh::geom {

/// The least distance from `p` to anything filed only in cells outside the block of cells
/// `lo`..`hi` (inclusive) of a grid of `n` cells of size `cell` from `origin`. Infinite once
/// the block is the whole grid. A search that walks outward is done when its best answer is
/// no farther than this. The cells of a thin part are flat, so the ways out differ.
[[nodiscard]] inline double
distance_outside(const Eigen::Vector3d& p, const Eigen::Vector3d& origin,
                 const Eigen::Vector3d& cell, const Eigen::Vector3i& n,
                 const Eigen::Vector3i& lo, const Eigen::Vector3i& hi) {
    double least = std::numeric_limits<double>::infinity();
    for (int a = 0; a < 3; ++a) {
        if (lo[a] > 0) {
            least = std::min(least, p[a] - (origin[a] + lo[a] * cell[a]));
        }
        if (hi[a] < n[a] - 1) {
            least = std::min(least, origin[a] + (hi[a] + 1) * cell[a] - p[a]);
        }
    }
    // What lies on a cell wall is filed on either side of it, whichever way it rounds.
    return std::max(0.0, least - 1e-9 * cell.maxCoeff());
}

} // namespace polymesh::geom
