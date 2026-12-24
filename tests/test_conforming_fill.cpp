// SPDX-License-Identifier: BSD-3-Clause
// The conforming tetrahedral fill: every CAD vertex and edge is in the mesh, the skin follows
// the faces in both directions, and an oversized request is refused early. The parts include
// openings several times narrower than the element size, where three nodes of one bore can be
// joined straight across it.

#include "geom/cad_model.hpp"
#include "geom/cad_topology.hpp"
#include "geom/step.hpp"
#include "mesh/conforming_fill.hpp"
#include "mesh/geogram_clip.hpp"

#include <Eigen/Geometry>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <numbers>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace {

using Vec = Eigen::Vector3d;
using Facet = std::array<std::uint32_t, 3>;
using polymesh::mesh::ConformingFillOutput;

struct Part {
    polymesh::geom::CadModel cad;
    polymesh::geom::CadTopology topo;
};

Part load(const std::string& name) {
    Part part{polymesh::geom::load_cad("tests/fixtures/conforming/" + name + ".step")
                  .scaled(1e-3),
              {}};
    part.topo = polymesh::geom::extract_topology(part.cad, 24);
    return part;
}

ConformingFillOutput fill(const Part& part, double h, std::size_t max_tets = 400000) {
    return polymesh::mesh::conforming_tet_fill(part.cad, part.topo,
                                               part.cad.tessellate(0.02 * h, 0.2), h, {},
                                               max_tets);
}

double tet_volume(const ConformingFillOutput& mesh, const std::array<std::uint32_t, 4>& t) {
    const Vec a = mesh.nodes[t[0]];
    return (mesh.nodes[t[1]] - a).cross(mesh.nodes[t[2]] - a).dot(mesh.nodes[t[3]] - a) / 6.0;
}

std::vector<Facet> skin(const ConformingFillOutput& mesh) {
    std::map<Facet, int> uses;
    for (const auto& t : mesh.tets) {
        for (std::size_t k = 0; k < 4; ++k) {
            Facet f{t[(k + 1) % 4], t[(k + 2) % 4], t[(k + 3) % 4]};
            std::sort(f.begin(), f.end());
            ++uses[f];
        }
    }
    std::vector<Facet> out;
    for (const auto& [f, n] : uses) {
        REQUIRE(n <= 2);
        if (n == 1) {
            out.push_back(f);
        }
    }
    return out;
}

double segment_distance(const Vec& p, const Vec& a, const Vec& b) {
    const Vec d = b - a;
    const double t = std::clamp((p - a).dot(d) / d.squaredNorm(), 0.0, 1.0);
    return (p - a - t * d).norm();
}

double facet_distance(const Vec& p, const Vec& a, const Vec& b, const Vec& c) {
    const Vec n = (b - a).cross(c - a);
    const Vec q = p - n * (n.dot(p - a) / n.squaredNorm());
    if (n.dot((b - a).cross(q - a)) >= 0.0 && n.dot((c - b).cross(q - b)) >= 0.0 &&
        n.dot((a - c).cross(q - c)) >= 0.0) {
        return (p - q).norm();
    }
    return std::min(
        {segment_distance(p, a, b), segment_distance(p, b, c), segment_distance(p, c, a)});
}

struct Case {
    const char* part;
    double h_mm;
    double volume_mm3; // from the dimensions
    double volume_tol; // chords of curved faces
};

} // namespace

