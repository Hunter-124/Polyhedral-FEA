// SPDX-License-Identifier: BSD-3-Clause
#include "mesh/surface_project.hpp"

#include <catch2/catch_test_macros.hpp>

#include <Eigen/Core>

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <random>
#include <set>
#include <vector>

using polymesh::geom::TriSurface;
using polymesh::mesh::BoundaryProjectionContext;
using polymesh::mesh::BoundarySupport;
using polymesh::mesh::BoundarySupportKind;
using polymesh::mesh::BoundaryTarget;

namespace {

TriSurface unit_triangle() {
    return TriSurface{
        .vertices = {{0.0, 0.0, 0.0}, {1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}},
        .triangles = {{0, 1, 2}},
    };
}

/// A box with every face cut into n x n squares of two triangles.
TriSurface divided_box(const Eigen::Vector3d& size, std::uint32_t n) {
    TriSurface s;
    for (int axis = 0; axis < 3; ++axis) {
        const int u = (axis + 1) % 3, v = (axis + 2) % 3;
        for (const bool top : {false, true}) {
            const auto first = static_cast<std::uint32_t>(s.vertices.size());
            for (std::uint32_t j = 0; j <= n; ++j) {
                for (std::uint32_t i = 0; i <= n; ++i) {
                    Eigen::Vector3d p = Eigen::Vector3d::Zero();
                    p[axis] = top ? size[axis] : 0.0;
                    p[u] = size[u] * i / n;
                    p[v] = size[v] * j / n;
                    s.vertices.push_back(p);
                }
            }
            for (std::uint32_t j = 0; j < n; ++j) {
                for (std::uint32_t i = 0; i < n; ++i) {
                    const std::uint32_t a = first + j * (n + 1) + i, b = a + 1, c = a + n + 1,
                                        d = c + 1;
                    if (top) {
                        s.triangles.push_back({a, b, d});
                        s.triangles.push_back({a, d, c});
                    } else {
                        s.triangles.push_back({a, d, b});
                        s.triangles.push_back({a, c, d});
                    }
                }
            }
        }
    }
    return s;
}

/// Distance to the nearest triangle, one triangle at a time: no lookup structure.
double nearest_of_all(const TriSurface& surface, const Eigen::Vector3d& p) {
    double best = std::numeric_limits<double>::infinity();
    for (const auto& t : surface.triangles) {
        const TriSurface one{
            .vertices = {surface.vertices[t[0]], surface.vertices[t[1]],
                         surface.vertices[t[2]]},
            .triangles = {{0, 1, 2}},
        };
        best = std::min(best, polymesh::mesh::closest_on_surface(one, p).distance);
    }
    return best;
}

/// How many of `count` points in and around the box get a farther point than the nearest.
int wrong_answers(const TriSurface& surface, const Eigen::Vector3d& size, int count) {
    std::mt19937 rng(7);
    std::uniform_real_distribution<double> along(-0.2, 1.2);
    int wrong = 0;
    for (int i = 0; i < count; ++i) {
        const Eigen::Vector3d p =
            size.cwiseProduct(Eigen::Vector3d(along(rng), along(rng), along(rng)));
        const double found = polymesh::mesh::closest_on_surface(surface, p).distance;
        wrong += found > nearest_of_all(surface, p) + 1e-12 * size.norm() ? 1 : 0;
    }
    return wrong;
}

} // namespace

TEST_CASE("nearest point follows a part that was resized in place") {
    // The same part at another size has as many triangles, and a program that keeps it in one
    // variable has it at the same address: only the coordinates differ.
    std::optional<TriSurface> part;
    for (const Eigen::Vector3d& size :
         {Eigen::Vector3d(3.0, 1.0, 1.0), Eigen::Vector3d(1.0, 3.0, 1.0),
          Eigen::Vector3d(1.0, 1.0, 5.0)}) {
        part.emplace(divided_box(size, 6));
        CAPTURE(size.transpose());
        CHECK(wrong_answers(*part, size, 300) == 0);
        *part = divided_box(2.0 * size, 6);
        CHECK(wrong_answers(*part, 2.0 * size, 300) == 0);
    }
}

