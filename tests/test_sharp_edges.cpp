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
#include <initializer_list>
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
    double sag = 0.0;    // what a straight mesh edge has to leave of the tightest rounding
    double volume = 0.0; // of the cells
    double q_min = 1.0;
    bool closed = true;  // every outer mesh edge is between exactly two faces
    std::string note;
    std::vector<Vec> nodes; // turned back
};

// The number after `key` in the mesher's note, for example "corners_left=".
double said(const std::string& note, const std::string& key) {
    const auto at = note.find(" " + key, note.find("sharp_edges"));
    REQUIRE(at != std::string::npos);
    return std::stod(note.substr(at + 1 + key.size()));
}

// What the pass says about itself: nothing undone and nothing left over.
void check_note(const std::string& note) {
    REQUIRE(note.find("sharp_edges") != std::string::npos);
    CHECK(note.find("REVERTED") == std::string::npos);
    CHECK(note.find("SKIPPED") == std::string::npos);
    CHECK(said(note, "corners_left=") == 0.0);
    CHECK(said(note, "length_left=") == 0.0);
}

Result mesh(const std::vector<Prism>& prisms, double h, const Eigen::Matrix3d& turn,
            const std::string& name) {
    const auto path =
        std::filesystem::temp_directory_path() / ("sharp_edges_" + name + ".step");
    polymesh::testsupport::write_prisms_step(path, prisms, turn);
    const auto model = polymesh::pipeline::Model::load(path.string());
    std::filesystem::remove(path);
    REQUIRE(model.cad);
    const auto out = polymesh::pipeline::volume_mesh(
        model, h, polymesh::pipeline::VolumeMesher::kGradedTet, 2, true);
    Result r;
    r.note = out.mesher_note;
    const auto& x = out.mesh.nodes;
    for (const Vec& p : x) {
        r.nodes.push_back(turn.transpose() * p);
    }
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
        r.closed = r.closed && n.size() == 2;
        if (n.size() != 2 || std::abs(n[0].dot(n[1])) < std::cos(0.17)) {
            sharp.emplace_back(x[edge.first], x[edge.second]);
        }
    }
    double longest = 0.0;
    for (const auto& [c, d] : sharp) {
        longest = std::max(longest, (c - d).norm());
    }
    const auto look = [&](const Vec& p) {
        double least = 1e30;
        for (const auto& [c, d] : sharp) {
            least = std::min(least, to_segment(p, c, d));
        }
        r.off = std::max(r.off, least);
    };
    for (const Prism& prism : prisms) {
        const auto sides = polymesh::testsupport::sides_of(prism);
        const std::size_t n = sides.at.size();
        for (std::size_t i = 0; i < n; ++i) {
            const Eigen::Vector2d a = sides.at[i], b = sides.at[(i + 1) % n];
            const double radius = sides.radius[i];
            for (int k = 0; k <= 50; ++k) {
                const double u = k / 50.0;
                Eigen::Vector2d p = a + u * (b - a);
                if (radius > 0.0) { // out to the circle
                    p = sides.centre[i] + radius * (p - sides.centre[i]).normalized();
                }
                look(turn * Vec(p.x(), p.y(), prism.z0));
                look(turn * Vec(p.x(), p.y(), prism.z1));
                // The upright edge is sharp unless a rounding starts or ends there.
                if (radius == 0.0 && sides.radius[(i + n - 1) % n] == 0.0) {
                    look(turn * Vec(a.x(), a.y(), prism.z0 + u * (prism.z1 - prism.z0)));
                }
            }
            if (radius > 0.0) {
                r.sag = std::max(r.sag, longest * longest / (8.0 * radius));
            }
        }
    }
    return r;
}

