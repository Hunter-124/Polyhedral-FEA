// SPDX-License-Identifier: BSD-3-Clause
#pragma once

// Classic nodal-connectivity mesh consumed by the reference solver (Phase P1).
//
// This is deliberately distinct from mesh::PolyMesh (the face-based structure
// the P2+ mesher produces): P1 solves on externally generated meshes with
// standard element connectivity, and this baseline gets frozen at GATE 1 as
// the benchmark comparator.
//
// Units: node coordinates in metres.

#include <Eigen/Core>

#include <cstdint>
#include <stdexcept>
#include <vector>

namespace polymesh::fea {

class FeaError : public std::runtime_error {
  public:
    using std::runtime_error::runtime_error;
};

enum class ElementType : std::uint8_t {
    kTet4,
    kTet10,
    kHex8,
    kHex20,
    kPrism6,
    kPyramid5,
    kPolyVem
};

/// Stable short name of an element type, for diagnostics that must say WHICH
/// kind of cell a measured number belongs to.
constexpr const char* element_type_name(ElementType type) {
    switch (type) {
    case ElementType::kTet4:
        return "tet4";
    case ElementType::kTet10:
        return "tet10";
    case ElementType::kHex8:
        return "hex8";
    case ElementType::kHex20:
        return "hex20";
    case ElementType::kPrism6:
        return "prism6";
    case ElementType::kPyramid5:
        return "pyramid5";
    case ElementType::kPolyVem:
        return "polyvem";
    }
    return "unknown";
}

/// Number of nodes for an element type.
constexpr int element_num_nodes(ElementType type) {
    switch (type) {
    case ElementType::kTet4:
        return 4;
    case ElementType::kTet10:
        return 10;
    case ElementType::kHex8:
        return 8;
    case ElementType::kHex20:
        return 20;
    case ElementType::kPrism6:
        return 6;
    case ElementType::kPyramid5:
        return 5;
    case ElementType::kPolyVem:
        return 0; // variable; validated via element.nodes.size()
    }
    return 0; // unreachable
}

/// Canonical node ordering (documented once, used everywhere):
/// - Tet: v0..v3 with reference positions (0,0,0),(1,0,0),(0,1,0),(0,0,1).
///   Tet10 adds mid-edge nodes 4..9 on edges (0,1),(1,2),(0,2),(0,3),(1,3),(2,3).
/// - Hex: v0..v7 counter-clockwise bottom then top:
///   (-1,-1,-1),(1,-1,-1),(1,1,-1),(-1,1,-1),(-1,-1,1),(1,-1,1),(1,1,1),(-1,1,1).
///   Hex20 adds mid-edge nodes 8..19 on bottom edges (0,1),(1,2),(2,3),(3,0),
///   top edges (4,5),(5,6),(6,7),(7,4), then vertical edges (0,4),(1,5),(2,6),(3,7).
/// - Prism6: bottom tri (0,1,2) at zeta=-1, top tri (3,4,5) at zeta=+1; base uses
///   barycentric L on (xi,eta), extruded in zeta ∈ [-1,1].
/// - Pyramid5: base quad (0,1,2,3) at zeta=-1, apex (4) at zeta=+1 (isoparametric).
struct NodalElement {
    ElementType type = ElementType::kTet4;
    std::vector<std::uint32_t> nodes;
    /// Local face loops for kPolyVem (indices into `nodes`). Empty for FEM types.
    std::vector<std::vector<std::uint32_t>> faces;

    NodalElement() = default;
    NodalElement(ElementType t, std::vector<std::uint32_t> n) : type(t), nodes(std::move(n)) {}
    NodalElement(ElementType t, std::vector<std::uint32_t> n,
                 std::vector<std::vector<std::uint32_t>> f)
        : type(t), nodes(std::move(n)), faces(std::move(f)) {}
};

struct NodalMesh {
    std::vector<Eigen::Vector3d> nodes;
    std::vector<NodalElement> elements;

    /// Index ranges and per-element node counts. Throws FeaError.
    void check_validity() const;

    /// Drop nodes not referenced by any element and renumber connectivity.
    /// Removes orphan DOFs that make K singular (graded LEB / packing debris).
    /// Returns number of nodes removed.
    std::size_t compact_unused_nodes();

    /// In an all-tet mesh, drop groups of fewer than 8 tets that share no face
    /// with the rest. Held by an edge or a corner at most, they swing freely:
    /// a zero-frequency motion that stops an eigensolve converging.
    /// Returns number of elements removed.
    std::size_t drop_loose_tets();
};

} // namespace polymesh::fea