TEST_CASE("nearest point on a thin plate is the nearest of all triangles") {
    for (const Eigen::Vector3d& size :
         {Eigen::Vector3d(1.0, 1.0, 1.0), Eigen::Vector3d(1.0, 1.0, 0.05),
          Eigen::Vector3d(1.0, 1.0, 0.002), Eigen::Vector3d(1.0, 0.002, 0.002)}) {
        CAPTURE(size.transpose());
        CHECK(wrong_answers(divided_box(size, 16), size, 500) == 0);
        CHECK(wrong_answers(divided_box(size, 16), Eigen::Vector3d::Constant(1.0), 500) == 0);
    }
}

TEST_CASE("nearest sharp edge is the nearest of all edges") {
    // Faces of the divided box share no vertices, so every rim is a chain of open edges.
    for (const Eigen::Vector3d& size :
         {Eigen::Vector3d(1.0, 1.0, 1.0), Eigen::Vector3d(1.0, 1.0, 0.002),
          Eigen::Vector3d(1.0, 0.002, 0.002)}) {
        CAPTURE(size.transpose());
        const TriSurface surface = divided_box(size, 12);
        const auto edges = polymesh::geom::detect_sharp_edges(surface);
        REQUIRE(edges.size() >= 12 * 12);
        const polymesh::geom::FeatureIndex index(surface, edges);
        std::mt19937 rng(11);
        std::uniform_real_distribution<double> along(-0.2, 1.2);
        int wrong = 0;
        for (int i = 0; i < 500; ++i) {
            const Eigen::Vector3d p(along(rng), along(rng), along(rng));
            double best = std::numeric_limits<double>::infinity();
            for (const auto& edge : edges) {
                const std::array one{edge}; // a single edge is measured, not looked up
                best = std::min(
                    best, polymesh::geom::FeatureIndex(surface, one).closest(p).distance);
            }
            wrong += index.closest(p).distance > best + 1e-12 ? 1 : 0;
        }
        CHECK(wrong == 0);
    }
    CHECK(polymesh::geom::FeatureIndex(unit_triangle(), {}).empty());
}

TEST_CASE("boundary projection keeps a classified exact owner immutable") {
    const TriSurface surface = unit_triangle();
    std::vector<BoundarySupport> provenance(1);
    provenance[0] = {BoundarySupportKind::kCadEdge, 7};
    BoundaryProjectionContext context;
    context.provenance = &provenance;
    context.target = [](const Eigen::Vector3d&,
                        BoundarySupport& owner) -> std::optional<BoundaryTarget> {
        owner = {BoundarySupportKind::kCadFace, 3};
        return BoundaryTarget{Eigen::Vector3d(0.2, 0.2, 0.0), 0.1};
    };

    const auto target = polymesh::mesh::boundary_projection_target(
        surface, Eigen::Vector3d(0.2, 0.2, 0.1), 0, &context);
    CHECK_FALSE(target.has_value());
    CHECK(provenance[0].kind == BoundarySupportKind::kCadEdge);
    CHECK(provenance[0].id == 7);
}

TEST_CASE("exact projection failure never falls back across an owned CAD edge") {
    const TriSurface surface = unit_triangle();
    std::vector<Eigen::Vector3d> nodes{{0.25, 0.25, 0.1}};
    const std::vector<std::uint32_t> boundary_nodes{0};
    std::vector<BoundarySupport> provenance(1);
    provenance[0] = {BoundarySupportKind::kCadEdge, 4};
    BoundaryProjectionContext context;
    context.provenance = &provenance;
    context.target = [](const Eigen::Vector3d&,
                        BoundarySupport&) -> std::optional<BoundaryTarget> {
        return std::nullopt;
    };
    const Eigen::Vector3d before = nodes.front();

    const auto stats = polymesh::mesh::snap_boundary_nodes(
        surface, nodes, boundary_nodes, 1.0, [](std::set<std::uint32_t>&) {}, 1.0, 2, {}, {},
        {}, false, &context);

    CHECK(stats.n_moved == 0);
    CHECK((nodes.front() - before).norm() == 0.0);
    CHECK(provenance[0].kind == BoundarySupportKind::kCadEdge);
    CHECK(provenance[0].id == 4);
}
