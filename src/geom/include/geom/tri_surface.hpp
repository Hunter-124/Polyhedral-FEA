// SPDX-License-Identifier: BSD-3-Clause
#pragma once

// Geometry kernel interface for PolyMesh.
//
// Responsibilities of the geom module:
// - Load surface geometry (STL now; STEP/B-rep behind POLYMESH_WITH_OCC,
//   see ADR-0001).
// - Discrete feature analysis: sharp edges via dihedral angle, curvature
//   estimation, thin-wall / proximity detection (Phase P3).
//
// Units: SI throughout — coordinates in metres.

#include <Eigen/Core>

#include <array>
#include <atomic>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

namespace polymesh::geom {

/// Any failure loading or validating geometry.
class GeomError : public std::runtime_error {
  public:
    using std::runtime_error::runtime_error;
};

/// Tells a surface from the next one that takes its place in memory. Every surface has a
/// number of its own, and so has every copy and every result of an assignment; one that was
/// moved from gets a new one. A lookup structure kept between calls is valid while the number
/// is the same.
class SurfaceStamp {
  public:
    SurfaceStamp() noexcept : value_(next()) {}
    SurfaceStamp(const SurfaceStamp& /*other*/) noexcept : value_(next()) {}
    SurfaceStamp(SurfaceStamp&& other) noexcept : value_(next()) { other.renew(); }
    SurfaceStamp& operator=(const SurfaceStamp& /*other*/) noexcept {
        renew();
        return *this;
    }
    SurfaceStamp& operator=(SurfaceStamp&& other) noexcept {
        renew();
        other.renew();
        return *this;
    }
    ~SurfaceStamp() = default;

    void renew() noexcept { value_ = next(); }
    [[nodiscard]] std::uint64_t value() const noexcept { return value_; }

  private:
    static std::uint64_t next() noexcept {
        static std::atomic<std::uint64_t> last{0};
        return ++last;
    }
    std::uint64_t value_;
};

/// An indexed triangle surface, the common discrete-geometry currency.
///
/// Invariants (enforced by validate()):
/// - all vertex indices in range,
/// - no degenerate (zero-area) triangles.
struct TriSurface {
    /// Vertex coordinates in metres.
    std::vector<Eigen::Vector3d> vertices;
    /// Counter-clockwise (outward normal) vertex index triples.
    std::vector<std::array<std::uint32_t, 3>> triangles;
    /// Code that moves vertices of a surface already used for lookups calls `stamp.renew()`.
    SurfaceStamp stamp{};

    /// Checks index validity and rejects degenerate triangles.
    /// Throws GeomError on the first violation.
    void validate() const;
};

} // namespace polymesh::geom