TEST_CASE("conforming fill holds the part at sizes far above its details",
          "[conforming_fill]") {
    if (!polymesh::geom::occ_enabled() || !polymesh::mesh::geogram_available()) {
        SKIP("needs OpenCASCADE and Geogram");
    }
    constexpr double kPi = std::numbers::pi;
    const auto c = GENERATE(Case{"turned_l", 6.0, 22500.0, 1e-9},
                            Case{"turned_l", 2.5, 22500.0, 1e-9},
                            Case{"bore_1mm", 6.0, 30.0 * 30.0 * 20.0 - kPi * 5.0, 1e-3},
                            Case{"thin_tube", 5.0, kPi * 39.0 * 0.5 * 10.0 * 2.0, 0.06},
                            Case{"slot_1mm", 5.0, 5800.0, 1e-9},
                            Case{"round_slot", 8.0, 40.0 * 20.0 * 8.0 - 8.0 * (36.0 + kPi), 0.01},
                            Case{"cone_tip", 4.0, kPi * 2000.0 / 3.0, 0.06},
                            Case{"sphere", 5.0, kPi * 4000.0 / 3.0, 0.06},
                            Case{"torus", 4.0, 2.0 * kPi * kPi * 500.0, 0.06},
                            Case{"cylinder", 5.0, kPi * 1920.0, 0.04},
                            Case{"filleted", 6.0, 5949.835, 0.01},
                            // Slanted walls, sharp inner corners and a slot in a thin plate.
                            Case{"notched_plate", 4.5, 764.4424, 0.005},
                            Case{"notched_plate", 2.0, 764.4424, 0.005},
                            // Three walls that meet in one inner corner.
                            Case{"stepped_block", 9.0, 39313.4095, 1e-6},
                            Case{"stepped_block", 4.0, 39313.4095, 1e-6},
                            // A rounding that runs into two faces without an angle.
                            Case{"filleted_shaft", 8.0, 12836.9177, 0.03},
                            Case{"filleted_shaft", 3.0, 12836.9177, 0.03},
                            Case{"quarter_tube", 8.0, kPi * 9000.0, 0.01},
                            Case{"quarter_tube", 3.0, kPi * 9000.0, 0.01});
    CAPTURE(c.part, c.h_mm);
    const Part part = load(c.part);
    const double h = 1e-3 * c.h_mm;
    const auto mesh = fill(part, h);
    CAPTURE(mesh.refused, mesh.tets.size(), mesh.h_min, mesh.q_min);
    REQUIRE(mesh.ok);
    CHECK(mesh.q_min > 0.05);

    double volume = 0.0;
    for (const auto& t : mesh.tets) {
        const double v = tet_volume(mesh, t);
        REQUIRE(v > 0.0);
        volume += 1e9 * v;
    }
    CAPTURE(volume, c.volume_mm3);
    CHECK(std::abs(volume / c.volume_mm3 - 1.0) < c.volume_tol);

    // Every CAD vertex is a node.
    const double exact = 1e-9 * part.cad.bbox_diagonal();
    for (const auto& vertex : part.topo.vertices) {
        double nearest = std::numeric_limits<double>::infinity();
        for (const Vec& p : mesh.nodes) {
            nearest = std::min(nearest, (p - vertex.position).norm());
        }
        CHECK(nearest <= exact);
    }

    // Mesh to CAD: the middle of every outer facet and side is near the part's surface.
    // CAD to mesh: every sample of a CAD edge and face has mesh skin next to it.
    const auto facets = skin(mesh);
    double off = 0.0;
    std::set<std::pair<std::uint32_t, std::uint32_t>> sides;
    const auto check = [&](const Vec& p, double length) {
        double nearest = std::numeric_limits<double>::infinity();
        for (const auto& face : part.topo.faces) {
            if (const auto q = polymesh::geom::project_point_on_face(part.cad, face.id, p)) {
                nearest = std::min(nearest, q->distance);
            }
        }
        off = std::max(off, nearest / length);
    };
    for (const auto& f : facets) {
        const Vec &a = mesh.nodes[f[0]], &b = mesh.nodes[f[1]], &d = mesh.nodes[f[2]];
        check((a + b + d) / 3.0, std::max({(a - b).norm(), (b - d).norm(), (d - a).norm()}));
        for (std::size_t k = 0; k < 3; ++k) {
            sides.emplace(std::min(f[k], f[(k + 1) % 3]), std::max(f[k], f[(k + 1) % 3]));
        }
    }
    for (const auto& [a, b] : sides) {
        check(0.5 * (mesh.nodes[a] + mesh.nodes[b]), (mesh.nodes[a] - mesh.nodes[b]).norm());
    }
    CHECK(off < 0.23);
    const auto skin_near = [&](const Vec& p) {
        double nearest = std::numeric_limits<double>::infinity();
        double size = 0.0;
        for (const auto& f : facets) {
            const Vec &a = mesh.nodes[f[0]], &b = mesh.nodes[f[1]], &d = mesh.nodes[f[2]];
            const double to = facet_distance(p, a, b, d);
            if (to < nearest) {
                nearest = to;
                size = std::max({(a - b).norm(), (b - d).norm(), (d - a).norm()});
            }
        }
        return nearest <= std::max(0.2 * size, exact);
    };
    for (const auto& edge : part.topo.edges) {
        for (const Vec& p : edge.samples) {
            REQUIRE(skin_near(p));
        }
    }
    for (const auto& face : part.topo.faces) {
        for (const Vec& p : face.samples) {
            REQUIRE(skin_near(p));
        }
    }
}

TEST_CASE("conforming fill gives the same mesh every time", "[conforming_fill]") {
    if (!polymesh::geom::occ_enabled() || !polymesh::mesh::geogram_available()) {
        SKIP("needs OpenCASCADE and Geogram");
    }
    const auto first = fill(load("round_slot"), 5e-3);
    const auto second = fill(load("round_slot"), 5e-3);
    REQUIRE(first.ok);
    CHECK(first.tets == second.tets);
    REQUIRE(first.nodes.size() == second.nodes.size());
    for (std::size_t i = 0; i < first.nodes.size(); ++i) {
        REQUIRE(first.nodes[i] == second.nodes[i]);
    }
}

TEST_CASE("conforming fill refuses a mesh past the element limit before the first layout",
          "[conforming_fill]") {
    if (!polymesh::geom::occ_enabled() || !polymesh::mesh::geogram_available()) {
        SKIP("needs OpenCASCADE and Geogram");
    }
    const auto mesh = fill(load("filleted"), 6e-3, 300);
    CHECK_FALSE(mesh.ok);
    CHECK(mesh.rounds <= 1);
    CHECK(mesh.refused.find("limit of 300 elements") != std::string::npos);
}

// The solver's point-in-face ray lost a crossing for scattered points on a line to a corner.
// They were then projected to the outline, millimetres away.
TEST_CASE("a point well inside a flat face projects onto itself", "[conforming_fill][geom]") {
    const Part part = load("notched_plate");
    double worst = 0.0;
    for (int i = 0; i <= 400; ++i) {
        for (int j = 0; j <= 120; ++j) {
            const Vec p(1e-3 * (20.5 + 6.5 * i / 400.0), 1e-3 * (13.4 + 2.0 * j / 120.0), 0.0);
            double nearest = std::numeric_limits<double>::infinity();
            for (const auto& face : part.topo.faces) {
                if (const auto q = polymesh::geom::project_point_on_face(part.cad, face.id, p)) {
                    nearest = std::min(nearest, q->distance);
                }
            }
            worst = std::max(worst, nearest);
        }
    }
    CHECK(worst < 1e-9);
}

TEST_CASE("conforming fill gives up early on a gap that narrows to nothing", "[conforming_fill]") {
    // A pin that rests in a wider bore: the two round faces touch along one line.
    const Part part = load("pin_in_bore");
    const auto mesh = fill(part, 1.8e-3);
    CHECK_FALSE(mesh.ok);
    CHECK(mesh.rounds <= 8);
    CHECK(mesh.refused.find("close in on each other") != std::string::npos);
}
