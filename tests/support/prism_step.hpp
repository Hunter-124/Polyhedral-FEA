// SPDX-License-Identifier: BSD-3-Clause
#pragma once

// Upright prisms as STEP, drawn from their outline, for tests that need the exact edges of
// a part (box_model.hpp has no BRep).

#include <Eigen/Core>
#include <Eigen/Geometry>

#include <cmath>
#include <cstddef>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace polymesh::testsupport {

struct Prism {
    std::vector<Eigen::Vector2d> outline; ///< counter-clockwise, no repeated point
    double z0 = 0.0, z1 = 1.0;
    /// Radius of the rounding at each point of the outline; empty or 0 for a sharp corner.
    /// Only outward corners can be rounded.
    std::vector<double> radius{};
};

/// The outline with its roundings: side i runs from `at[i]` to the next point, on a circle of
/// `radius[i]` about `centre[i]` when that is above 0.
struct PrismSides {
    std::vector<Eigen::Vector2d> at, centre;
    std::vector<double> radius;
};

inline PrismSides sides_of(const Prism& prism) {
    PrismSides out;
    const std::size_t n = prism.outline.size();
    for (std::size_t i = 0; i < n; ++i) {
        const Eigen::Vector2d p = prism.outline[i];
        const double r = prism.radius.empty() ? 0.0 : prism.radius[i];
        if (r > 0.0) {
            const Eigen::Vector2d in = (prism.outline[(i + n - 1) % n] - p).normalized();
            const Eigen::Vector2d on = (prism.outline[(i + 1) % n] - p).normalized();
            const double half = 0.5 * std::acos(in.dot(on));
            out.at.push_back(p + r / std::tan(half) * in);
            out.centre.push_back(p + r / std::sin(half) * (in + on).normalized());
            out.radius.push_back(r);
            out.at.push_back(p + r / std::tan(half) * on);
        } else {
            out.at.push_back(p);
        }
        out.centre.push_back(Eigen::Vector2d::Zero());
        out.radius.push_back(0.0);
    }
    return out;
}

