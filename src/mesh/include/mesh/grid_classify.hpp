// SPDX-License-Identifier: BSD-3-Clause
#pragma once

// Shared Cartesian lattice + solid-angle-free ray-parity classification for
// product grid fills (tet/hex/graded/transition/prism). A shared edge or face
// diagonal between coplanar triangles counts as one crossing, so parity cannot
// punch diagonal tunnels through AABB boxes.

#include "geom/tri_surface.hpp"
#include "mesh/mirror.hpp"

#include <Eigen/Core>

#include <cstddef>
#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <vector>

namespace polymesh::mesh {

struct CartesianGrid {
    Eigen::Vector3d origin = Eigen::Vector3d::Zero();
    /// dx, dy, dz (may be anisotropic); the largest step of an axis that has `lines`.
    Eigen::Vector3d cell = Eigen::Vector3d::Ones();
    int nx = 0;
    int ny = 0;
    int nz = 0;
    /// Positions of the n + 1 lattice planes of an axis whose steps differ, else empty.
    std::array<std::vector<double>, 3> lines{};

    [[nodiscard]] double line(int axis, int i) const {
        const auto& at = lines[static_cast<std::size_t>(axis)];
        return at.empty() ? origin[axis] + static_cast<double>(i) * cell[axis]
                          : at[static_cast<std::size_t>(i)];
    }

    /// Centre of step `i` of an axis.
    [[nodiscard]] double middle(int axis, int i) const {
        return lines[static_cast<std::size_t>(axis)].empty()
                   ? origin[axis] + (static_cast<double>(i) + 0.5) * cell[axis]
                   : 0.5 * (line(axis, i) + line(axis, i + 1));
    }

    /// Position `x` counted in steps from the origin; the fraction is the place in the step.
    [[nodiscard]] double steps(int axis, double x) const {
        const auto& at = lines[static_cast<std::size_t>(axis)];
        if (at.empty()) {
            return (x - origin[axis]) / cell[axis];
        }
        const auto above = std::upper_bound(at.begin() + 1, at.end() - 1, x);
        const auto i = above - at.begin() - 1;
        return static_cast<double>(i) + (x - *(above - 1)) / (*above - *(above - 1));
    }

    [[nodiscard]] double cell_volume(int i, int j, int k) const {
        const int at[3] = {i, j, k};
        double volume = 1.0;
        for (int a = 0; a < 3; ++a) {
            volume *= lines[static_cast<std::size_t>(a)].empty()
                          ? cell[a]
                          : line(a, at[a] + 1) - line(a, at[a]);
        }
        return volume;
    }

    [[nodiscard]] Eigen::Vector3d node(int i, int j, int k) const {
        return {line(0, i), line(1, j), line(2, k)};
    }

    [[nodiscard]] Eigen::Vector3d cell_center(int i, int j, int k) const {
        return {middle(0, i), middle(1, j), middle(2, k)};
    }

    [[nodiscard]] std::size_t index(int i, int j, int k) const {
        return (static_cast<std::size_t>(k) * static_cast<std::size_t>(ny) +
                static_cast<std::size_t>(j)) *
                   static_cast<std::size_t>(nx) +
               static_cast<std::size_t>(i);
    }

    [[nodiscard]] long cell_count() const {
        return static_cast<long>(nx) * static_cast<long>(ny) * static_cast<long>(nz);
    }

