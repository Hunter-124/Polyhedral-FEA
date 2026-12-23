// SPDX-License-Identifier: BSD-3-Clause
#pragma once

// Upright prisms as STEP, drawn from their outline, for tests that need the exact edges of
// a part (box_model.hpp has no BRep).

#include <Eigen/Core>
#include <Eigen/Geometry>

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
};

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
        const std::size_t n = prism.outline.size();
        std::vector<Eigen::Vector3d> at;
        std::vector<int> point, vertex;
        for (std::size_t i = 0; i < 2 * n; ++i) {
            const auto& p = prism.outline[i % n];
            at.push_back(turn * Eigen::Vector3d(p.x(), p.y(), i < n ? prism.z0 : prism.z1));
            point.push_back(put(triple("CARTESIAN_POINT", at.back())));
            vertex.push_back(put(std::format("VERTEX_POINT('',#{})", point.back())));
        }
        std::map<std::pair<std::size_t, std::size_t>, int> edges;
        std::string faces;
        const auto face = [&](const std::vector<std::size_t>& loop, const Eigen::Vector3d& out) {
            std::string oriented;
            for (std::size_t i = 0; i < loop.size(); ++i) {
                const std::size_t a = loop[i], b = loop[(i + 1) % loop.size()];
                const auto key = std::minmax(a, b);
                auto [it, fresh] = edges.try_emplace(key, 0);
                if (fresh) {
                    const Eigen::Vector3d d = at[key.second] - at[key.first];
                    const int way = put(triple("DIRECTION", d.normalized()));
                    const int vector = put(std::format("VECTOR('',#{},1.)", way));
                    const int line = put(std::format("LINE('',#{},#{})", point[key.first], vector));
                    it->second = put(std::format("EDGE_CURVE('',#{},#{},#{},.T.)",
                                                 vertex[key.first], vertex[key.second], line));
                }
                oriented += std::format("{}#{}", i ? "," : "",
                                        put(std::format("ORIENTED_EDGE('',*,*,#{},{})", it->second,
                                                        a < b ? ".T." : ".F.")));
            }
            const int normal = put(triple("DIRECTION", out.normalized()));
            const Eigen::Vector3d along = (at[loop[1]] - at[loop[0]]).normalized();
            const int ref = put(triple("DIRECTION", along));
            const int frame = put(std::format("AXIS2_PLACEMENT_3D('',#{},#{},#{})",
                                              point[loop[0]], normal, ref));
            const int plane = put(std::format("PLANE('',#{})", frame));
            const int bound = put(std::format("FACE_OUTER_BOUND('',#{},.T.)",
                                              put(std::format("EDGE_LOOP('',({}))", oriented))));
            faces += std::format("{}#{}", faces.empty() ? "" : ",",
                                 put(std::format("ADVANCED_FACE('',(#{}),#{},.T.)", bound, plane)));
        };
        std::vector<std::size_t> low, high;
        for (std::size_t i = 0; i < n; ++i) {
            low.push_back(n - 1 - i);
            high.push_back(n + i);
        }
        face(low, turn * -Eigen::Vector3d::UnitZ());
        face(high, turn * Eigen::Vector3d::UnitZ());
        for (std::size_t i = 0; i < n; ++i) {
            const std::size_t j = (i + 1) % n;
            const Eigen::Vector2d d = prism.outline[j] - prism.outline[i];
            face({i, j, j + n, i + n}, turn * Eigen::Vector3d(d.y(), -d.x(), 0.0));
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