/// Writes one solid per prism; coordinates are turned by `turn` first.
inline void write_prisms_step(const std::filesystem::path& path,
                              const std::vector<Prism>& prisms,
                              const Eigen::Matrix3d& turn = Eigen::Matrix3d::Identity()) {
    std::string data;
    int last = 0;
    const auto put = [&](const std::string& entity) {
        data += std::format("#{}={};\n", ++last, entity);
        return last;
    };
    const auto triple = [](const char* kind, const Eigen::Vector3d& v) {
        return std::format("{}('',({:.15E},{:.15E},{:.15E}))", kind, v.x(), v.y(), v.z());
    };
    std::string solids;
    for (const Prism& prism : prisms) {
        const PrismSides sides = sides_of(prism);
        const std::size_t n = sides.at.size();
        std::vector<Eigen::Vector3d> at;
        std::vector<int> point, vertex;
        for (std::size_t i = 0; i < 2 * n; ++i) {
            const auto& p = sides.at[i % n];
            at.push_back(turn * Eigen::Vector3d(p.x(), p.y(), i < n ? prism.z0 : prism.z1));
            point.push_back(put(triple("CARTESIAN_POINT", at.back())));
            vertex.push_back(put(std::format("VERTEX_POINT('',#{})", point.back())));
        }
        // An axis up the prism through a point.
        const auto axis = [&](const Eigen::Vector2d& p, double z) {
            const int origin =
                put(triple("CARTESIAN_POINT", turn * Eigen::Vector3d(p.x(), p.y(), z)));
            const int up = put(triple("DIRECTION", turn * Eigen::Vector3d::UnitZ()));
            const int right = put(triple("DIRECTION", turn * Eigen::Vector3d::UnitX()));
            return put(std::format("AXIS2_PLACEMENT_3D('',#{},#{},#{})", origin, up, right));
        };
        struct Drawn {
            int id = 0;
            std::size_t from = 0;
        };
        std::map<std::pair<std::size_t, std::size_t>, Drawn> edges;
        std::string faces;
        const auto draw = [&](std::size_t a, std::size_t b) {
            const bool level = (a < n) == (b < n);
            const std::size_t i = a % n, j = b % n;
            // On a level, side i goes from point i to the next one.
            const bool forward = !level || (i + 1) % n == j;
            const std::size_t side = forward ? i : j;
            const std::size_t from = forward ? a : b, to = forward ? b : a;
            int curve = 0;
            if (level && sides.radius[side] > 0.0) {
                const int frame = axis(sides.centre[side], a < n ? prism.z0 : prism.z1);
                curve = put(std::format("CIRCLE('',#{},{:.15E})", frame, sides.radius[side]));
            } else {
                const int way = put(triple("DIRECTION", (at[to] - at[from]).normalized()));
                const int vector = put(std::format("VECTOR('',#{},1.)", way));
                curve = put(std::format("LINE('',#{},#{})", point[from], vector));
            }
            return Drawn{put(std::format("EDGE_CURVE('',#{},#{},#{},.T.)", vertex[from],
                                         vertex[to], curve)),
                         from};
        };
        const auto face = [&](const std::vector<std::size_t>& loop, int surface) {
            std::string oriented;
            for (std::size_t i = 0; i < loop.size(); ++i) {
                const std::size_t a = loop[i], b = loop[(i + 1) % loop.size()];
                const std::pair<std::size_t, std::size_t> key = std::minmax(a, b);
                auto it = edges.find(key);
                if (it == edges.end()) {
                    it = edges.emplace(key, draw(a, b)).first;
                }
                const int use = put(std::format("ORIENTED_EDGE('',*,*,#{},{})", it->second.id,
                                                it->second.from == a ? ".T." : ".F."));
                oriented += std::format("{}#{}", i > 0 ? "," : "", use);
            }
            const int edge_loop = put(std::format("EDGE_LOOP('',({}))", oriented));
            const int bound = put(std::format("FACE_OUTER_BOUND('',#{},.T.)", edge_loop));
            const int id = put(std::format("ADVANCED_FACE('',(#{}),#{},.T.)", bound, surface));
            faces += std::format("{}#{}", faces.empty() ? "" : ",", id);
        };
        const auto plane = [&](std::size_t a, std::size_t b, const Eigen::Vector3d& out) {
            const int normal = put(triple("DIRECTION", out.normalized()));
            const int along = put(triple("DIRECTION", (at[b] - at[a]).normalized()));
            const int frame = put(
                std::format("AXIS2_PLACEMENT_3D('',#{},#{},#{})", point[a], normal, along));
            return put(std::format("PLANE('',#{})", frame));
        };
        std::vector<std::size_t> low, high;
        for (std::size_t i = 0; i < n; ++i) {
            low.push_back(n - 1 - i);
            high.push_back(n + i);
        }
        face(low, plane(0, 1, turn * -Eigen::Vector3d::UnitZ()));
        face(high, plane(n, n + 1, turn * Eigen::Vector3d::UnitZ()));
        for (std::size_t i = 0; i < n; ++i) {
            const std::size_t j = (i + 1) % n;
            const Eigen::Vector2d d = sides.at[j] - sides.at[i];
            const int surface =
                sides.radius[i] > 0.0
                    ? put(std::format("CYLINDRICAL_SURFACE('',#{},{:.15E})",
                                      axis(sides.centre[i], prism.z0), sides.radius[i]))
                    : plane(i, j, turn * Eigen::Vector3d(d.y(), -d.x(), 0.0));
            face({i, j, j + n, i + n}, surface);
        }
        const int shell = put(std::format("CLOSED_SHELL('',({}))", faces));
        solids += std::format(",#{}", put(std::format("MANIFOLD_SOLID_BREP('',#{})", shell)));
    }
    const int origin = put("CARTESIAN_POINT('',(0.,0.,0.))");
    const int up = put("DIRECTION('',(0.,0.,1.))");
    const int right = put("DIRECTION('',(1.,0.,0.))");
    const int world = put(std::format("AXIS2_PLACEMENT_3D('',#{},#{},#{})", origin, up, right));
    const int mm = put("(LENGTH_UNIT() NAMED_UNIT(*) SI_UNIT(.MILLI.,.METRE.))");
    const int rad = put("(NAMED_UNIT(*) PLANE_ANGLE_UNIT() SI_UNIT($,.RADIAN.))");
    const int sr = put("(NAMED_UNIT(*) SI_UNIT($,.STERADIAN.) SOLID_ANGLE_UNIT())");
    const int tol = put(std::format("UNCERTAINTY_MEASURE_WITH_UNIT(LENGTH_MEASURE(1.E-07),#{},"
                                    "'distance_accuracy_value','')",
                                    mm));
    const int context =
        put(std::format("(GEOMETRIC_REPRESENTATION_CONTEXT(3) "
                        "GLOBAL_UNCERTAINTY_ASSIGNED_CONTEXT((#{})) "
                        "GLOBAL_UNIT_ASSIGNED_CONTEXT((#{},#{},#{})) "
                        "REPRESENTATION_CONTEXT('',''))",
                        tol, mm, rad, sr));
    const int shape = put(std::format("ADVANCED_BREP_SHAPE_REPRESENTATION('',(#{}{}),#{})",
                                      world, solids, context));
    const int app = put("APPLICATION_CONTEXT('automotive design')");
    const int product_context = put(std::format("PRODUCT_CONTEXT('',#{},'mechanical')", app));
    const int product = put(std::format("PRODUCT('part','part','',(#{}))", product_context));
    const int formation = put(std::format("PRODUCT_DEFINITION_FORMATION('','',#{})", product));
    const int design =
        put(std::format("PRODUCT_DEFINITION_CONTEXT('part definition',#{},'design')", app));
    const int definition =
        put(std::format("PRODUCT_DEFINITION('design','',#{},#{})", formation, design));
    const int whole = put(std::format("PRODUCT_DEFINITION_SHAPE('','',#{})", definition));
    put(std::format("SHAPE_DEFINITION_REPRESENTATION(#{},#{})", whole, shape));

    std::ofstream(path) << "ISO-10303-21;\nHEADER;\nFILE_DESCRIPTION((''),'2;1');\n"
                           "FILE_NAME('','',(''),(''),'','','');\n"
                           "FILE_SCHEMA(('AUTOMOTIVE_DESIGN { 1 0 10303 214 1 1 1 1 }'));\n"
                           "ENDSEC;\nDATA;\n"
                        << data << "ENDSEC;\nEND-ISO-10303-21;\n";
}

} // namespace polymesh::testsupport
