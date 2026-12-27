// SPDX-License-Identifier: BSD-3-Clause
#pragma once

// Tetrahedra that hold every CAD vertex, edge and face at any element size.
//
// The lattice fills start from a grid and move nearby nodes onto the part, so a
// corner without a free node near it is cut off. Here the order is reversed:
// a node on every CAD vertex, then a chain along every CAD edge, then nodes on
// every face, then nodes in the volume, and a Delaunay tetrahedralization of
// all of them. Where that does not reproduce an edge or a face, the size is
// lowered around that place and the nodes are laid out again.

#include "geom/cad_model.hpp"
#include "geom/cad_topology.hpp"
#include "geom/tri_surface.hpp"
#include "mesh/cvt_lloyd.hpp"
#include "mesh/hybrid_fill.hpp"
#include "mesh/surface_project.hpp"

#include <Eigen/Core>

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace polymesh::mesh {

/// A CAD face without a facet: a step in the skin far lower than an element.
struct LeftOutStep {
    std::uint32_t face = 0;
    double height = 0.0;
    double drawn_below = 0.0; ///< requested size from which down the mesh keeps the step
};

struct ConformingFillOutput {
    bool ok = false;
    std::string refused;    ///< why there is no mesh, when `ok` is false
    bool unsettled = false; ///< refused with places still open; another size may settle
    std::vector<Eigen::Vector3d> nodes;
    std::vector<std::array<std::uint32_t, 4>> tets;
    /// CAD entity every node lies on; kUnknown for nodes inside the part.
    std::vector<BoundarySupport> owners;
    int rounds = 0;                 ///< layouts tried until every feature was held
    std::size_t refined_places = 0; ///< places where the size had to be lowered
    double h_min = 0.0;             ///< smallest size used
    double q_min = 0.0;             ///< smallest tetrahedron shape quality
    std::vector<LeftOutStep> left_out;
    /// Places where two faces touch, so that no element size draws the gap or the wall between
    /// them. The mesh holds the part everywhere else.
    std::vector<Eigen::Vector3d> left_open;
};

/// `surface` is a tessellation of `cad`, used only to tell inside from outside.
/// `size_field` may be empty; the size is never above `h`.
ConformingFillOutput conforming_tet_fill(const geom::CadModel& cad,
                                         const geom::CadTopology& topo,
                                         const geom::TriSurface& surface, double h,
                                         const SizeFieldFn& size_field, std::size_t max_tets,
                                         const FillOptions& options = {});

} // namespace polymesh::mesh
