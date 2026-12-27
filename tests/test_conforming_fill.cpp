// SPDX-License-Identifier: BSD-3-Clause
// The conforming tetrahedral fill: every CAD vertex and edge is in the mesh, the skin follows
// the faces in both directions, and an oversized request is refused early. The parts include
// openings several times narrower than the element size, where three nodes of one bore can be
// joined straight across it.

#include "geom/cad_model.hpp"
#include "geom/cad_topology.hpp"
#include "geom/step.hpp"
#include "mesh/cell_validity.hpp"
#include "mesh/conforming_fill.hpp"
#include "mesh/geogram_clip.hpp"
#include "pipeline/scene.hpp"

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
#include <numeric>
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
    Part part{
        polymesh::geom::load_cad("tests/fixtures/conforming/" + name + ".step").scaled(1e-3),
        {}};
    part.topo = polymesh::geom::extract_topology(part.cad, 24);
    return part;
}

ConformingFillOutput fill(const Part& part, double h, std::size_t max_tets = 400000) {
    return polymesh::mesh::conforming_tet_fill(
        part.cad, part.topo, part.cad.tessellate(0.02 * h, 0.2), h, {}, max_tets);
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

// How far the edges of the part are from the skin of the mesh.
double farthest_edge(const Part& part, const ConformingFillOutput& mesh) {
    const auto facets = skin(mesh);
    double worst = 0.0;
    for (const auto& edge : part.topo.edges) {
        for (const Vec& p : edge.samples) {
            double least = std::numeric_limits<double>::infinity();
            for (const auto& f : facets) {
                least = std::min(least, facet_distance(p, mesh.nodes[f[0]], mesh.nodes[f[1]],
                                                       mesh.nodes[f[2]]));
            }
            worst = std::max(worst, least);
        }
    }
    return worst;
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
    const auto c = GENERATE(
        Case{"turned_l", 6.0, 22500.0, 1e-9}, Case{"turned_l", 2.5, 22500.0, 1e-9},
        Case{"bore_1mm", 6.0, 30.0 * 30.0 * 20.0 - kPi * 5.0, 1e-3},
        Case{"thin_tube", 5.0, kPi * 39.0 * 0.5 * 10.0 * 2.0, 0.06},
        Case{"slot_1mm", 5.0, 5800.0, 1e-9},
        Case{"round_slot", 8.0, 40.0 * 20.0 * 8.0 - 8.0 * (36.0 + kPi), 0.01},
        Case{"cone_tip", 4.0, kPi * 2000.0 / 3.0, 0.06},
        Case{"sphere", 5.0, kPi * 4000.0 / 3.0, 0.06},
        Case{"torus", 4.0, 2.0 * kPi * kPi * 500.0, 0.06},
        Case{"cylinder", 5.0, kPi * 1920.0, 0.04}, Case{"filleted", 6.0, 5949.835, 0.01},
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
        Case{"quarter_tube", 3.0, kPi * 9000.0, 0.01},
        // A wall that narrows to nothing where a hole touches the outside.
        Case{"hole_on_edge", 5.0, 40.0 * 20.0 * 8.0 - kPi * 128.0, 0.01},
        // An engraved mark with a wall smaller than a tenth of the element size.
        Case{"shallow_mark", 9.0, 24.0 * 16.0 * 6.0 - 0.6, 1e-6},
        // The inside of a shelled part, whose roundings are offset surfaces.
        Case{"shelled_box", 6.0, 1904.2111, 0.02},
        // A fillet that runs out to nothing: its tip asks for elements of half a micron.
        Case{"fading_fillet", 6.0, 2820.8631, 0.01},
        Case{"fading_fillet", 3.0, 2820.8631, 0.01},
        // Two pipes with a rounded joint, whose surface and edges are splines.
        Case{"tee", 4.0, 9339.4224, 0.03});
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
        // One node stands for the corners at the tip of a fading fillet, a micron apart.
        const bool twin = std::any_of(
            part.topo.vertices.begin(), part.topo.vertices.end(), [&](const auto& other) {
                return &other != &vertex && (other.position - vertex.position).norm() < 2e-6;
            });
        CHECK(nearest <= (twin ? 2e-6 : exact));
    }

    // Mesh to CAD: the middle of every outer facet and side is near the part's surface.
    // CAD to mesh: every sample of a CAD edge and face has mesh skin next to it.
    const auto facets = skin(mesh);
    double off = 0.0;
    std::set<std::pair<std::uint32_t, std::uint32_t>> sides;
    std::vector<Eigen::AlignedBox3d> boxes;
    for (const auto& face : part.topo.faces) {
        boxes.emplace_back();
        for (const Vec& sample : face.samples) {
            boxes.back().extend(sample);
        }
    }
    const auto check = [&](const Vec& p, double length) {
        double nearest = std::numeric_limits<double>::infinity();
        // The foot on any face is a point of the part, so it is never nearer than the nearest
        // one.
        for (const auto& face : part.topo.faces) {
            if (boxes[face.id].exteriorDistance(p) > length) {
                continue;
            }
            if (const auto q = polymesh::geom::foot_on_face(part.cad, face.id, p)) {
                nearest = std::min(nearest, q->distance);
            }
        }
        if (nearest > 0.1 * length) {
            for (const auto& face : part.topo.faces) {
                if (const auto q =
                        polymesh::geom::project_point_on_face(part.cad, face.id, p)) {
                    nearest = std::min(nearest, q->distance);
                }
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

TEST_CASE("a small size asked for at one place holds inside the part too",
          "[conforming_fill]") {
    if (!polymesh::geom::occ_enabled() || !polymesh::mesh::geogram_available()) {
        SKIP("needs OpenCASCADE and Geogram");
    }
    const Part part = load("cylinder"); // radius 8, length 30
    const auto surface = part.cad.tessellate(8e-5, 0.2);
    Eigen::AlignedBox3d box;
    for (const Vec& v : surface.vertices) {
        box.extend(v);
    }
    constexpr double kH = 4e-3;
    constexpr double kSmall = 5e-4;
    const Vec at(box.center().x(), box.center().y(), box.min().z()); // the middle of one end
    const auto size = [&](const Vec& p) {
        return kSmall + 0.5 * std::max(0.0, (p - at).norm() - 2e-3);
    };
    const auto mesh =
        polymesh::mesh::conforming_tet_fill(part.cad, part.topo, surface, kH, size, 400000);
    REQUIRE(mesh.refused.empty());
    std::size_t small = 0;
    double worst = 0.0;
    for (const auto& t : mesh.tets) {
        const Vec mid =
            0.25 * (mesh.nodes[t[0]] + mesh.nodes[t[1]] + mesh.nodes[t[2]] + mesh.nodes[t[3]]);
        double longest = 0.0;
        for (std::size_t i = 0; i < 4; ++i) {
            for (std::size_t j = i + 1; j < 4; ++j) {
                longest = std::max(longest, (mesh.nodes[t[i]] - mesh.nodes[t[j]]).norm());
            }
        }
        small += size(mid) <= kSmall ? 1 : 0;
        worst = std::max(worst, longest / std::min(kH, size(mid)));
    }
    // Half a ball of radius 2 mm. Elements of the full size below the fine face were nine
    // times too long.
    CHECK(small > 500);
    CHECK(worst < 2.6);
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
                if (const auto q =
                        polymesh::geom::project_point_on_face(part.cad, face.id, p)) {
                    nearest = std::min(nearest, q->distance);
                }
            }
            worst = std::max(worst, nearest);
        }
    }
    CHECK(worst < 1e-9);
}

// Where the part touches itself there is a place that no size draws. It used to cost the
// whole part its corners and edges.
TEST_CASE("conforming fill meshes a part that touches itself", "[conforming_fill]") {
    if (!polymesh::geom::occ_enabled() || !polymesh::mesh::geogram_available()) {
        SKIP("needs OpenCASCADE and Geogram");
    }
    constexpr double kPi = std::numbers::pi;
    struct Touch {
        Case part;
        bool open;  // a gap that narrows to nothing
        int bodies; // what holds together
    };
    const auto c = GENERATE(
        // A pin that rests in a wider bore: the two round faces touch along one line.
        Touch{{"pin_on_line", 4.0, 0.0, 0.0}, true, 1},
        // A channel that runs out through the top of its block at 7 degrees and leaves a wedge
        // as sharp. Flat cells remain on the top face beside the corners of the wedge.
        Touch{{"ramped_channel", 1.8, 11395.494, 1e-3}, false, 1},
        Touch{{"ramped_channel", 1.6, 11395.494, 1e-3}, false, 1},
        // A round bar, half sunk in its block, that lies against a wall along one line. The
        // gap beside that line narrows to nothing, and below it is a closed channel.
        Touch{{"bar_on_wall", 3.2, 2902.175, 0.01}, false, 1},
        Touch{{"bar_on_wall", 2.0, 2902.175, 0.005}, false, 1},
        Touch{{"bar_on_wall", 1.3, 2902.175, 0.005}, false, 1},
        // Two blocks that share one edge, stored once with each of them.
        Touch{{"boxes_on_edge", 5.0, 8000.0, 1e-9}, false, 2},
        // A pin that touches the edge of its plate in one point. The CAD kernel reads the rim
        // between them twice, which it calls invalid. The copy is dropped on loading.
        Touch{{"doubled_rim", 3.0, 79.476 * 2.3 + 15.46 * 2.4 + kPi * 4.81 * 3.6, 0.01},
              false,
              1});
    CAPTURE(c.part.part);
    const Part part = load(c.part.part);
    const auto mesh = fill(part, 1e-3 * c.part.h_mm);
    CAPTURE(mesh.refused, mesh.rounds, mesh.tets.size(), mesh.q_min);
    REQUIRE(mesh.ok);
    CHECK(mesh.left_open.empty() != c.open);
    CHECK(mesh.q_min > 0.01);
    CHECK(mesh.tets.size() < 40000);
    double volume = 0.0;
    for (const auto& t : mesh.tets) {
        const double v = tet_volume(mesh, t);
        REQUIRE(v > 0.0);
        volume += 1e9 * v;
    }
    CAPTURE(volume, c.part.volume_mm3);
    if (c.part.volume_mm3 > 0.0) {
        CHECK(std::abs(volume / c.part.volume_mm3 - 1.0) < c.part.volume_tol);
    }
    for (const auto& vertex : part.topo.vertices) {
        CHECK(std::any_of(mesh.nodes.begin(), mesh.nodes.end(),
                          [&](const Vec& p) { return (p - vertex.position).norm() < 1e-9; }));
    }
    // One closed skin, and bodies that only touch share no node.
    std::map<std::pair<std::uint32_t, std::uint32_t>, int> uses;
    for (const auto& f : skin(mesh)) {
        for (std::size_t k = 0; k < 3; ++k) {
            ++uses[std::minmax(f[k], f[(k + 1) % 3])];
        }
    }
    CHECK(std::all_of(uses.begin(), uses.end(),
                      [](const auto& use) { return use.second == 2; }));
    std::vector<std::uint32_t> to(mesh.nodes.size());
    std::iota(to.begin(), to.end(), 0U);
    const auto root = [&](std::uint32_t n) {
        while (to[n] != n) {
            n = to[n] = to[to[n]];
        }
        return n;
    };
    for (const auto& t : mesh.tets) {
        for (const auto n : t) {
            to[root(n)] = root(t[0]);
        }
    }
    std::set<std::uint32_t> bodies;
    for (const auto& t : mesh.tets) {
        bodies.insert(root(t[0]));
    }
    CHECK(static_cast<int>(bodies.size()) == c.bodies);
}

// The two copies of that rim cancelled each other out. The plate then ran on across the boss,
// and the mesh filled the bore of the boss with a ragged plug. In the second part, a 20 x 20 x
// 5 mm plate with an 8 mm hole, the file itself lists the rim of the hole twice on one face.
TEST_CASE("a rim that a face has twice still bounds one hole", "[conforming_fill][geom]") {
    if (!polymesh::geom::occ_enabled() || !polymesh::mesh::geogram_available()) {
        SKIP("needs OpenCASCADE and Geogram");
    }
    const auto [name, volume_mm3] = GENERATE(table<const char*, double>(
        {{"doubled_rim", 274.31},
         {"rim_listed_twice", 5.0 * (400.0 - 16.0 * std::numbers::pi)}}));
    CAPTURE(name);
    const Part part = load(name);
    const auto surface = part.cad.tessellate(2e-6, 0.05);
    double volume = 0.0;
    for (const auto& t : surface.triangles) {
        volume +=
            1e9 *
            surface.vertices[t[0]].dot(surface.vertices[t[1]].cross(surface.vertices[t[2]])) /
            6.0;
    }
    CHECK(std::abs(volume / volume_mm3 - 1.0) < 1e-3);
    const double h = GENERATE(0.6e-3, 1.4e-3, 3e-3);
    const auto mesh = fill(part, h);
    CAPTURE(h, mesh.refused);
    REQUIRE(mesh.ok);
    double off = 0.0;
    for (const auto& f : skin(mesh)) {
        for (const auto n : f) {
            const auto foot =
                polymesh::geom::project_point_on_surface(part.cad, mesh.nodes[n]);
            REQUIRE(foot);
            off = std::max(off, foot->distance);
        }
    }
    CHECK(off < 0.01 * h);
}

TEST_CASE("conforming fill gives up early on a gap that is narrow all around",
          "[conforming_fill]") {
    if (!polymesh::geom::occ_enabled() || !polymesh::mesh::geogram_available()) {
        SKIP("needs OpenCASCADE and Geogram");
    }
    // The bore is only 0.35 mm wider than the pin in it. A mesh would join the two over a
    // third of the bore.
    const auto mesh = fill(load("pin_in_bore"), 1.6e-3);
    CHECK_FALSE(mesh.ok);
    CHECK(mesh.rounds <= 8);
    CHECK(mesh.refused.find("close in on each other") != std::string::npos);
}

// Two bodies joined with outlines that differ by hundredths leave a step all along the seam.
// Elements that fit in it are tiny, and no layout with them ever settled.
TEST_CASE("conforming fill leaves out a step far lower than an element", "[conforming_fill]") {
    if (!polymesh::geom::occ_enabled() || !polymesh::mesh::geogram_available()) {
        SKIP("needs OpenCASCADE and Geogram");
    }
    struct Step {
        Case part;
        std::size_t faces;
        double height_mm;
    };
    const auto [c, faces, height_mm] =
        GENERATE(Step{{"ledge_block", 6.0, 8024.036, 0.005}, 1, 0.03},
                 Step{{"ledge_block", 4.5, 8024.036, 0.005}, 1, 0.03},
                 Step{{"ledge_shaft", 4.0, 4036.3465, 0.04}, 1, 0.03},
                 // A round groove that ends ten microns below the top, beside a sharp edge.
                 Step{{"u_groove", 3.0, 3612.8453, 0.01}, 2, 0.01});
    CAPTURE(c.part, c.h_mm);
    const auto mesh = fill(load(c.part), 1e-3 * c.h_mm);
    CAPTURE(mesh.refused, mesh.tets.size(), mesh.h_min, mesh.q_min);
    REQUIRE(mesh.ok);
    CHECK(mesh.left_out.size() == faces);
    for (const auto& step : mesh.left_out) {
        CHECK(std::abs(1e3 * step.height - height_mm) < 1e-4);
        CHECK(step.drawn_below <= 1e-3 * c.h_mm);
    }
    CHECK(mesh.tets.size() < 20000);
    CHECK(mesh.q_min > 0.05);
    double volume = 0.0;
    for (const auto& t : mesh.tets) {
        volume += 1e9 * tet_volume(mesh, t);
    }
    CAPTURE(volume, c.volume_mm3);
    CHECK(std::abs(volume / c.volume_mm3 - 1.0) < c.volume_tol);
    // One closed skin.
    std::map<std::pair<std::uint32_t, std::uint32_t>, int> uses;
    for (const auto& f : skin(mesh)) {
        for (std::size_t k = 0; k < 3; ++k) {
            ++uses[std::minmax(f[k], f[(k + 1) % 3])];
        }
    }
    CHECK(std::all_of(uses.begin(), uses.end(),
                      [](const auto& use) { return use.second == 2; }));
}

TEST_CASE("conforming fill keeps a step below the size it reports for it",
          "[conforming_fill]") {
    if (!polymesh::geom::occ_enabled() || !polymesh::mesh::geogram_available()) {
        SKIP("needs OpenCASCADE and Geogram");
    }
    const Part part = load("ledge_shaft");
    const auto coarse = fill(part, 4e-3);
    REQUIRE(coarse.ok);
    REQUIRE(coarse.left_out.size() == 1);
    const double drawn_below = coarse.left_out.front().drawn_below;
    CAPTURE(drawn_below);
    CHECK(fill(part, 1.02 * drawn_below).left_out.size() == 1);
    const auto fine = fill(part, 0.98 * drawn_below);
    REQUIRE(fine.ok);
    CHECK(fine.left_out.empty());
}

// Steps of 1 to 5 % of an element. They were left out, and the skin was as far from the part.
TEST_CASE("conforming fill draws a low step", "[conforming_fill]") {
    if (!polymesh::geom::occ_enabled() || !polymesh::mesh::geogram_available()) {
        SKIP("needs OpenCASCADE and Geogram");
    }
    // A pad 0.04 mm high, a step of 0.08 mm all around a rounded outline, and one of 0.04 mm
    // that narrows to nothing where the outline turns.
    const auto* const name = GENERATE("low_pad", "low_rounded_step", "step_that_narrows");
    const double h = GENERATE(2e-3, 2.5e-3, 3e-3);
    const Part part = load(name);
    const auto mesh = fill(part, h);
    CAPTURE(name, h, mesh.refused, mesh.rounds, mesh.tets.size());
    REQUIRE(mesh.ok);
    CHECK(mesh.left_out.empty());
    CHECK(mesh.rounds <= 2);
    CHECK(mesh.tets.size() < 15000);
    if (std::string(name) == "low_pad") { // the others have round edges, which facets cut
        CHECK(farthest_edge(part, mesh) < 1e-3 * h);
    }
    // Every edge that is not tiny has nodes of its own.
    std::set<std::uint32_t> drawn;
    for (const auto& owner : mesh.owners) {
        if (owner.kind == polymesh::mesh::BoundarySupportKind::kCadEdge) {
            drawn.insert(owner.id);
        }
    }
    for (const auto& edge : part.topo.edges) {
        CAPTURE(edge.id, edge.length);
        CHECK((edge.length < 2.0 * h || drawn.contains(edge.id)));
    }
}

// The two halves of a block are 0.03 mm out of line on all four sides. Left out, the step
// moves the corners along the diagonal, by 0.042 mm.
TEST_CASE("conforming fill leaves out no step that moves a corner too far",
          "[conforming_fill]") {
    if (!polymesh::geom::occ_enabled() || !polymesh::mesh::geogram_available()) {
        SKIP("needs OpenCASCADE and Geogram");
    }
    const double h = GENERATE(3.2e-3, 4e-3);
    const Part part = load("ledge_block");
    const auto mesh = fill(part, h);
    CAPTURE(h, mesh.refused, mesh.tets.size());
    REQUIRE(mesh.ok);
    CHECK(mesh.left_out.empty());
    CHECK(farthest_edge(part, mesh) < 1e-3 * h);
}

// A bore 0.001 mm under a face. Every cell in that wall is flat, and the nodes of the bore
// slid away from it, until sides almost three elements long cut through the bore.
TEST_CASE("conforming fill keeps nodes in a wall as thin as nothing", "[conforming_fill]") {
    if (!polymesh::geom::occ_enabled() || !polymesh::mesh::geogram_available()) {
        SKIP("needs OpenCASCADE and Geogram");
    }
    const double h = 1e-3;
    const auto mesh = fill(load("bore_under_a_face"), h);
    CAPTURE(mesh.refused, mesh.tets.size());
    REQUIRE(mesh.ok);
    double longest = 0.0;
    for (const auto& f : skin(mesh)) {
        for (std::size_t k = 0; k < 3; ++k) {
            longest =
                std::max(longest, (mesh.nodes[f[k]] - mesh.nodes[f[(k + 1) % 3]]).norm());
        }
    }
    CHECK(longest < 2.4 * h); // 2.8 before
}

// A counterbore 0.15 mm deep that breaks 0.005 mm through the side of its plate. Its rim
// leaves the side almost in the same direction, and the size fell there to a twentieth.
TEST_CASE("conforming fill meshes a counterbore that breaks through a side",
          "[conforming_fill]") {
    if (!polymesh::geom::occ_enabled() || !polymesh::mesh::geogram_available()) {
        SKIP("needs OpenCASCADE and Geogram");
    }
    const double h = GENERATE(1.5e-3, 2e-3, 2.5e-3, 3e-3, 4e-3);
    const auto mesh = fill(load("counterbore_through_side"), h);
    CAPTURE(h, mesh.refused, mesh.rounds, mesh.tets.size());
    REQUIRE(mesh.ok);
    CHECK(mesh.left_out.empty());
    CHECK(mesh.rounds <= 2);        // 6 to 11 before
    CHECK(mesh.tets.size() < 3000); // 3600 to 4600 before
}

// The rim of a thin plate is as narrow as such a step, but the skin turns back behind it.
TEST_CASE("conforming fill keeps the rim of a thin plate", "[conforming_fill]") {
    if (!polymesh::geom::occ_enabled() || !polymesh::mesh::geogram_available()) {
        SKIP("needs OpenCASCADE and Geogram");
    }
    // At 1 mm the nodes above and below pair up, and flat cells stand between the pairs.
    const double h = GENERATE(1e-3, 3e-3);
    const auto mesh = fill(load("thin_plate"), h);
    CAPTURE(h, mesh.refused, mesh.tets.size());
    REQUIRE(mesh.ok);
    CHECK(mesh.left_out.empty());
    double volume = 0.0;
    for (const auto& t : mesh.tets) {
        volume += 1e9 * tet_volume(mesh, t);
    }
    CHECK(std::abs(volume / 5.04 - 1.0) < 1e-6);
}

// The CAD kernel's search is made for millimetres. In metres it stopped beside the nearest
// point on a spline, up to a millimetre away, and nodes were put there.
TEST_CASE("a point on a spline edge or face projects onto itself", "[conforming_fill][geom]") {
    if (!polymesh::geom::occ_enabled()) {
        SKIP("needs OpenCASCADE");
    }
    const Part part = load(GENERATE("tee", "fading_fillet", "loft"));
    double edges = 0.0, faces = 0.0;
    for (const auto& edge : part.topo.edges) {
        for (const Vec& p : edge.samples) {
            const auto q = polymesh::geom::project_point_on_edge(part.cad, edge.id, p);
            REQUIRE(q);
            edges = std::max(edges, (q->point - p).norm());
        }
    }
    for (const auto& face : part.topo.faces) {
        for (const Vec& p : face.samples) {
            const auto q = polymesh::geom::project_point_on_face(part.cad, face.id, p);
            REQUIRE(q);
            faces = std::max(faces, (q->point - p).norm());
        }
    }
    // The file gives its edges to a tenth of a micron.
    CHECK(edges < 5e-7);
    CHECK(faces < 5e-7);
}

TEST_CASE("the quick foot on a spline face is the nearest point", "[conforming_fill][geom]") {
    if (!polymesh::geom::occ_enabled()) {
        SKIP("needs OpenCASCADE");
    }
    const Part part = load(GENERATE("loft", "shelled_box"));
    std::size_t compared = 0;
    for (const auto& face : part.topo.faces) {
        if (face.kind == polymesh::geom::CadSurfaceKind::kPlane) {
            continue;
        }
        for (std::size_t i = 0; i < face.samples.size(); ++i) {
            const auto x = static_cast<double>(i);
            const Vec p = face.samples[i] +
                          3e-4 * Vec(std::sin(1.7 * x), std::cos(2.3 * x), std::sin(0.7 * x));
            const auto exact = polymesh::geom::project_point_on_face(part.cad, face.id, p);
            const auto quick = polymesh::geom::foot_on_face(part.cad, face.id, p);
            REQUIRE(exact);
            if (exact->support_kind != polymesh::geom::CadSupportKind::kFace) {
                continue; // the nearest point is on the outline
            }
            if (!quick) {
                // Then the nearest point is on the outline after all.
                double beside = std::numeric_limits<double>::infinity();
                for (const auto& edge : part.topo.edges) {
                    if (const auto on = polymesh::geom::project_point_on_edge(
                            part.cad, edge.id, exact->point)) {
                        beside = std::min(beside, on->distance);
                    }
                }
                CHECK(beside < 1e-8);
                continue;
            }
            // The general solver's distance is exact where it finds the nearest point. On an
            // offset surface it can miss it, and its point can be micrometres beside it.
            CHECK(quick->distance < exact->distance + 1e-9);
            CHECK(std::abs((quick->point - p).norm() - quick->distance) < 1e-6);
            ++compared;
        }
    }
    CHECK(compared > 20);
}

// Next to a joint without a bend a facet may run from one face to the next. Over the rim
// between a cone and a sphere it would cut the edge.
TEST_CASE("conforming fill keeps the edge between a cone and a sphere", "[conforming_fill]") {
    if (!polymesh::geom::occ_enabled() || !polymesh::mesh::geogram_available()) {
        SKIP("needs OpenCASCADE and Geogram");
    }
    Part part{polymesh::geom::load_cad("tests/fixtures/parts/icecream_cone.step"), {}};
    part.topo = polymesh::geom::extract_topology(part.cad, 24);
    const auto mesh = fill(part, 8e-3);
    CAPTURE(mesh.refused, mesh.rounds);
    REQUIRE(mesh.ok);
    CHECK(mesh.rounds == 1);
    CHECK(mesh.q_min > 0.05);
}

// The layout depends on the unit and on the size field around a part's details, so a fill that
// succeeds by itself can still be refused when a caller asks for the finished mesh.
TEST_CASE("the finished mesh keeps the edges of a shallow ramp", "[conforming_fill]") {
    if (!polymesh::geom::occ_enabled() || !polymesh::mesh::geogram_available()) {
        SKIP("needs OpenCASCADE and Geogram");
    }
    const double h = GENERATE(2.5, 2.0);
    const auto model =
        polymesh::pipeline::Model::load("tests/fixtures/conforming/ramped_channel.step");
    const auto mesh = polymesh::pipeline::volume_mesh(
        model, h, polymesh::pipeline::VolumeMesher::kGradedTet, 2, /*feature_refine=*/true);
    CAPTURE(h, mesh.conforming_refused, mesh.mesher_note);
    REQUIRE(mesh.conforming);
    CHECK(mesh.mesh.elements.size() < 40000);
}

// The side walls of that channel end in tips of 7 degrees. Up to 5 % of an element was left
// out there, so the first side of such an edge stayed undrawn, five millimetres long.
TEST_CASE("conforming fill draws the thin ends of a shallow ramp", "[conforming_fill]") {
    if (!polymesh::geom::occ_enabled() || !polymesh::mesh::geogram_available()) {
        SKIP("needs OpenCASCADE and Geogram");
    }
    const double h = GENERATE(5e-3, 6.374e-3);
    const Part part = load("ramped_channel");
    const auto mesh = fill(part, h);
    CAPTURE(h, mesh.refused, mesh.rounds);
    REQUIRE(mesh.ok);
    CHECK(farthest_edge(part, mesh) < 0.01 * h);
}

// A post in a rounded shell breaks a tenth of a millimetre through the wall, inside and
// outside. Its rim runs just in front of the inner wall at 15 degrees, and outside it leaves a
// ledge 1.5 mm long and 0.1 mm high. Half of that ledge was left out and the other half
// stayed, and the size fell to a hundredth of the asked one around both places without an end.
TEST_CASE("conforming fill meshes a post that breaks through a wall", "[conforming_fill]") {
    if (!polymesh::geom::occ_enabled() || !polymesh::mesh::geogram_available()) {
        SKIP("needs OpenCASCADE and Geogram");
    }
    const double h = GENERATE(1.6e-3, 1.9e-3, 2.24e-3, 2.7e-3, 3.2e-3);
    const Part part = load("post_through_wall");
    const auto mesh = fill(part, h);
    CAPTURE(h, mesh.refused, mesh.rounds, mesh.tets.size());
    REQUIRE(mesh.ok);
    CHECK(mesh.rounds <= 5);
    // The tip of the ledge is there.
    const auto facets = skin(mesh);
    double least = std::numeric_limits<double>::infinity();
    for (const auto& f : facets) {
        least =
            std::min(least, facet_distance(Vec(15e-3, -3.3496e-3, 3.8e-3), mesh.nodes[f[0]],
                                           mesh.nodes[f[1]], mesh.nodes[f[2]]));
    }
    CHECK(least < 0.03e-3);
}

// Two blocks side by side have their top edges 0.0003 mm apart, a rounding error. The wall
// between them has a tail as thin as that, thirteen millimetres long, and the size fell all
// along it.
TEST_CASE("conforming fill joins two edges a rounding error apart", "[conforming_fill]") {
    if (!polymesh::geom::occ_enabled() || !polymesh::mesh::geogram_available()) {
        SKIP("needs OpenCASCADE and Geogram");
    }
    const double h = GENERATE(1.5e-3, 2.5e-3, 4e-3);
    const Part part = load("hair_thin_tail");
    const auto mesh = fill(part, h);
    CAPTURE(h, mesh.refused, mesh.rounds, mesh.tets.size());
    REQUIRE(mesh.ok);
    CHECK(mesh.rounds <= 2);
    double worst = 1.0;
    for (const auto& t : mesh.tets) {
        worst = std::min(worst, polymesh::mesh::validity::tet_shape_quality(
                                    mesh.nodes[t[0]], mesh.nodes[t[1]], mesh.nodes[t[2]],
                                    mesh.nodes[t[3]]));
    }
    CHECK(worst > 0.1);
}

// Two faces 0.001 mm apart that share no edge. The nodes of one lay in the balls of the
// other's sides at every size, so the size fell to a hundredth all along the gap, and the
// bore that close under a face got no mesh at all.
TEST_CASE("conforming fill meshes faces that nearly touch", "[conforming_fill]") {
    if (!polymesh::geom::occ_enabled() || !polymesh::mesh::geogram_available()) {
        SKIP("needs OpenCASCADE and Geogram");
    }
    const auto* const name =
        GENERATE("bore_under_a_face", "bores_side_by_side", "bar_over_a_plate");
    const double h = GENERATE(1.5e-3, 2e-3, 2.5e-3, 3e-3);
    const Part part = load(name);
    const auto mesh = fill(part, h);
    CAPTURE(name, h, mesh.refused, mesh.rounds, mesh.tets.size());
    REQUIRE(mesh.ok);
    CHECK(mesh.rounds <= 2);
    CHECK(mesh.tets.size() < 8000); // up to 46000 when the size fell
}

TEST_CASE("conforming fill meshes posts that run into a curved wall", "[conforming_fill]") {
    if (!polymesh::geom::occ_enabled() || !polymesh::mesh::geogram_available()) {
        SKIP("needs OpenCASCADE and Geogram");
    }
    // The gap between post and wall is 29 degrees wide in the middle of their edge, and opens
    // towards its ends.
    const Part part = load("posts_in_a_dome");
    int rounds = 0;
    for (const double h : {1.5e-3, 2e-3, 2.5e-3, 3e-3}) {
        const auto mesh = fill(part, h);
        CAPTURE(h, mesh.refused, mesh.rounds);
        REQUIRE(mesh.ok);
        rounds += mesh.rounds;
    }
    CHECK(rounds <= 9); // 15 when nodes were laid opposite each other all along it
}
