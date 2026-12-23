// SPDX-License-Identifier: BSD-3-Clause
// Every sharp edge of the part is a line of outer mesh edges, also between slanted walls.
//
// The parts are drawn from their outlines, so the distance of the mesh from each edge is
// known in closed form.

#include "fea/boundary_faces.hpp"
#include "geom/cad_model.hpp"
#include "geom/step.hpp"
#include "mesh/cell_validity.hpp"
#include "pipeline/scene.hpp"
#include "support/prism_step.hpp"

#include <Eigen/Core>
#include <Eigen/Geometry>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace {

using polymesh::testsupport::Prism;
using Vec = Eigen::Vector3d;

double to_segment(const Vec& p, const Vec& a, const Vec& b) {
    const double u = std::clamp((p - a).dot(b - a) / (b - a).squaredNorm(), 0.0, 1.0);
    return (a + u * (b - a) - p).norm();
}

struct Result {
    double off = 0.0;    // farthest any point of a part edge is from a sharp outer mesh edge
    double volume = 0.0; // of the cells
    double q_min = 1.0;
    bool closed = true;
};

Result mesh(const std::vector<Prism>& prisms, double h, const Eigen::Matrix3d& turn,
            const std::string& name) {
    const auto path = std::filesystem::temp_directory_path() / ("sharp_edges_" + name + ".step");
    polymesh::testsupport::write_prisms_step(path, prisms, turn);
    const auto model = polymesh::pipeline::Model::load(path.string());
    std::filesystem::remove(path);
    REQUIRE(model.cad);
    const auto out = polymesh::pipeline::volume_mesh(
        model, h, polymesh::pipeline::VolumeMesher::kGradedTet, 2, true);
    UNSCOPED_INFO(out.mesher_note);

    Result r;
    const auto& x = out.mesh.nodes;
    for (const auto& e : out.mesh.elements) {
        const auto &a = x[e.nodes[0]], &b = x[e.nodes[1]], &c = x[e.nodes[2]],
                   &d = x[e.nodes[3]];
        r.volume += polymesh::mesh::validity::tet_signed_volume(a, b, c, d);
        r.q_min = std::min(r.q_min, polymesh::mesh::validity::tet_shape_quality(a, b, c, d));
    }
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::vector<Vec>> normals;
    for (const auto& f : out.boundary_quads) {
        const Vec n = (x[f[1]] - x[f[0]]).cross(x[f[2]] - x[f[0]]).normalized();
        for (std::size_t k = 0; k < 3; ++k) {
            normals[std::minmax(f[k], f[(k + 1) % 3])].push_back(n);
        }
    }
    std::vector<std::pair<Vec, Vec>> sharp;
    for (const auto& [edge, n] : normals) {
        r.closed = r.closed && n.size() % 2 == 0;
        if (n.size() != 2 || std::abs(n[0].dot(n[1])) < std::cos(0.17)) {
            sharp.emplace_back(x[edge.first], x[edge.second]);
        }
    }
    for (const Prism& prism : prisms) {
        const std::size_t n = prism.outline.size();
        const auto corner = [&](std::size_t i, double z) -> Vec {
            return turn * Vec(prism.outline[i % n].x(), prism.outline[i % n].y(), z);
        };
        for (std::size_t i = 0; i < n; ++i) {
            const std::array<std::pair<Vec, Vec>, 3> edges{
                {{corner(i, prism.z0), corner(i + 1, prism.z0)},
                 {corner(i, prism.z1), corner(i + 1, prism.z1)},
                 {corner(i, prism.z0), corner(i, prism.z1)}}};
            for (const auto& [a, b] : edges) {
                for (int k = 0; k <= 50; ++k) {
                    const Vec p = a + k / 50.0 * (b - a);
                    double least = 1e30;
                    for (const auto& [c, d] : sharp) {
                        least = std::min(least, to_segment(p, c, d));
                    }
                    r.off = std::max(r.off, least);
                }
            }
        }
    }
    return r;
}

double area(const Prism& p) {
    double twice = 0.0;
    for (std::size_t i = 0; i < p.outline.size(); ++i) {
        const auto &a = p.outline[i], &b = p.outline[(i + 1) % p.outline.size()];
        twice += a.x() * b.y() - a.y() * b.x();
    }
    return 0.5 * twice;
}

void check(const std::vector<Prism>& prisms, std::initializer_list<double> sizes,
           const std::string& name) {
    if (!polymesh::geom::occ_enabled()) {
        SKIP("OpenCASCADE disabled");
    }
    double exact = 0.0;
    for (const Prism& p : prisms) {
        exact += area(p) * (p.z1 - p.z0);
    }
    const Eigen::Matrix3d tilt =
        (Eigen::AngleAxisd(0.41, Vec::UnitX()) * Eigen::AngleAxisd(0.27, Vec::UnitY()) *
         Eigen::AngleAxisd(0.53, Vec::UnitZ()))
            .toRotationMatrix();
    for (const bool tilted : {false, true}) {
        for (const double h : sizes) {
            CAPTURE(name, tilted, h);
            const Result r =
                mesh(prisms, h, tilted ? tilt : Eigen::Matrix3d::Identity(), name);
            CAPTURE(r.off, r.volume / exact, r.q_min);
            CHECK(r.off < 0.02 * h);
            CHECK(std::abs(r.volume / exact - 1.0) < 1e-3);
            CHECK(r.q_min > 0.0);
            CHECK(r.closed);
        }
    }
}

} // namespace

TEST_CASE("sharp edges stay sharp on a slanted wall", "[cad][sharp_edges]") {
    check({{{{0, 0}, {30, 0}, {26, 18}, {3, 14}}, 0, 9}}, {3.0, 2.0}, "slanted_wall");
}

TEST_CASE("sharp edges stay sharp on a wedge", "[cad][sharp_edges]") {
    check({{{{0, 0}, {40, 0}, {40, 10}, {0, 2}}, 0, 20}}, {3.0, 2.0}, "wedge");
}

TEST_CASE("sharp edges stay sharp in a V notch", "[cad][sharp_edges]") {
    check({{{{0, 0}, {60, 0}, {60, 12}, {33, 12}, {30, 7}, {27, 12}, {0, 12}}, 0, 8}},
          {2.0, 1.5}, "v_notch");
}

TEST_CASE("sharp edges stay sharp on an outline of odd angles",
          "[cad][sharp_edges]") {
    const Prism plate{{{0, 9},
                       {4.5, 1.5},
                       {17, 0},
                       {22, 8.5},
                       {31, 12.5},
                       {23.5, 17},
                       {18, 14.5},
                       {16.5, 24},
                       {3.5, 18}},
                      0,
                      8};
    check({plate}, {1.7, 1.3}, "odd_outline");
}