double area(const Prism& p) {
    double twice = 0.0;
    for (std::size_t i = 0; i < p.radius.size(); ++i) { // what the rounding takes away
        if (p.radius[i] > 0.0) {
            const std::size_t n = p.outline.size();
            const Eigen::Vector2d at = p.outline[i];
            const Eigen::Vector2d in = (p.outline[(i + n - 1) % n] - at).normalized();
            const Eigen::Vector2d on = (p.outline[(i + 1) % n] - at).normalized();
            const double full = std::acos(in.dot(on));
            twice -= p.radius[i] * p.radius[i] *
                     (2.0 / std::tan(0.5 * full) - (std::acos(-1.0) - full));
        }
    }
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
            CAPTURE(r.off, r.sag, r.volume / exact, r.q_min, r.note);
            check_note(r.note);
            CHECK(r.off < 0.02 * h + r.sag);
            // A rounding is meshed with straight cells, which leaves out a little.
            CHECK(std::abs(r.volume / exact - 1.0) < (r.sag > 0.0 ? 1e-2 : 1e-3));
            CHECK(r.q_min > 0.0);
            CHECK(said(r.note, "minQ=") >= 0.035); // the limit of the pass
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

TEST_CASE("sharp edges stay sharp on an outline of odd angles", "[cad][sharp_edges]") {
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

// The four walls run into each other over the three roundings, so only the faces themselves
// tell that the fourth corner is a sharp edge between two of them.
TEST_CASE("a sharp edge stays sharp between walls that also join over roundings",
          "[cad][sharp_edges]") {
    check({{{{0, 0}, {30, 0}, {27, 20}, {2, 17}}, 0, 10, {0, 4, 4, 4}}}, {2.5, 1.5},
          "three_rounded");
}

TEST_CASE("sharp edges closer than an element stay apart", "[cad][sharp_edges]") {
    check({{{{0, 0}, {29.2, 0}, {30, 0.8}, {27, 18}, {3, 15}}, 0, 9}}, {2.5, 2.0},
          "small_chamfer");
}

TEST_CASE("sharp edges stay sharp on a thin plate", "[cad][sharp_edges]") {
    check({{{{0, 0}, {30, 0}, {26, 18}, {3, 14}}, 0, 2}}, {2.0, 1.5}, "thin_plate");
}

TEST_CASE("the mesh of a mirrored part stays mirrored", "[cad][sharp_edges][symmetry]") {
    if (!polymesh::geom::occ_enabled()) {
        SKIP("OpenCASCADE disabled");
    }
    // Mirrored about x = 20 and z = 5, with slanted ends.
    const Prism bar{{{0, 0}, {40, 0}, {32, 12}, {8, 12}}, 0, 10};
    for (const double h : {3.0, 2.0}) {
        const Result r = mesh({bar}, h, Eigen::Matrix3d::Identity(), "mirrored");
        CAPTURE(h, r.off, r.note);
        check_note(r.note);
        CHECK(r.off < 0.02 * h);
        for (const bool along_x : {true, false}) {
            std::size_t alone = 0;
            for (const Vec& p : r.nodes) {
                const Vec q = along_x ? Vec(40.0 - p.x(), p.y(), p.z())
                                      : Vec(p.x(), p.y(), 10.0 - p.z());
                alone += std::none_of(r.nodes.begin(), r.nodes.end(), [&](const Vec& o) {
                    return (o - q).norm() < 1e-6;
                });
            }
            CAPTURE(along_x);
            CHECK(alone == 0);
        }
    }
}

// Rims are rings: the point where the BRep closes them is no corner.
TEST_CASE("the rims of a hole are followed all the way round", "[cad][sharp_edges]") {
    if (!polymesh::geom::occ_enabled()) {
        SKIP("OpenCASCADE disabled");
    }
    const auto model = polymesh::pipeline::Model::load("tests/fixtures/parts/plate_hole.step");
    const auto out = polymesh::pipeline::volume_mesh(
        model, 0.008, polymesh::pipeline::VolumeMesher::kGradedTet, 2, true);
    CAPTURE(out.mesher_note);
    check_note(out.mesher_note);
}

// A gap narrower than an element: a change that would push one wall through the other is
// refused by itself, the rest of the pass stays.
TEST_CASE("a narrow gap does not undo the sharp edges elsewhere", "[cad][sharp_edges]") {
    if (!polymesh::geom::occ_enabled()) {
        SKIP("OpenCASCADE disabled");
    }
    const auto model = polymesh::pipeline::Model::load("tests/fixtures/parts/hairpin_gap.step");
    const auto out = polymesh::pipeline::volume_mesh(
        model, 1.6, polymesh::pipeline::VolumeMesher::kGradedTet, 2, true);
    CAPTURE(out.mesher_note);
    REQUIRE(out.mesher_note.find("sharp_edges") != std::string::npos);
    CHECK(out.mesher_note.find("REVERTED") == std::string::npos);
}
