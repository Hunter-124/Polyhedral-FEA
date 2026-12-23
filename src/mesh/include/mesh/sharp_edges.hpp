// SPDX-License-Identifier: BSD-3-Clause
#pragma once

// Mesh edges along the sharp edges of the part.
//
// The lattice fills move nodes onto a CAD edge but keep the lattice's connections. Where
// two neighbours on the curve are not joined, the mesh joins the nodes beside them
// instead, one on each face, and that mesh edge cuts across the CAD edge. A wall along
// the lattice has lattice edges along it, a slanted one does not.
//
// This pass changes the connections. It puts a node on every CAD corner, then takes every
// outer mesh edge that runs from one side of a CAD edge to the other and replaces it, until
// the skin follows the curve. Each change is kept only when the cells around it stay sound.

#include "geom/cad_model.hpp"
#include "geom/cad_topology.hpp"
#include "mesh/mirror.hpp"
#include "mesh/surface_project.hpp"

#include <Eigen/Core>

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace polymesh::mesh {

struct SharpEdgeReport {
    std::size_t corners = 0;      ///< CAD corners that got a node
    std::size_t moved = 0;        ///< nodes moved onto a curve
    std::size_t split = 0;        ///< cuts across a curve replaced by a node on it
    std::size_t swapped = 0;      ///< cuts across a curve closed or opened by one cell
    std::size_t blocked = 0;      ///< changes refused: the skin would run through itself
    std::size_t corners_left = 0; ///< CAD corners still without a node
    double length_left = 0.0;     ///< length of CAD edge that no outer mesh edge follows
    double q_min = 0.0;           ///< smallest shape quality among the cells it touched
    bool skipped = false;         ///< the mesh had inverted cells, nothing was tried
    bool reverted = false;        ///< the result was not a sound skin, nothing was changed
};

/// `tets` is a conforming tetrahedral mesh of `cad`; every length is in metres and `h` is
/// the bulk element size. A mesh that is symmetric about the planes of `mirror` stays so.
/// `owners`, when given, gets the CAD entity of the nodes it placed.
/// It adds no node or cell beyond `max_nodes` and `max_tets` (0: no limit).
SharpEdgeReport hold_sharp_edges(const geom::CadModel& cad, const geom::CadTopology& topo,
                                 std::vector<Eigen::Vector3d>& nodes,
                                 std::vector<std::array<std::uint32_t, 4>>& tets, double h,
                                 const MirrorFrame* mirror = nullptr,
                                 std::vector<BoundarySupport>* owners = nullptr,
                                 std::size_t max_nodes = 0, std::size_t max_tets = 0);

} // namespace polymesh::mesh
