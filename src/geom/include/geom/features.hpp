// SPDX-License-Identifier: BSD-3-Clause
#pragma once

// Discrete feature analysis on triangle surfaces (P3 a priori path).
// Sharp edges via dihedral angle; used to seed graded sizing fields.
// Curvature / thin-wall indicators live in geom/indicators.hpp (C2).

#include "geom/tri_surface.hpp"

#include <Eigen/Core>

#include <cstdint>
#include <limits>
#include <span>
#include <utility>
#include <vector>

namespace polymesh::geom {

struct SharpEdge {
    std::uint32_t v0 = 0;
    std::uint32_t v1 = 0;
    /// Dihedral angle in radians (π = flat, smaller = sharper crease).
    double dihedral = 0.0;
};

/// Edges whose dihedral is sharper than `sharp_angle_deg` (default 30° from flat).
/// Boundary edges (one incident triangle) are always included.
std::vector<SharpEdge> detect_sharp_edges(const TriSurface& surface,
                                          double sharp_angle_deg = 30.0);

/// Closest point on any sharp-edge segment (for edge-aware snap).
struct ClosestOnFeature {
    Eigen::Vector3d point = Eigen::Vector3d::Zero();
    double distance = std::numeric_limits<double>::infinity();
};

/// Closest-point lookup over sharp edges. A real CAD part has ~10^4 of them; going through all
/// for every boundary node dominates snap and smooth. Holds its own copy of the segments, and
/// may be asked from several threads at once.
class FeatureIndex {
  public:
    FeatureIndex(const TriSurface& surface, std::span<const SharpEdge> edges);

    [[nodiscard]] bool empty() const noexcept { return segments_.empty(); }
    /// An infinite distance when there are no edges.
    [[nodiscard]] ClosestOnFeature closest(const Eigen::Vector3d& p) const;

  private:
    void consider(std::size_t segment, const Eigen::Vector3d& p, ClosestOnFeature& best) const;

    std::vector<std::pair<Eigen::Vector3d, Eigen::Vector3d>> segments_;
    /// Segments by the cells of a uniform grid that their boxes touch; empty for a few.
    std::vector<std::vector<std::size_t>> bins_;
    Eigen::Vector3d origin_ = Eigen::Vector3d::Zero();
    Eigen::Vector3d cell_ = Eigen::Vector3d::Ones();
    int n_ = 1;
};

} // namespace polymesh::geom