    /// Largest cell edge — used as snap budget / mesher-note h.
    [[nodiscard]] double max_edge() const { return cell.maxCoeff(); }
};

/// A coarse Cartesian solid/void classification with one optional local
/// child level. `child_inside_mask[c]` stores the eight h/2 child samples for
/// coarse cell `c` (bit = a + 2*b + 4*d). A zero or 0xff mask is uniform;
/// every other mask is a surface-straddling cell that the caller must emit at
/// h/2. The fine lattice is sampling-only: `grid` always remains the requested
/// coarse lattice.
struct FeatureAwareClassification {
    CartesianGrid grid;
    std::vector<bool> inside;
    /// Requested-grid centre classification before child samples broaden mixed
    /// parents to `inside = any child`. Populated only when child sampling runs.
    std::vector<bool> coarse_inside;
    std::vector<std::uint8_t> child_inside_mask;
    std::size_t n_mixed_cells = 0;
    int refinement_levels = 0;
    double surface_volume = 0.0;
    double classified_volume = 0.0;
    double relative_volume_error = 0.0;
};

/// Default product-mesh cell budget (fine lattice for graded is ~8× denser).
inline constexpr long kDefaultMaxGridCells = 512 * 1024;

/// Minimum target \(h\) so a Cartesian lattice at spacing \(h/\mathrm{subdivision}\)
/// stays within `max_cells`. Use `subdivision=2` for graded-tet fine grids (h/2).
/// Returns a conservative isotropic estimate (metres); actual grids may still
/// auto-coarsen slightly due to ceil/even rounding.
double min_h_for_cell_budget(const Eigen::Vector3d& bbox_min, const Eigen::Vector3d& bbox_max,
                             long max_cells = kDefaultMaxGridCells, int subdivision = 1);

/// Lattice that exactly fills [bbox_min, bbox_max] with n = ceil(extent/h)
/// cells per axis and dx = extent/n (so faces land on AABB corners/edges).
/// If the requested \(h\) would exceed `max_cells`, the grid is **auto-coarsened**
/// (larger effective cell size) instead of throwing — product meshers must always
/// produce a mesh. Throws only on invalid h/bbox.
CartesianGrid make_bbox_grid(const Eigen::Vector3d& bbox_min, const Eigen::Vector3d& bbox_max,
                             double h, long max_cells = kDefaultMaxGridCells);

/// Same, but round each axis up to an even count (≥ min_cells). Used by graded
/// 2:1 fine/coarse grouping. Auto-coarsens when over `max_cells` (keeps even n).
CartesianGrid make_bbox_grid_even(const Eigen::Vector3d& bbox_min,
                                  const Eigen::Vector3d& bbox_max, double h, int min_cells = 2,
                                  long max_cells = kDefaultMaxGridCells);

/// `grid`, with its planes moved onto the flat faces of `surface` that lie across an axis.
/// Each stretch between two such faces is divided evenly into steps no longer than the
/// grid's own. An evenly spaced lattice misses inner faces unless its step happens to
/// divide their distance, and then cuts dents into the corners there. Axes whose faces
/// are all met already are left alone. The cell counts stay even and within `max_cells`.
CartesianGrid grid_on_faces(const geom::TriSurface& surface, CartesianGrid grid,
                            long max_cells = kDefaultMaxGridCells);

/// Even-odd inside test with Z-axis rays. Shared triangle edges (same z within
/// eps) count once so coplanar face diagonals do not flip parity.
std::vector<bool> classify_cells_inside(const geom::TriSurface& surface,
                                        const CartesianGrid& grid);

/// Sample one h/2 child level, but retain the requested coarse lattice.
/// Only parents whose eight child samples mix solid and void are locally
/// refined by callers; uniform interior and exterior parents remain coarse.
/// `max_refinement_levels == 0` returns the original centre classification.
///
/// `even_cells` rounds each axis up to an even count so every bbox mid-plane
/// falls on a lattice plane. Tet fills built on the alternating Kuhn split
/// (mesh/lattice_split.hpp) require it — their per-cell variant parity only
/// mirrors about a plane when the cell count crossed by that plane is even. The
/// mixed hex/pyramid fill does not: its cells are self-mirror, and its 2:1
/// closure was tuned on the odd-permitting lattice.
FeatureAwareClassification classify_cells_feature_aware(
    const geom::TriSurface& surface, const Eigen::Vector3d& bbox_min,
    const Eigen::Vector3d& bbox_max, double h, long max_cells = kDefaultMaxGridCells,
    double relative_volume_tolerance = 0.01, int max_refinement_levels = 4,
    const std::function<double(const Eigen::Vector3d&)>& size_field = {},
    bool even_cells = false);

/// Cell-orbit bookkeeping for a lattice that mirrors about the planes of a
/// verified `MirrorFrame`.
///
/// A cell (i,j,k) reflects to (n-1-i, j, k) about the x mid-plane, exactly, in
/// index arithmetic — no floating-point comparison decides it. That is why the
/// classifier symmetrises through this map instead of folding the sample point:
/// the orbit is discovered in integers, so a cell and its mirror image are
/// guaranteed to receive the same answer, not merely a nearly-equal one.
struct CanonicalCellMap {
    /// Flat index of each cell's orbit representative (the low-side octant).
    std::vector<std::uint32_t> canonical;
    /// Bit `a` set when reaching the representative reflected axis `a`. Callers
    /// holding per-child data must permute it by this mask.
    std::vector<std::uint8_t> flipped;
    /// Axes actually folded — a frame plane that does not coincide with the
    /// grid's own mid-plane is dropped rather than approximated.
    std::array<bool, 3> axis{{false, false, false}};

    [[nodiscard]] bool active() const { return !canonical.empty(); }
};

/// Orbit map of `grid` under the planes of `frame`. Empty (inactive) when the
/// frame has no plane, or when no frame plane lands on a grid mid-plane within
/// 1e-9 of the grid diagonal.
CanonicalCellMap canonical_cell_map(const CartesianGrid& grid, const MirrorFrame& frame);

/// Replace every cell's classification with its orbit representative's, child
/// mask bits permuted to the cell's own octant, and recompute the mixed-cell
/// count and classified volume from the result.
///
/// Copying the representative — rather than taking the union or the majority —
/// is the honest choice: on a geometry verified mirror-symmetric the true answer
/// is symmetric, so any disagreement between a cell and its mirror image is
/// tessellation aliasing, and one octant's answer is as good as the other's.
void symmetrise_classification(FeatureAwareClassification& classification,
                               const CanonicalCellMap& map);

/// Even-odd with rays along axis 0/1/2 (prism sweep uses longest axis).
std::vector<bool> classify_cells_inside_axis(const geom::TriSurface& surface,
                                             const CartesianGrid& grid, int ray_axis);

} // namespace polymesh::mesh
