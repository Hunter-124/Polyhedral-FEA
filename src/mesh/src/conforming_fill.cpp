// SPDX-License-Identifier: BSD-3-Clause
#include "mesh/conforming_fill.hpp"

#include "cvt_geometry.hpp"
#include "mesh/brep_fidelity.hpp"
#include "mesh/cell_validity.hpp"
#include "mesh/fill_progress.hpp"
#include "mesh/geogram_clip.hpp"

#if defined(POLYMESH_WITH_GEOGRAM) && POLYMESH_WITH_GEOGRAM
#include <Delaunay_psm.h>
// On Windows it brings in windows.h, which defines these.
#undef near
#undef far
#endif

#include <Eigen/Geometry>

#include <algorithm>
#include <bit>
#include <cmath>
#include <deque>
#include <format>
#include <limits>
#include <numbers>
#include <numeric>
#include <optional>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace polymesh::mesh {

#if defined(POLYMESH_WITH_GEOGRAM) && POLYMESH_WITH_GEOGRAM

namespace {

using Vec = Eigen::Vector3d;
using Tet = std::array<std::uint32_t, 4>;
constexpr double kInf = std::numeric_limits<double>::infinity();
constexpr std::uint32_t kNone = std::numeric_limits<std::uint32_t>::max();

constexpr double kGrowth = 0.45;   // size gained per unit of distance from a small place
constexpr double kMaxTurn = 0.35;  // radians a curve may turn over one element side
constexpr double kPack = 0.72;     // least node spacing on a face, in sizes
constexpr double kEncroach = 1.12; // clear zone around an edge segment, in half lengths
constexpr double kTie =
    1.0 - 1e-7; // a clearance met exactly counts as met, whatever the rounding
constexpr double kShrink = 0.62; // size factor at a place that did not come out right
constexpr double kPoor = 0.35;   // shape quality below which a tetrahedron is worked on
constexpr int kMaxRounds = 24;
constexpr int kMaxGrowing = 5; // rounds in a row that each refine more places than the last
// A side that turns by one radian bulges by tan(1/4)/2 = 0.128 of its length, the middle of a
// facet by a sixth. A side across a bore is a third of its length away from the wall or more.
constexpr double kSideBulge = 0.16;
constexpr double kFacetBulge = 0.22;

struct Point {
    Vec p = Vec::Zero();
    double size = 0.0;
    BoundarySupportKind kind = BoundarySupportKind::kUnknown;
    std::uint32_t id = 0;
};

struct Segment {
    std::uint32_t a = 0, b = 0;
    std::uint32_t edge = 0;
};

// Bounding boxes over items; `box(i)` gives the box of item i.
class BoxTree {
  public:
    template <class BoxOf> void build(std::size_t n, const BoxOf& box_of) {
        order_.resize(n);
        boxes_.resize(n);
        for (std::size_t i = 0; i < n; ++i) {
            order_[i] = static_cast<std::uint32_t>(i);
            boxes_[i] = box_of(i);
        }
        nodes_.clear();
        if (n > 0) {
            split(0, static_cast<std::uint32_t>(n));
        }
    }
    // Calls visit(item) for every leaf item whose node box passes `keep(box)`.
    template <class Keep, class Visit> void walk(const Keep& keep, const Visit& visit) const {
        if (nodes_.empty()) {
            return;
        }
        std::array<std::uint32_t, 96> stack{};
        std::size_t top = 0;
        stack[top++] = 0;
        while (top > 0) {
            const Node& node = nodes_[stack[--top]];
            if (!keep(node.box)) {
                continue;
            }
            if (node.right == 0) {
                for (std::uint32_t i = node.begin; i < node.end; ++i) {
                    visit(order_[i]);
                }
            } else {
                stack[top++] = node.right;
                stack[top++] = node.left;
            }
        }
    }
    [[nodiscard]] bool empty() const { return nodes_.empty(); }

  private:
    struct Node {
        Eigen::AlignedBox3d box;
        std::uint32_t begin = 0, end = 0, left = 0, right = 0;
    };
    std::uint32_t split(std::uint32_t begin, std::uint32_t end) {
        const auto id = static_cast<std::uint32_t>(nodes_.size());
        nodes_.push_back({});
        Eigen::AlignedBox3d box, mids;
        for (std::uint32_t i = begin; i < end; ++i) {
            box.extend(boxes_[order_[i]]);
            mids.extend(boxes_[order_[i]].center());
        }
        nodes_[id].box = box;
        nodes_[id].begin = begin;
        nodes_[id].end = end;
        if (end - begin > 6) {
            int axis = 0;
            mids.sizes().maxCoeff(&axis);
            const std::uint32_t half = begin + (end - begin) / 2;
            std::nth_element(order_.begin() + begin, order_.begin() + half,
                             order_.begin() + end, [&](std::uint32_t x, std::uint32_t y) {
                                 const double cx = boxes_[x].center()[axis];
                                 const double cy = boxes_[y].center()[axis];
                                 return cx != cy ? cx < cy : x < y;
                             });
            const std::uint32_t left = split(begin, half);
            const std::uint32_t right = split(half, end);
            nodes_[id].left = left;
            nodes_[id].right = right;
        }
        return id;
    }
    std::vector<std::uint32_t> order_;
    std::vector<Eigen::AlignedBox3d> boxes_;
    std::vector<Node> nodes_;
};

// Points that can be added one at a time and searched within a radius.
class PointGrid {
  public:
    explicit PointGrid(double cell) : inv_(1.0 / cell) {}
    void add(std::uint32_t id, const Vec& p) { cells_[key(cell(p))].push_back(id); }
    template <class Visit> void near(const Vec& p, double radius, const Visit& visit) const {
        const Eigen::Vector3i lo = cell(p - Vec::Constant(radius));
        const Eigen::Vector3i hi = cell(p + Vec::Constant(radius));
        for (int x = lo.x(); x <= hi.x(); ++x) {
            for (int y = lo.y(); y <= hi.y(); ++y) {
                for (int z = lo.z(); z <= hi.z(); ++z) {
                    const auto it = cells_.find(key({x, y, z}));
                    if (it == cells_.end()) {
                        continue;
                    }
                    for (const auto id : it->second) {
                        visit(id);
                    }
                }
            }
        }
    }

  private:
    [[nodiscard]] Eigen::Vector3i cell(const Vec& p) const {
        return (p * inv_).array().floor().cast<int>();
    }
    static std::uint64_t key(const Eigen::Vector3i& c) {
        const auto part = [](int v) {
            return static_cast<std::uint64_t>(static_cast<std::uint32_t>(v + (1 << 20)) &
                                              0x1fffffU);
        };
        return part(c.x()) << 42U | part(c.y()) << 21U | part(c.z());
    }
    double inv_;
    std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> cells_;
};

// Inside test by counting crossings of three skew rays with the tessellation.
class InsideTest {
  public:
    explicit InsideTest(const geom::TriSurface& surface) : surface_(surface) {
        tree_.build(surface.triangles.size(), [&](std::size_t i) {
            Eigen::AlignedBox3d box;
            for (const auto v : surface.triangles[i]) {
                box.extend(surface.vertices[v]);
            }
            return box;
        });
    }
    [[nodiscard]] bool operator()(const Vec& p) const {
        static const std::array<Vec, 3> rays{Vec(0.8191, 0.4327, 0.3767).normalized(),
                                             Vec(-0.3121, 0.8712, -0.3787).normalized(),
                                             Vec(0.2719, -0.3911, 0.8793).normalized()};
        int votes = 0;
        for (const Vec& ray : rays) {
            votes += crossings(p, ray) % 2;
        }
        return votes >= 2;
    }
    [[nodiscard]] double distance(const Vec& p, double limit) const {
        double best = limit;
        tree_.walk(
            [&](const Eigen::AlignedBox3d& box) { return box.exteriorDistance(p) < best; },
            [&](std::uint32_t t) {
                const auto& f = surface_.triangles[t];
                best = std::min(best, tri_distance(p, surface_.vertices[f[0]],
                                                   surface_.vertices[f[1]],
                                                   surface_.vertices[f[2]]));
            });
        return best;
    }

  private:
    static double seg_distance(const Vec& p, const Vec& a, const Vec& b) {
        const Vec d = b - a;
        const double l2 = d.squaredNorm();
        const double t = l2 > 0.0 ? std::clamp((p - a).dot(d) / l2, 0.0, 1.0) : 0.0;
        return (p - a - t * d).norm();
    }
    static double tri_distance(const Vec& p, const Vec& a, const Vec& b, const Vec& c) {
        const Vec n = (b - a).cross(c - a);
        const double n2 = n.squaredNorm();
        if (n2 > 0.0) {
            const double off = n.dot(p - a);
            const Vec q = p - n * (off / n2);
            if (n.dot((b - a).cross(q - a)) >= 0.0 && n.dot((c - b).cross(q - b)) >= 0.0 &&
                n.dot((a - c).cross(q - c)) >= 0.0) {
                return std::abs(off) / std::sqrt(n2);
            }
        }
        return std::min({seg_distance(p, a, b), seg_distance(p, b, c), seg_distance(p, c, a)});
    }
    [[nodiscard]] int crossings(const Vec& p, const Vec& ray) const {
        int count = 0;
        const Vec inv = ray.cwiseInverse();
        tree_.walk(
            [&](const Eigen::AlignedBox3d& box) {
                const Vec t0 = (box.min() - p).cwiseProduct(inv);
                const Vec t1 = (box.max() - p).cwiseProduct(inv);
                const double lo = t0.cwiseMin(t1).maxCoeff();
                const double hi = t0.cwiseMax(t1).minCoeff();
                return hi >= std::max(lo, 0.0) - 1e-12;
            },
            [&](std::uint32_t t) {
                const auto& f = surface_.triangles[t];
                const Vec& a = surface_.vertices[f[0]];
                const Vec e1 = surface_.vertices[f[1]] - a;
                const Vec e2 = surface_.vertices[f[2]] - a;
                const Vec h = ray.cross(e2);
                const double det = e1.dot(h);
                if (det == 0.0) {
                    return;
                }
                const Vec s = p - a;
                const double u = s.dot(h) / det;
                const Vec q = s.cross(e1);
                const double v = ray.dot(q) / det;
                if (u >= 0.0 && v >= 0.0 && u + v <= 1.0 && e2.dot(q) / det > 0.0) {
                    ++count;
                }
            });
        return count;
    }
    const geom::TriSurface& surface_;
    BoxTree tree_;
};

// The element size: the caller's, lowered near every small place found so far.
class SizeField {
  public:
    SizeField(double h, const SizeFieldFn& user) : h_(h), user_(user) {}
    void add(const Vec& p, double size) { places_.push_back({p, size}); }
    void rebuild() {
        tree_.build(places_.size(),
                    [&](std::size_t i) { return Eigen::AlignedBox3d(places_[i].first); });
        least_ = h_;
        for (const auto& [p, size] : places_) {
            least_ = std::min(least_, size);
        }
    }
    [[nodiscard]] double operator()(const Vec& p) const {
        double best = user_ ? std::min(h_, user_(p)) : h_;
        tree_.walk(
            [&](const Eigen::AlignedBox3d& box) {
                return least_ + kGrowth * box.exteriorDistance(p) < best;
            },
            [&](std::uint32_t i) {
                best = std::min(best,
                                places_[i].second + kGrowth * (places_[i].first - p).norm());
            });
        return best;
    }
    [[nodiscard]] double least() const { return least_; }
    [[nodiscard]] std::size_t count() const { return places_.size(); }

  private:
    double h_;
    const SizeFieldFn& user_;
    std::vector<std::pair<Vec, double>> places_;
    BoxTree tree_;
    double least_ = 0.0;
};

double signed_volume(const Vec& a, const Vec& b, const Vec& c, const Vec& d) {
    return (b - a).cross(c - a).dot(d - a) / 6.0;
}

class Filler {
  public:
    Filler(const geom::CadModel& cad, const geom::CadTopology& topo,
           const geom::TriSurface& surface, double h, const SizeFieldFn& user,
           std::size_t max_tets, const FillOptions& options)
        : cad_(cad), topo_(topo), inside_(surface), size_(h, user), h_(h), max_tets_(max_tets),
          progress_(options, &tets_) {
        for (const Vec& v : surface.vertices) {
            box_.extend(v);
        }
    }

    ConformingFillOutput run() {
        ConformingFillOutput out;
        if (topo_.vertices.empty() || topo_.faces.empty()) {
            out.refused = "the part has no usable CAD topology";
            return out;
        }
        join_tiny_edges();
        index_topology();
        first_sizes();
        std::string open;
        std::size_t last_added = 0;
        int growing = 0;
        for (int round = 1; round <= kMaxRounds; ++round) {
            out.rounds = round;
            size_.rebuild();
            if (size_.least() < 1e-3 * h_) {
                out.refused = "the size fell below a thousandth of the request at " + open;
                return out;
            }
            if (too_many(surface_nodes())) {
                out.refused = too_large();
                return out;
            }
            fill_progress_phase("conforming_layout", round, kMaxRounds);
            const std::size_t before = size_.count();
            lay_edges(open);
            if (size_.count() == before) {
                lay_faces();
                // The surface alone settles most of the sizes, at a fraction of the cost.
                tetrahedralize();
                check(open);
            }
            if (size_.count() == before) {
                n_surface_ = points_.size();
                lay_volume();
                if (too_many(points_.size())) {
                    out.refused = too_large();
                    return out;
                }
                tetrahedralize();
                check(open);
            }
            if (size_.count() != before) {
                const std::size_t added = size_.count() - before;
                out.refined_places += added;
                // A gap that can be meshed needs fewer new places every round. Where two faces
                // touch along a line it narrows to nothing, and every round needs more.
                growing = added > last_added ? growing + 1 : 0;
                last_added = added;
                if (growing > kMaxGrowing) {
                    out.refused = "two faces close in on each other without an end at " + open;
                    return out;
                }
                continue;
            }
            fill_progress_phase("conforming_quality");
            improve();
            if (!(worst() > 0.0) && round < kMaxRounds) {
                refine_flat(out, open);
                continue;
            }
            finish(out);
            return out;
        }
        out.refused = "an edge or face was still open after the last layout at " + open;
        return out;
    }

  private:
    struct Flat {
        Vec origin = Vec::Zero(), normal = Vec::Zero(), u = Vec::Zero(), v = Vec::Zero();
        std::vector<std::pair<Eigen::Vector2d, Eigen::Vector2d>> outline;
    };
    // ---- CAD bookkeeping ------------------------------------------------
    // CAD files hold edges far shorter than any element, left over from an operation. Their
    // two ends become one vertex; the corner moves by less than a thousandth of the size.
    void join_tiny_edges() {
        std::vector<std::uint32_t> to(topo_.vertices.size());
        std::iota(to.begin(), to.end(), 0U);
        const auto root = [&](std::uint32_t v) {
            while (to[v] != v) {
                v = to[v];
            }
            return v;
        };
        for (auto& edge : topo_.edges) {
            if (edge.length < 1e-3 * h_ && edge.v0 < to.size() && edge.v1 < to.size() &&
                edge.v0 != edge.v1) {
                const std::uint32_t a = root(edge.v0), b = root(edge.v1);
                to[std::max(a, b)] = std::min(a, b);
                edge.length = 0.0; // not an edge of the mesh any more
            }
        }
        std::vector<std::uint32_t> number(to.size(), kNone);
        std::vector<geom::CadVertex> left;
        for (std::uint32_t v = 0; v < to.size(); ++v) {
            if (to[v] == v) {
                number[v] = static_cast<std::uint32_t>(left.size());
                left.push_back(topo_.vertices[v]);
            }
        }
        vertex_id_.clear();
        for (std::uint32_t v = 0; v < to.size(); ++v) {
            if (to[v] == v) {
                vertex_id_.push_back(v);
            }
        }
        for (auto& edge : topo_.edges) {
            for (auto* v : {&edge.v0, &edge.v1}) {
                if (*v < to.size()) {
                    *v = number[root(*v)];
                }
            }
        }
        topo_.vertices = std::move(left);
    }
    void index_topology() {
        flats_.resize(topo_.faces.size());
        edge_faces_.resize(topo_.edges.size());
        vertex_faces_.resize(topo_.vertices.size());
        vertex_edges_.resize(topo_.vertices.size());
        for (const auto& face : topo_.faces) {
            for (const auto e : face.edge_ids) {
                edge_faces_[e].push_back(face.id);
            }
        }
        for (auto& faces : edge_faces_) {
            std::sort(faces.begin(), faces.end());
            faces.erase(std::unique(faces.begin(), faces.end()), faces.end());
        }
        for (const auto& edge : topo_.edges) {
            for (const auto v : {edge.v0, edge.v1}) {
                if (v >= vertex_faces_.size()) {
                    continue;
                }
                vertex_faces_[v].insert(vertex_faces_[v].end(), edge_faces_[edge.id].begin(),
                                        edge_faces_[edge.id].end());
                if (held(edge)) {
                    vertex_edges_[v].push_back(edge.id);
                }
            }
        }
        for (auto& faces : vertex_faces_) {
            std::sort(faces.begin(), faces.end());
            faces.erase(std::unique(faces.begin(), faces.end()), faces.end());
        }
    }
    // Every real edge is a chain of element sides. The seam of a closed surface is not one.
    static bool held(const geom::CadEdge& edge) {
        return edge.feature != geom::CadEdgeFeature::kSeam && edge.length > 0.0 &&
               edge.samples.size() >= 2;
    }
    [[nodiscard]] const std::vector<std::uint32_t>& faces_of(std::uint32_t i) {
        const Point& p = points_[i];
        switch (p.kind) {
        case BoundarySupportKind::kCadVertex:
            return vertex_faces_[p.id];
        case BoundarySupportKind::kCadEdge:
            return edge_faces_[p.id];
        case BoundarySupportKind::kCadFace:
            single_[0] = p.id;
            return single_;
        case BoundarySupportKind::kUnknown:
            break;
        }
        return no_faces_;
    }
    template <std::size_t N>
    [[nodiscard]] std::uint32_t common_face(const std::array<std::uint32_t, N>& nodes) {
        std::vector<std::uint32_t> common = faces_of(nodes[0]);
        for (std::size_t i = 1; i < N && !common.empty(); ++i) {
            const auto& other = faces_of(nodes[i]);
            std::erase_if(common, [&](std::uint32_t f) {
                return !std::binary_search(other.begin(), other.end(), f);
            });
        }
        return common.empty() ? kNone : common.front();
    }

    // About six tetrahedra come out per node.
    [[nodiscard]] bool too_many(std::size_t nodes) const {
        return max_tets_ > 0 && nodes > max_tets_ / 6;
    }
    [[nodiscard]] std::string too_large() const {
        return std::format("the mesh would pass the limit of {} elements: small features need "
                           "elements of {:.4g} m where {:.4g} m was asked for",
                           max_tets_, size_.least(), h_);
    }
    // Nodes the faces will take at the sizes known now, from their area alone.
    [[nodiscard]] std::size_t surface_nodes() const {
        double nodes = 0.0;
        for (const auto& face : topo_.faces) {
            double density = 1.0 / (h_ * h_);
            if (!face.samples.empty()) {
                density = 0.0;
                for (const Vec& p : face.samples) {
                    const double s = size_(p);
                    density += 1.0 / (s * s * static_cast<double>(face.samples.size()));
                }
            }
            nodes += face.area * density;
        }
        return static_cast<std::size_t>(std::min(nodes, 1e15));
    }

    // ---- sizes known before the first layout ------------------------------
    void first_sizes() {
        for (const auto& edge : topo_.edges) {
            if (!held(edge)) {
                continue;
            }
            const double least_parts = edge.v0 == edge.v1 ? 5.0 : 1.0;
            const double most = edge.length / least_parts;
            for (std::size_t i = 0; i < edge.samples.size(); ++i) {
                double s = most;
                if (i < edge.kappa_samples.size() && edge.kappa_samples[i] > 0.0) {
                    s = std::min(s, kMaxTurn / edge.kappa_samples[i]);
                }
                if (s < h_) {
                    size_.add(edge.samples[i], s);
                }
            }
        }
        for (const auto& face : topo_.faces) {
            for (std::size_t i = 0; i < face.samples.size() && i < face.kappa_samples.size();
                 ++i) {
                const double k = face.kappa_samples[i];
                if (k > 0.0 && kMaxTurn / k < h_) {
                    size_.add(face.samples[i], kMaxTurn / k);
                }
            }
        }
    }

    // ---- 1 and 2: vertices, then a chain along every edge -------------------
    void lay_edges(std::string& open) {
        points_.clear();
        segments_.clear();
        for (const auto& v : topo_.vertices) {
            points_.push_back({v.position, size_(v.position), BoundarySupportKind::kCadVertex,
                               static_cast<std::uint32_t>(&v - topo_.vertices.data())});
        }
        // One clear radius per vertex: edges that leave it at a small angle get their first
        // node at the same distance, so neither lies in the clear zone of the other.
        std::vector<double> first(topo_.vertices.size(), kInf);
        for (std::size_t v = 0; v < first.size(); ++v) {
            for (const auto e : vertex_edges_[v]) {
                const auto& edge = topo_.edges[e];
                const double parts = std::max(edge.v0 == edge.v1 ? 5.0 : 1.0,
                                              std::ceil(edge.length / points_[v].size - 0.3));
                first[v] = std::min(first[v], edge.length / parts);
            }
        }
        for (std::size_t v = 0; v < first.size(); ++v) {
            if (!narrow(static_cast<std::uint32_t>(v))) {
                first[v] = 0.0;
            }
        }
        // No short piece may be left between two clear radii, or behind one.
        for (bool changed = true; changed;) {
            changed = false;
            for (const auto& edge : topo_.edges) {
                if (!held(edge)) {
                    continue;
                }
                double &a = first[edge.v0], &b = first[edge.v1];
                const double rest = edge.length - a - b;
                double most = kInf;
                if (rest > 1e-3 * edge.length && rest < 0.5 * std::max(a, b)) {
                    most = edge.length / (a > 0.0 && b > 0.0 ? 3.0 : 2.0);
                } else if (rest < -1e-3 * edge.length &&
                           edge.length > 1.3 * size_(edge.samples[edge.samples.size() / 2])) {
                    most = 0.5 * edge.length;
                }
                for (double* r : {&a, &b}) {
                    if (*r > most * (1.0 + 1e-9)) {
                        *r = most;
                        changed = true;
                    }
                }
            }
        }
        for (const auto& edge : topo_.edges) {
            if (held(edge)) {
                chain(edge, first[edge.v0], first[edge.v1]);
            }
        }
        check_edges(open);
    }
    // Two edges leave this vertex less than about 65 degrees apart.
    [[nodiscard]] bool narrow(std::uint32_t v) const {
        std::vector<Vec> ways;
        for (const auto e : vertex_edges_[v]) {
            const auto& s = topo_.edges[e].samples;
            if (topo_.edges[e].v0 == v) {
                ways.push_back((s[1] - s[0]).normalized());
            }
            if (topo_.edges[e].v1 == v) {
                ways.push_back((s[s.size() - 2] - s.back()).normalized());
            }
        }
        for (std::size_t i = 0; i < ways.size(); ++i) {
            for (std::size_t j = i + 1; j < ways.size(); ++j) {
                if (ways[i].dot(ways[j]) > 0.42) {
                    return true;
                }
            }
        }
        return false;
    }
    void chain(const geom::CadEdge& edge, double first, double last) {
        const auto& s = edge.samples;
        std::vector<double> at(s.size(), 0.0);
        for (std::size_t i = 1; i < s.size(); ++i) {
            at[i] = at[i - 1] + (s[i] - s[i - 1]).norm();
        }
        const double total = at.back();
        const auto where = [&](double d) -> Vec {
            const auto it = std::upper_bound(at.begin(), at.end(), d);
            const auto i = static_cast<std::size_t>(std::clamp<std::ptrdiff_t>(
                it - at.begin(), 1, static_cast<std::ptrdiff_t>(at.size()) - 1));
            const double span = at[i] - at[i - 1];
            return s[i - 1] + (span > 0.0 ? (d - at[i - 1]) / span : 0.0) * (s[i] - s[i - 1]);
        };
        std::vector<double> stops{0.0, total};
        const bool closed = edge.v0 == edge.v1;
        const double from = first, to = total - last;
        if (first > 0.0 && last > 0.0 && std::abs(to - from) <= 0.02 * total &&
            total > 1.3 * size_(where(0.5 * total))) {
            stops.push_back(0.5 * (from + to));
        } else if (to - from > 0.02 * total) {
            if (from > 0.0) {
                stops.push_back(from);
            }
            if (last > 0.0) {
                stops.push_back(to);
            }
            // Nodes at equal steps of length over size.
            constexpr int kSteps = 256;
            std::vector<double> sum(kSteps + 1, 0.0);
            const double step = (to - from) / kSteps;
            for (int i = 0; i < kSteps; ++i) {
                sum[static_cast<std::size_t>(i) + 1] =
                    sum[static_cast<std::size_t>(i)] +
                    step / size_(where(from + (i + 0.5) * step));
            }
            const int parts =
                std::max(closed ? 5 : 1, static_cast<int>(std::ceil(sum.back() - 0.3)));
            for (int k = 1, i = 0; k < parts; ++k) {
                const double want = sum.back() * k / parts;
                while (sum[static_cast<std::size_t>(i) + 1] < want) {
                    ++i;
                }
                const double lo = sum[static_cast<std::size_t>(i)];
                const double hi = sum[static_cast<std::size_t>(i) + 1];
                stops.push_back(from + step * (i + (want - lo) / (hi - lo)));
            }
        }
        std::sort(stops.begin(), stops.end());
        std::uint32_t before = edge.v0;
        for (std::size_t k = 1; k < stops.size(); ++k) {
            std::uint32_t next = edge.v1;
            if (k + 1 < stops.size()) {
                Vec p = where(stops[k]);
                if (const auto exact = geom::project_point_on_edge(cad_, edge.id, p)) {
                    p = exact->point;
                }
                next = static_cast<std::uint32_t>(points_.size());
                points_.push_back({p, 0.0, BoundarySupportKind::kCadEdge, edge.id});
            }
            const double length = (points_[next].p - points_[before].p).norm();
            for (const auto i : {before, next}) {
                double& size = points_[i].size;
                size = points_[i].kind == BoundarySupportKind::kCadVertex
                           ? std::min(size, length)
                           : std::max(size, length);
            }
            segments_.push_back({before, next, edge.id});
            before = next;
        }
    }
    // A segment is certain to be an element side when no other node is inside its ball.
    void check_edges(std::string& open) {
        BoxTree tree;
        tree.build(points_.size(),
                   [&](std::size_t i) { return Eigen::AlignedBox3d(points_[i].p); });
        for (const auto& s : segments_) {
            const Vec mid = 0.5 * (points_[s.a].p + points_[s.b].p);
            const double r = 0.5 * (points_[s.a].p - points_[s.b].p).norm();
            bool hit = false;
            tree.walk(
                [&](const Eigen::AlignedBox3d& box) {
                    return !hit && box.exteriorDistance(mid) < 0.99 * r;
                },
                [&](std::uint32_t i) {
                    hit = hit ||
                          (i != s.a && i != s.b && (points_[i].p - mid).norm() < 0.99 * r);
                });
            if (hit) {
                size_.add(mid, kShrink * std::min(2.0 * r, size_(mid)));
                open = place("two edges close together", mid);
            }
        }
    }

    // ---- 3: nodes on every face, grown inward from its edges -----------------
    struct OnFace {
        Vec point, normal;
        double distance = 0.0;
    };
    // The point of a face nearest to `p`. A flat face needs no CAD call: nothing is
    // returned outside its outline, where no node belongs.
    [[nodiscard]] std::optional<OnFace> on_face(std::uint32_t f, const Vec& p) const {
        const Flat& flat = flats_[f];
        if (flat.normal.isZero()) {
            const auto q = geom::foot_on_face(cad_, f, p);
            if (!q || q->normal.isZero()) {
                return std::nullopt;
            }
            return OnFace{q->point, q->normal.normalized(), q->distance};
        }
        const double off = (p - flat.origin).dot(flat.normal);
        const Vec q = p - off * flat.normal;
        const Vec rel = q - flat.origin;
        if (!in_outline(flat, {rel.dot(flat.u), rel.dot(flat.v)})) {
            return std::nullopt;
        }
        return OnFace{q, flat.normal, std::abs(off)};
    }
    [[nodiscard]] static bool in_outline(const Flat& flat, const Eigen::Vector2d& uv) {
        bool in = false;
        for (const auto& [a, b] : flat.outline) {
            if ((a.y() > uv.y()) != (b.y() > uv.y()) &&
                uv.x() < a.x() + (uv.y() - a.y()) * (b.x() - a.x()) / (b.y() - a.y())) {
                in = !in;
            }
        }
        return in;
    }
    // The outline's sides run as the CAD edges do, so each is turned by the side the face is
    // on.
    [[nodiscard]] static double outline_area(const Flat& flat) {
        double area = 0.0;
        for (const auto& [a, b] : flat.outline) {
            const Eigen::Vector2d d = 1e-4 * (b - a), mid = 0.5 * (a + b);
            const Eigen::Vector2d left(-d.y(), d.x());
            const int side = static_cast<int>(in_outline(flat, mid + left)) -
                             static_cast<int>(in_outline(flat, mid - left));
            area += 0.5 * side * (a.x() * b.y() - b.x() * a.y());
        }
        return area;
    }
    void flatten(const geom::CadFace& face, const std::vector<std::uint32_t>& rim_segments) {
        Flat& flat = flats_[face.id];
        flat = {};
        if (face.kind != geom::CadSurfaceKind::kPlane || rim_segments.empty()) {
            return;
        }
        const Vec at = points_[segments_[rim_segments.front()].a].p;
        const auto q = geom::project_point_on_face(cad_, face.id, at);
        if (!q || q->normal.isZero()) {
            return;
        }
        flat.origin = q->point;
        flat.normal = q->normal.normalized();
        flat.u = flat.normal.unitOrthogonal();
        flat.v = flat.normal.cross(flat.u);
        for (const auto i : rim_segments) {
            const auto uv = [&](const Vec& p) {
                return Eigen::Vector2d((p - flat.origin).dot(flat.u),
                                       (p - flat.origin).dot(flat.v));
            };
            flat.outline.emplace_back(uv(points_[segments_[i].a].p),
                                      uv(points_[segments_[i].b].p));
        }
    }

    void lay_faces() {
        BoxTree seg_tree;
        double longest = 0.0;
        for (const auto& s : segments_) {
            longest = std::max(longest, (points_[s.a].p - points_[s.b].p).norm());
        }
        seg_tree.build(segments_.size(), [&](std::size_t i) {
            const Vec mid = 0.5 * (points_[segments_[i].a].p + points_[segments_[i].b].p);
            const double r = 0.5 * kEncroach *
                             (points_[segments_[i].a].p - points_[segments_[i].b].p).norm();
            return Eigen::AlignedBox3d(mid - Vec::Constant(r), mid + Vec::Constant(r));
        });
        std::vector<std::vector<std::uint32_t>> rim(topo_.faces.size());
        std::vector<std::vector<std::uint32_t>> rim_segments(topo_.faces.size());
        for (std::uint32_t i = 0; i < segments_.size(); ++i) {
            for (const auto f : edge_faces_[segments_[i].edge]) {
                rim_segments[f].push_back(i);
            }
        }
        for (std::uint32_t i = 0; i < points_.size(); ++i) {
            for (const auto f : faces_of(i)) {
                rim[f].push_back(i);
            }
        }
        for (const auto& face : topo_.faces) {
            fill_progress_poll(face.id, topo_.faces.size());
            lay_face(face, rim[face.id], rim_segments[face.id], seg_tree);
        }
        n_surface_ = points_.size();
    }
    void lay_face(const geom::CadFace& face, const std::vector<std::uint32_t>& rim,
                  const std::vector<std::uint32_t>& rim_segments, const BoxTree& seg_tree) {
        flatten(face, rim_segments);
        double cell = h_;
        for (const auto i : rim) {
            cell = std::min(cell, points_[i].size);
        }
        PointGrid grid(std::max(cell, 0.05 * h_));
        std::deque<std::pair<std::uint32_t, Vec>> front; // node and the way it was reached
        for (const auto i : rim) {
            grid.add(i, points_[i].p);
        }
        const auto place = [&](const Vec& guess, const Vec& way) {
            const auto q = on_face(face.id, guess);
            if (!q) {
                return;
            }
            const double s = size_(q->point);
            if (q->distance > 0.6 * s) {
                return;
            }
            bool free = true;
            grid.near(q->point, kPack * s, [&](std::uint32_t i) {
                free =
                    free && (points_[i].p - q->point).norm() >=
                                kPack * kTie * std::min(s, std::max(points_[i].size, 0.7 * s));
            });
            if (!free) {
                return;
            }
            seg_tree.walk(
                [&](const Eigen::AlignedBox3d& box) { return free && box.contains(q->point); },
                [&](std::uint32_t i) {
                    const Vec& a = points_[segments_[i].a].p;
                    const Vec& b = points_[segments_[i].b].p;
                    free = free && (q->point - 0.5 * (a + b)).norm() >=
                                       0.5 * kEncroach * kTie * (a - b).norm();
                });
            if (!free) {
                return;
            }
            const auto id = static_cast<std::uint32_t>(points_.size());
            points_.push_back({q->point, s, BoundarySupportKind::kCadFace, face.id});
            grid.add(id, q->point);
            front.emplace_back(id, way);
        };
        for (const auto i : rim_segments) {
            const Vec a = points_[segments_[i].a].p, b = points_[segments_[i].b].p;
            const Vec mid = 0.5 * (a + b);
            OnFace on{mid, flats_[face.id].normal, 0.0};
            if (on.normal.isZero()) {
                // The middle of a chord can lie just outside the outline.
                const auto q = geom::project_point_on_face(cad_, face.id, mid);
                if (!q || q->normal.isZero()) {
                    continue;
                }
                on = OnFace{q->point, q->normal.normalized(), q->distance};
            }
            const Vec side = on.normal.cross(b - a).normalized();
            const double reach =
                0.5 * std::numbers::sqrt3 * std::max(size_(mid), 0.75 * (b - a).norm());
            place(on.point + reach * side, side);
            place(on.point - reach * side, -side);
        }
        if (front.empty() && rim_segments.empty()) {
            // A closed face without edges, such as a sphere.
            for (const Vec& p : face.samples) {
                if (front.empty()) {
                    place(p, Vec::Zero());
                }
            }
        }
        std::size_t sample = 0;
        for (;;) {
            while (!front.empty()) {
                fill_progress_poll();
                const auto [id, way] = front.front();
                front.pop_front();
                const Vec p = points_[id].p;
                const auto on = on_face(face.id, p);
                if (!on) {
                    continue;
                }
                const Vec n = on->normal;
                Vec u = way - way.dot(n) * n;
                if (u.norm() < 1e-6 * std::max(way.norm(), 1.0)) {
                    u = n.unitOrthogonal();
                }
                u.normalize();
                const Vec v = n.cross(u);
                const double s = points_[id].size;
                for (int k = 0; k < 6; ++k) {
                    // The way in came along a triangle's height, so sides leave at 30 degrees.
                    const double angle = (k + 0.5) * std::numbers::pi / 3.0;
                    const Vec dir = std::cos(angle) * u + std::sin(angle) * v;
                    const Vec turned = std::cos(angle + std::numbers::pi / 6.0) * u +
                                       std::sin(angle + std::numbers::pi / 6.0) * v;
                    place(p + s * dir, turned);
                }
            }
            // Parts of the face the growth did not reach.
            while (front.empty() && sample < face.samples.size()) {
                place(face.samples[sample++], Vec::Zero());
            }
            if (front.empty()) {
                break;
            }
        }
    }

    // ---- 4: nodes in the volume, a body-centred lattice graded by an octree ---
    void lay_volume() {
        const double side = 1.1 * h_;
        double root = side;
        while (root < box_.sizes().maxCoeff() * 1.01) {
            root *= 2.0;
        }
        BoxTree near;
        near.build(n_surface_,
                   [&](std::size_t i) { return Eigen::AlignedBox3d(points_[i].p); });
        std::unordered_set<std::uint64_t> seen;
        const auto offer = [&](const Vec& p) {
            const double s = size_(p);
            if (!box_.contains(p)) {
                return;
            }
            // Clear of the surface, so that no volume node falls in the ball of a surface
            // facet.
            const double clear = 0.62 * kTie * s;
            bool free = true;
            near.walk(
                [&](const Eigen::AlignedBox3d& box) {
                    return free && box.exteriorDistance(p) < clear;
                },
                [&](std::uint32_t i) { free = free && (points_[i].p - p).norm() >= clear; });
            if (free && inside_.distance(p, 0.55 * s) >= 0.55 * kTie * s && inside_(p)) {
                points_.push_back({p, s, BoundarySupportKind::kUnknown, 0});
            }
        };
        const Vec origin = box_.center() - Vec::Constant(0.5 * root);
        struct Cell {
            Vec at;
            double side;
        };
        std::vector<Cell> stack{{origin, root}};
        const double unit = side / 1024.0;
        while (!stack.empty() && !too_many(points_.size())) {
            fill_progress_poll();
            const Cell c = stack.back();
            stack.pop_back();
            const Eigen::AlignedBox3d cb(c.at, c.at + Vec::Constant(c.side));
            if (!cb.intersects(box_)) {
                continue;
            }
            const Vec mid = cb.center();
            const double s = size_(mid);
            if (c.side > 1.5 * 1.1 *
                             std::max(s - kGrowth * 0.6 * c.side * (c.side > 4.0 * s), 0.0) &&
                c.side > 1.5 * 1.1 * size_.least()) {
                const double half = 0.5 * c.side;
                for (int k = 0; k < 8; ++k) {
                    stack.push_back({c.at + half * Vec(k & 1, k >> 1 & 1, k >> 2 & 1), half});
                }
                continue;
            }
            offer(mid);
            for (int k = 0; k < 8; ++k) {
                const Vec corner = c.at + c.side * Vec(k & 1, k >> 1 & 1, k >> 2 & 1);
                const Eigen::Array3d index = ((corner - origin) / unit).array().round();
                const auto part = [](double v) {
                    return static_cast<std::uint64_t>(v) & 0x1fffffU;
                };
                if (seen.insert(part(index[0]) << 42U | part(index[1]) << 21U | part(index[2]))
                        .second) {
                    offer(corner);
                }
            }
        }
    }

    // ---- Delaunay, then keep the tetrahedra inside the part -------------------
    void tetrahedralize() {
        geogram_ensure_initialized();
        fill_progress_phase("conforming_tetrahedra");
        const std::vector<std::uint32_t> order = insertion_order();
        std::vector<double> xyz(3 * points_.size());
        // Many nodes share one circle or one ball, and then rounding alone picks how they are
        // joined: a part turned by a hair got other tetrahedra. A shift of a ten-millionth of
        // the size, fixed for each node, picks instead.
        for (std::size_t i = 0; i < points_.size(); ++i) {
            for (std::size_t k = 0; k < 3; ++k) {
                const double shift =
                    1e-7 *
                    (scramble(3 * order[i] + static_cast<std::uint32_t>(k)) / 4294967295.0 -
                     0.5);
                xyz[3 * i + k] =
                    points_[order[i]].p[static_cast<Eigen::Index>(k)] / h_ + shift;
            }
        }
        GEO::Delaunay_var delaunay = GEO::Delaunay::create(3, "BDEL");
        // Its own ordering starts from a random device, and the same part must always give
        // the same mesh.
        delaunay->set_reorder(false);
        delaunay->set_vertices(static_cast<GEO::index_t>(points_.size()), xyz.data());
        all_.clear();
        double sum = 0.0;
        for (GEO::index_t c = 0; c < delaunay->nb_cells(); ++c) {
            Tet t{};
            for (GEO::index_t k = 0; k < 4; ++k) {
                t[k] = order[delaunay->cell_vertex(c, k)];
            }
            sum += signed_volume(points_[t[0]].p, points_[t[1]].p, points_[t[2]].p,
                                 points_[t[3]].p);
            all_.push_back(t);
        }
        // One orientation for all: a flat cell that rounding turned over must stay turned
        // over, so that it counts as bad and not as a cell of its own.
        if (sum < 0.0) {
            for (Tet& t : all_) {
                std::swap(t[2], t[3]);
            }
        }
        // The kernel walks from a random cell, so the order of its cells changes from call to
        // call. Start each cell at its lowest node, keeping its orientation, and sort.
        for (Tet& t : all_) {
            const auto low =
                static_cast<std::size_t>(std::min_element(t.begin(), t.end()) - t.begin());
            if (low != 0) {
                // Two exchanges leave the orientation as it was.
                std::swap(t[0], t[low]);
                std::swap(t[low == 1 ? 2 : 1], t[low == 3 ? 2 : 3]);
            }
            while (t[1] > t[2] || t[1] > t[3]) {
                t = {t[0], t[2], t[3], t[1]};
            }
        }
        std::sort(all_.begin(), all_.end());
        keep_inside();
        progress_.set_elements(tets_.size());
        progress_.set_cells(all_.size(), all_.size()); // every cell judged
        progress_.poll(true);
    }
    static std::uint32_t scramble(std::uint32_t i) {
        std::uint32_t mix = i * 2654435761U;
        mix ^= mix >> 15U;
        mix *= 2246822519U;
        mix ^= mix >> 13U;
        return mix;
    }
    // Rounds of doubling size, each along a space-filling curve: quick to insert.
    [[nodiscard]] std::vector<std::uint32_t> insertion_order() const {
        const double scale = 1023.0 / box_.sizes().maxCoeff();
        std::vector<std::pair<std::uint64_t, std::uint32_t>> keyed(points_.size());
        for (std::uint32_t i = 0; i < points_.size(); ++i) {
            const std::uint32_t mix = scramble(i);
            const auto round =
                static_cast<std::uint64_t>(31 - std::min(std::countl_zero(mix), 31));
            const Eigen::Array3d c = (points_[i].p - box_.min()).array() * scale;
            std::uint64_t curve = 0;
            for (unsigned bit = 0; bit < 10; ++bit) {
                for (Eigen::Index k = 0; k < 3; ++k) {
                    const auto v = static_cast<std::uint64_t>(std::clamp(c[k], 0.0, 1023.0));
                    curve |= (v >> bit & 1U) << (3U * bit + static_cast<unsigned>(k));
                }
            }
            keyed[i] = {round << 40U | curve, i};
        }
        std::sort(keyed.begin(), keyed.end());
        std::vector<std::uint32_t> order(points_.size());
        for (std::size_t i = 0; i < order.size(); ++i) {
            order[i] = keyed[i].second;
        }
        return order;
    }
    // The facets that lie on a face of the part are walls. They split the tetrahedra into
    // regions, and a region is inside or outside as a whole, so the skin is made of walls
    // however flat the cells beside it are. Only where a wall is missing do both sides run
    // together; there every cell is judged alone, and `check` finds the gap.
    void keep_inside() {
        struct Side {
            std::array<std::uint32_t, 3> nodes;
            std::uint32_t cell = 0;
        };
        std::vector<Side> sides;
        sides.reserve(4 * all_.size());
        for (std::uint32_t i = 0; i < all_.size(); ++i) {
            const Tet& t = all_[i];
            for (std::size_t k = 0; k < 4; ++k) {
                std::array<std::uint32_t, 3> f{t[(k + 1) % 4], t[(k + 2) % 4], t[(k + 3) % 4]};
                std::sort(f.begin(), f.end());
                sides.push_back({f, i});
            }
        }
        std::sort(sides.begin(), sides.end(), [](const Side& a, const Side& b) {
            return std::tie(a.nodes, a.cell) < std::tie(b.nodes, b.cell);
        });
        const auto outer = static_cast<std::uint32_t>(all_.size()); // beyond the hull
        std::vector<std::uint32_t> to(all_.size() + 1);
        std::iota(to.begin(), to.end(), 0U);
        const auto root = [&](std::uint32_t i) {
            while (to[i] != i) {
                to[i] = to[to[i]];
                i = to[i];
            }
            return i;
        };
        for (std::size_t i = 0; i < sides.size();) {
            const bool shared = i + 1 < sides.size() && sides[i + 1].nodes == sides[i].nodes;
            const std::uint32_t other = shared ? sides[i + 1].cell : outer;
            if (face_under(sides[i].nodes) == kNone) {
                to[root(sides[i].cell)] = root(other);
            }
            i += shared ? 2 : 1;
        }
        // Which side each cell is on, and whether its centre is far enough from the surface
        // to trust that.
        std::vector<char> in(all_.size(), 0), firm(all_.size(), 0);
        const auto n = static_cast<std::ptrdiff_t>(all_.size());
#pragma omp parallel for schedule(dynamic, 256)
        for (std::ptrdiff_t i = 0; i < n; ++i) {
            const Tet& t = all_[static_cast<std::size_t>(i)];
            const Vec &a = points_[t[0]].p, &b = points_[t[1]].p, &c = points_[t[2]].p,
                      &d = points_[t[3]].p;
            const Vec mid = 0.25 * (a + b + c + d);
            const double far =
                0.05 * std::max({(a - b).norm(), (a - c).norm(), (a - d).norm(),
                                 (b - c).norm(), (b - d).norm(), (c - d).norm()});
            if (inside_.distance(mid, far) >= far) {
                firm[static_cast<std::size_t>(i)] = 1;
                in[static_cast<std::size_t>(i)] = inside_(mid) ? 1 : 0;
            }
        }
        std::vector<char> firm_in(to.size(), 0), firm_out(to.size(), 0);
        firm_out[root(outer)] = 1;
        for (std::uint32_t i = 0; i < all_.size(); ++i) {
            if (firm[i] != 0) {
                (in[i] != 0 ? firm_in : firm_out)[root(i)] = 1;
            }
        }
        const auto thin = [&](std::uint32_t r) { return firm_in[r] == 0 && firm_out[r] == 0; };
        tets_.clear();
        std::unordered_set<std::uint64_t> drawn;
        const auto take = [&](const Tet& t) {
            tets_.push_back(t);
            for (std::size_t a = 0; a < 4; ++a) {
                for (std::size_t b = a + 1; b < 4; ++b) {
                    drawn.insert(pair_key(t[a], t[b]));
                }
            }
        };
        for (std::uint32_t i = 0; i < all_.size(); ++i) {
            const std::uint32_t r = root(i);
            const bool leak = firm_in[r] != 0 && firm_out[r] != 0;
            const Tet& t = all_[i];
            if (!leak) {
                if (firm_in[r] != 0) {
                    take(t);
                }
            } else if (common_face(t) != kNone) {
                if (!on_flat(t) && centred_inside(t)) {
                    take(t);
                }
            } else if (firm[i] != 0 ? in[i] != 0
                                    : inside_(0.25 * (points_[t[0]].p + points_[t[1]].p +
                                                      points_[t[2]].p + points_[t[3]].p))) {
                take(t);
            }
        }
        // A region with no cell clear of the surface is a flat pocket between two drawings of
        // the same face. The part does without it, unless an edge of the part runs through it.
        std::vector<char> needed(to.size(), 0);
        std::unordered_set<std::uint64_t> lost;
        for (const Segment& s : segments_) {
            if (!drawn.contains(pair_key(s.a, s.b))) {
                lost.insert(pair_key(s.a, s.b));
            }
        }
        if (!lost.empty()) {
            for (std::uint32_t i = 0; i < all_.size(); ++i) {
                for (std::size_t a = 0; a < 4 && thin(root(i)); ++a) {
                    for (std::size_t b = a + 1; b < 4; ++b) {
                        if (lost.contains(pair_key(all_[i][a], all_[i][b]))) {
                            needed[root(i)] = 1;
                        }
                    }
                }
            }
            for (std::uint32_t i = 0; i < all_.size(); ++i) {
                if (needed[root(i)] != 0) {
                    take(all_[i]);
                }
            }
        }
    }
    // Four nodes of one curved face: the cell is part of the solid when the ball through them
    // is centred in it. Its own centre cannot tell, because the long flat cells between the
    // chords and the bulge of the face have theirs next to the surface.
    [[nodiscard]] bool centred_inside(const Tet& t) const {
        const Vec a = points_[t[0]].p;
        const Vec u = points_[t[1]].p - a, v = points_[t[2]].p - a, w = points_[t[3]].p - a;
        const double det = 2.0 * u.dot(v.cross(w));
        if (det == 0.0) {
            return false;
        }
        const Vec centre = a + (u.squaredNorm() * v.cross(w) + v.squaredNorm() * w.cross(u) +
                                w.squaredNorm() * u.cross(v)) /
                                   det;
        return box_.contains(centre) && inside_(centre);
    }
    // Four nodes of one flat face enclose nothing.
    [[nodiscard]] bool on_flat(const Tet& t) {
        const std::uint32_t face = common_face(t);
        return face != kNone && topo_.faces[face].kind == geom::CadSurfaceKind::kPlane;
    }
    static std::uint64_t pair_key(std::uint32_t a, std::uint32_t b) {
        return static_cast<std::uint64_t>(std::min(a, b)) << 32U | std::max(a, b);
    }
    // The face a boundary facet lies on. Three nodes of one face are not enough: across a
    // narrow bore or slot they span the opening. So the middle of the facet and of its sides
    // must lie on that face too, within the bulge a curve has over one element side.
    [[nodiscard]] std::uint32_t face_under(const std::array<std::uint32_t, 3>& f) {
        std::vector<std::uint32_t> common = faces_of(f[0]);
        for (std::size_t i = 1; i < 3 && !common.empty(); ++i) {
            const auto& other = faces_of(f[i]);
            std::erase_if(common, [&](std::uint32_t c) {
                return !std::binary_search(other.begin(), other.end(), c);
            });
        }
        for (const auto face : common) {
            if (lies_on(face, f)) {
                return face;
            }
        }
        return kNone;
    }
    [[nodiscard]] bool lies_on(std::uint32_t face,
                               const std::array<std::uint32_t, 3>& f) const {
        const Vec &a = points_[f[0]].p, &b = points_[f[1]].p, &c = points_[f[2]].p;
        const Vec mid = (a + b + c) / 3.0;
        if (!flats_[face].normal.isZero()) {
            return on_face(face, mid).has_value();
        }
        const double longest = std::max({(a - b).norm(), (b - c).norm(), (c - a).norm()});
        const auto q = on_face(face, mid);
        if (!q || q->distance > kFacetBulge * longest ||
            std::abs(q->normal.dot((b - a).cross(c - a).normalized())) < 0.5) {
            return false;
        }
        // The middle of a side along a rim can lie just outside the outline.
        for (const auto& [u, v] : {std::pair(a, b), std::pair(b, c), std::pair(c, a)}) {
            const auto side = geom::foot_on_face(cad_, face, 0.5 * (u + v), false);
            if (!side || side->distance > kSideBulge * (u - v).norm()) {
                return false;
            }
        }
        return true;
    }
    static std::string place(const char* what, const Vec& p) {
        return std::format("{} near ({:.5g}, {:.5g}, {:.5g}) m", what, p.x(), p.y(), p.z());
    }
    // Lowers the size wherever an edge is missing or a boundary facet leaves its face.
    void check(std::string& open) {
        std::unordered_set<std::uint64_t> sides;
        collect_facets();
        for (const auto& f : facets_) {
            for (int k = 0; k < 3; ++k) {
                sides.insert(pair_key(f[static_cast<std::size_t>(k)],
                                      f[static_cast<std::size_t>((k + 1) % 3)]));
            }
        }
        const auto shrink = [&](const Vec& p, double length, const char* what) {
            size_.add(p, kShrink * std::min(length, size_(p)));
            open = place(what, p);
        };
        for (const auto& s : segments_) {
            if (!sides.contains(pair_key(s.a, s.b))) {
                shrink(0.5 * (points_[s.a].p + points_[s.b].p),
                       (points_[s.a].p - points_[s.b].p).norm(), "edge");
            }
        }
        for (const auto& f : facets_) {
            if (face_under(f) == kNone) {
                const Vec &a = points_[f[0]].p, &b = points_[f[1]].p, &c = points_[f[2]].p;
                shrink((a + b + c) / 3.0,
                       std::max({(a - b).norm(), (b - c).norm(), (c - a).norm()}), "face");
            }
        }
    }
    void collect_facets() {
        static constexpr int kFace[4][3] = {{1, 2, 3}, {0, 3, 2}, {0, 1, 3}, {0, 2, 1}};
        std::vector<std::pair<std::array<std::uint32_t, 3>, std::array<std::uint32_t, 3>>> all;
        all.reserve(4 * tets_.size());
        for (const Tet& t : tets_) {
            for (const auto& f : kFace) {
                const std::array<std::uint32_t, 3> tri{t[static_cast<std::size_t>(f[0])],
                                                       t[static_cast<std::size_t>(f[1])],
                                                       t[static_cast<std::size_t>(f[2])]};
                auto sorted = tri;
                std::sort(sorted.begin(), sorted.end());
                all.emplace_back(sorted, tri);
            }
        }
        std::sort(all.begin(), all.end());
        facets_.clear();
        for (std::size_t i = 0; i < all.size();) {
            if (i + 1 < all.size() && all[i + 1].first == all[i].first) {
                i += 2;
                continue;
            }
            facets_.push_back(all[i++].second);
        }
    }

    // ---- quality: move free nodes, then hill-climb the worst tetrahedra --------
    void improve() {
        const auto keep_points = [&] { return std::pair(points_, tets_); };
        for (int pass = 0; pass < 4; ++pass) {
            const auto saved = keep_points();
            const std::size_t places = size_.count();
            const double before = worst();
            smooth();
            tetrahedralize();
            std::string open;
            check(open);
            if (size_.count() != places || (pass > 1 && worst() < before)) {
                points_ = saved.first;
                tets_ = saved.second;
                break;
            }
        }
        const auto saved = keep_points();
        const std::size_t places = size_.count();
        held_sides_.clear();
        for (const auto& s : segments_) {
            held_sides_.insert(pair_key(s.a, s.b));
        }
        climb();
        // The climb moves nodes along curved faces: look at every facet once more.
        std::string open;
        check(open);
        if (size_.count() != places) {
            points_ = saved.first;
            tets_ = saved.second;
            collect_facets();
        }
    }
    // The mesh as a whole against the part: the area of every face and the volume. On a flat
    // face the facets fill the polygon of its edge nodes exactly. On a curved one the
    // difference is what the bulge of the facets explains.
    [[nodiscard]] std::string whole() {
        std::vector<double> area(topo_.faces.size(), 0.0);
        double bulge = 0.0;
        for (const auto& f : facets_) {
            const std::uint32_t face = face_under(f);
            if (face == kNone) {
                return "a facet left its face";
            }
            const Vec &a = points_[f[0]].p, &b = points_[f[1]].p, &c = points_[f[2]].p;
            const double facet = 0.5 * (b - a).cross(c - a).norm();
            area[face] += facet;
            if (flats_[face].normal.isZero()) {
                const auto q = on_face(face, (a + b + c) / 3.0);
                bulge += facet * (q ? q->distance
                                    : kFacetBulge * std::max({(a - b).norm(), (b - c).norm(),
                                                              (c - a).norm()}));
            }
        }
        for (const auto& face : topo_.faces) {
            const Flat& flat = flats_[face.id];
            double want = face.area, slack = 0.12 * face.area;
            if (!flat.normal.isZero()) {
                want = outline_area(flat);
                slack = 1e-6 * want;
            }
            if (std::abs(area[face.id] - want) > slack) {
                return std::format("face {} came out with {:.4g} of its area", face.id,
                                   area[face.id] / want);
            }
        }
        double volume = 0.0;
        for (const Tet& t : tets_) {
            volume += signed_volume(points_[t[0]].p, points_[t[1]].p, points_[t[2]].p,
                                    points_[t[3]].p);
        }
        const auto part = evaluate_geometry_completeness(cad_, volume);
        if (part.available &&
            std::abs(volume - part.brep_volume) > 1.5 * bulge + 1e-3 * part.brep_volume) {
            return std::format("the mesh has {:.4g} of the part's volume",
                               volume / part.brep_volume);
        }
        return {};
    }
    [[nodiscard]] double quality(const Tet& t) const {
        const Vec &a = points_[t[0]].p, &b = points_[t[1]].p, &c = points_[t[2]].p,
                  &d = points_[t[3]].p;
        return signed_volume(a, b, c, d) <= 0.0 ? 0.0
                                                : validity::tet_shape_quality(a, b, c, d);
    }
    // What a tetrahedron costs. One nearly flat cell outweighs any number of plain ones, and
    // yet a change that leaves the worst cell alone and helps its neighbours still counts,
    // which is often what frees the worst one.
    [[nodiscard]] double cost(const Tet& t) const {
        const double q = quality(t);
        return q <= 0.0 ? 1e12 : 1.0 / (q * q * q + 1e-9);
    }
    [[nodiscard]] double worst() const {
        double q = 1.0;
        for (const Tet& t : tets_) {
            q = std::min(q, quality(t));
        }
        return q;
    }
    // Nodes on two parallel walls can end up in one plane by rounding, as a tetrahedron that
    // no exchange removes. A smaller size there lays the place out anew.
    void refine_flat(ConformingFillOutput& out, std::string& open) {
        for (const Tet& t : tets_) {
            if (quality(t) > 0.0) {
                continue;
            }
            Vec mid = Vec::Zero();
            double longest = 0.0;
            for (std::size_t a = 0; a < 4; ++a) {
                mid += 0.25 * points_[t[a]].p;
                for (std::size_t b = a + 1; b < 4; ++b) {
                    longest = std::max(longest, (points_[t[a]].p - points_[t[b]].p).norm());
                }
            }
            open = place("a flat tetrahedron", mid);
            size_.add(mid, kShrink * std::min(longest, size_(mid)));
            ++out.refined_places;
        }
    }
    // Each volume node to the volume-weighted mean of its tetrahedra's circumcentres.
    void smooth() {
        std::vector<Vec> sum(points_.size(), Vec::Zero());
        std::vector<double> weight(points_.size(), 0.0);
        for (const Tet& t : tets_) {
            const Vec a = points_[t[0]].p;
            const Vec u = points_[t[1]].p - a, v = points_[t[2]].p - a,
                      w = points_[t[3]].p - a;
            const double det = 2.0 * u.dot(v.cross(w));
            const double volume = det / 12.0;
            const Vec mean = a + 0.25 * (u + v + w);
            Vec centre = mean;
            if (quality(t) > 0.05) {
                centre = a + (u.squaredNorm() * v.cross(w) + v.squaredNorm() * w.cross(u) +
                              w.squaredNorm() * u.cross(v)) /
                                 det;
                const double r = 0.7 * std::max({u.norm(), v.norm(), w.norm()});
                if ((centre - mean).norm() > r) {
                    centre = mean + (centre - mean).normalized() * r;
                }
            }
            for (const auto i : t) {
                sum[i] += volume * centre;
                weight[i] += volume;
            }
        }
        for (std::size_t i = n_surface_; i < points_.size(); ++i) {
            if (weight[i] <= 0.0) {
                continue;
            }
            const Vec to = sum[i] / weight[i];
            const double clear = 0.5 * points_[i].size;
            if (inside_.distance(to, clear) >= clear && inside_(to)) {
                points_[i].p = to;
            }
        }
    }
    // Alternates exchanging the poor tetrahedra around an edge or a face for better ones
    // with moving single nodes, until neither helps.
    void climb() {
        stuck_.assign(points_.size(), -1.0);
        for (int pass = 0; pass < 24; ++pass) {
            index_stars();
            const std::size_t changed = exchange() + move_nodes();
            tets_.erase(std::remove_if(tets_.begin(), tets_.end(),
                                       [](const Tet& t) { return t[0] == t[1]; }),
                        tets_.end());
            if (changed == 0) {
                break;
            }
        }
    }
    void index_stars() {
        star_.assign(points_.size(), {});
        for (std::uint32_t i = 0; i < tets_.size(); ++i) {
            for (const auto n : tets_[i]) {
                star_[n].push_back(i);
            }
        }
    }
    [[nodiscard]] std::vector<std::uint32_t> poor(double below) const {
        std::vector<std::uint32_t> out;
        for (std::uint32_t i = 0; i < tets_.size(); ++i) {
            if (quality(tets_[i]) < below) {
                out.push_back(i);
            }
        }
        return out;
    }
    void replace(const std::vector<std::uint32_t>& old, const std::vector<Tet>& fresh) {
        for (const auto i : old) {
            for (const auto n : tets_[i]) {
                std::erase(star_[n], i);
            }
        }
        for (std::size_t k = 0; k < std::max(old.size(), fresh.size()); ++k) {
            std::uint32_t slot = 0;
            if (k < old.size()) {
                slot = old[k];
            } else {
                slot = static_cast<std::uint32_t>(tets_.size());
                tets_.push_back({});
            }
            if (k >= fresh.size()) {
                tets_[slot] = {0, 0, 0, 0};
                continue;
            }
            tets_[slot] = fresh[k];
            for (const auto n : fresh[k]) {
                star_[n].push_back(slot);
            }
        }
    }
    std::size_t exchange() {
        std::size_t changed = 0;
        for (const auto i : poor(kPoor)) {
            fill_progress_poll();
            const Tet t = tets_[i];
            if (t[0] == t[1] || quality(t) >= kPoor) {
                continue;
            }
            bool done = shave(i);
            for (std::size_t a = 0; a < 4 && !done; ++a) {
                for (std::size_t b = a + 1; b < 4 && !done; ++b) {
                    done = remove_edge(t[a], t[b]);
                }
            }
            for (std::size_t k = 0; k < 4 && !done; ++k) {
                done = split_face(i, t[k]);
            }
            for (std::size_t a = 0; a < 4 && !done; ++a) {
                for (std::size_t b = 0; b < 4 && !done; ++b) {
                    done = a != b && merge(t[a], t[b]);
                }
            }
            changed += done ? 1U : 0U;
        }
        return changed;
    }
    // Replaces the ring of tetrahedra around an inner edge by the best set without it.
    bool remove_edge(std::uint32_t a, std::uint32_t b) {
        std::vector<std::uint32_t> ring_tets;
        std::vector<std::pair<std::uint32_t, std::uint32_t>> links;
        double before = 0.0;
        for (const auto i : star_[a]) {
            const Tet& t = tets_[i];
            const auto at_a = std::find(t.begin(), t.end(), a) - t.begin();
            const auto at_b = std::find(t.begin(), t.end(), b) - t.begin();
            if (at_b == 4) {
                continue;
            }
            // (a, b, c, d) is an even permutation of t for exactly one order of c and d.
            std::array<std::uint32_t, 2> rest{};
            std::array<std::ptrdiff_t, 2> at{};
            std::size_t n = 0;
            for (std::ptrdiff_t k = 0; k < 4; ++k) {
                if (k != at_a && k != at_b) {
                    at[n] = k;
                    rest[n++] = t[static_cast<std::size_t>(k)];
                }
            }
            const std::array<std::ptrdiff_t, 4> order{at_a, at_b, at[0], at[1]};
            int swaps = 0;
            for (std::size_t x = 0; x < 4; ++x) {
                for (std::size_t y = x + 1; y < 4; ++y) {
                    swaps += order[x] > order[y] ? 1 : 0;
                }
            }
            if (swaps % 2 != 0) {
                std::swap(rest[0], rest[1]);
            }
            links.emplace_back(rest[0], rest[1]);
            ring_tets.push_back(i);
            before += cost(t);
        }
        const std::size_t n = links.size();
        if (n < 3 || n > 8) {
            return false;
        }
        std::vector<std::uint32_t> ring{links[0].first};
        for (std::uint32_t at = links[0].second; at != ring[0];) {
            if (ring.size() == n) {
                return false;
            }
            ring.push_back(at);
            const auto next = std::find_if(links.begin(), links.end(),
                                           [&](const auto& l) { return l.first == at; });
            if (next == links.end()) {
                return false; // an edge on the surface
            }
            at = next->second;
        }
        if (ring.size() != n) {
            return false;
        }
        // Cheapest triangulation of the ring.
        const auto pair_cost = [&](std::size_t i, std::size_t j, std::size_t k) {
            return cost({ring[i], ring[j], ring[k], b}) + cost({ring[i], ring[k], ring[j], a});
        };
        std::array<std::array<double, 8>, 8> best{};
        std::array<std::array<std::size_t, 8>, 8> cut{};
        for (std::size_t span = 2; span < n; ++span) {
            for (std::size_t i = 0; i + span < n; ++i) {
                const std::size_t k = i + span;
                best[i][k] = kInf;
                for (std::size_t j = i + 1; j < k; ++j) {
                    const double q = best[i][j] + best[j][k] + pair_cost(i, j, k);
                    if (q < best[i][k]) {
                        best[i][k] = q;
                        cut[i][k] = j;
                    }
                }
            }
        }
        if (best[0][n - 1] >= 0.99 * before) {
            return false;
        }
        std::vector<Tet> fresh;
        std::vector<std::pair<std::size_t, std::size_t>> todo{{0, n - 1}};
        while (!todo.empty()) {
            const auto [i, k] = todo.back();
            todo.pop_back();
            if (k - i < 2) {
                continue;
            }
            const std::size_t j = cut[i][k];
            fresh.push_back({ring[i], ring[j], ring[k], b});
            fresh.push_back({ring[i], ring[k], ring[j], a});
            todo.emplace_back(i, j);
            todo.emplace_back(j, k);
        }
        replace(ring_tets, fresh);
        return true;
    }
    // Two tetrahedra on one face, `apex` opposite it in the first, become three around the
    // line between the opposite nodes.
    bool split_face(std::uint32_t i, std::uint32_t apex) {
        const Tet t = tets_[i];
        std::array<std::uint32_t, 3> f{};
        std::size_t n = 0;
        for (const auto v : t) {
            if (v != apex) {
                f[n++] = v;
            }
        }
        std::uint32_t other = kNone, far = kNone;
        for (const auto j : star_[f[0]]) {
            const Tet& s = tets_[j];
            if (j != i && std::find(s.begin(), s.end(), f[1]) != s.end() &&
                std::find(s.begin(), s.end(), f[2]) != s.end()) {
                other = j;
                for (const auto v : s) {
                    if (v != f[0] && v != f[1] && v != f[2]) {
                        far = v;
                    }
                }
            }
        }
        if (other == kNone) {
            return false;
        }
        const double before = cost(t) + cost(tets_[other]);
        std::vector<Tet> fresh;
        double after = 0.0;
        for (std::size_t k = 0; k < 3; ++k) {
            Tet s = t; // same orientation as t, with one face node replaced by the far node
            *std::find(s.begin(), s.end(), f[k]) = far;
            fresh.push_back(s);
            after += cost(s);
        }
        if (after >= 0.99 * before) {
            return false;
        }
        replace({i, other}, fresh);
        return true;
    }
    // Takes out a volume node by moving it onto a neighbour.
    bool merge(std::uint32_t from, std::uint32_t into) {
        if (points_[from].kind != BoundarySupportKind::kUnknown) {
            return false;
        }
        double before = 0.0, after = 0.0;
        std::vector<Tet> fresh;
        for (const auto i : star_[from]) {
            Tet t = tets_[i];
            before += cost(t);
            if (std::find(t.begin(), t.end(), into) == t.end()) {
                *std::find(t.begin(), t.end(), from) = into;
                if (quality(t) < 0.5 * kPoor) {
                    return false;
                }
                after += cost(t);
                fresh.push_back(t);
            }
        }
        if (after >= 0.99 * before) {
            return false;
        }
        replace(std::vector<std::uint32_t>(star_[from]), fresh);
        return true;
    }
    // Two tetrahedra meet at this facet.
    [[nodiscard]] bool shared(std::uint32_t a, std::uint32_t b, std::uint32_t c) const {
        std::size_t n = 0;
        for (const auto j : star_[a]) {
            const Tet& s = tets_[j];
            n += std::find(s.begin(), s.end(), b) != s.end() &&
                         std::find(s.begin(), s.end(), c) != s.end()
                     ? 1U
                     : 0U;
        }
        return n > 1;
    }
    // The outside facets around a node are still on a face of the part.
    [[nodiscard]] bool skin_holds(std::uint32_t n) {
        for (const auto j : star_[n]) {
            const Tet& t = tets_[j];
            for (std::size_t k = 0; k < 4; ++k) {
                const std::array<std::uint32_t, 3> f{t[(k + 1) % 4], t[(k + 2) % 4],
                                                     t[(k + 3) % 4]};
                if (t[k] != n && !shared(f[0], f[1], f[2]) && face_under(f) == kNone) {
                    return false;
                }
            }
        }
        return true;
    }
    // Takes off a flat tetrahedron that shows two facets. The two facets under it draw the
    // same quadrangle with the other diagonal; they must lie on the face as well.
    bool shave(std::uint32_t i) {
        const Tet t = tets_[i];
        if (quality(t) > 0.5 * kPoor || common_face(t) == kNone) {
            return false;
        }
        std::array<std::uint32_t, 4> bare{}, rest{}; // opposite an outside facet, or not
        std::size_t n = 0, m = 0;
        for (std::size_t k = 0; k < 4; ++k) {
            (shared(t[(k + 1) % 4], t[(k + 2) % 4], t[(k + 3) % 4]) ? rest[m++] : bare[n++]) =
                t[k];
        }
        if (n != 2 || held_sides_.contains(pair_key(rest[0], rest[1])) ||
            face_under({bare[0], bare[1], rest[0]}) == kNone ||
            face_under({bare[0], bare[1], rest[1]}) == kNone) {
            return false;
        }
        // The other diagonal must not be on the skin already.
        for (const auto j : star_[bare[0]]) {
            const Tet& s = tets_[j];
            if (std::find(s.begin(), s.end(), bare[1]) == s.end()) {
                continue;
            }
            for (const auto v : s) {
                if (v != bare[0] && v != bare[1] && !shared(bare[0], bare[1], v)) {
                    return false;
                }
            }
        }
        replace({i}, {});
        return true;
    }
    // Moves single nodes of poor tetrahedra to the best of a fixed set of trial places.
    // Vertex and edge nodes stay; face nodes stay on their face.
    std::size_t move_nodes() {
        const auto star_cost = [&](std::uint32_t n) {
            double sum = 0.0;
            for (const auto t : star_[n]) {
                sum += cost(tets_[t]);
            }
            return sum;
        };
        static const std::array<Vec, 14> ways = [] {
            std::array<Vec, 14> w;
            std::size_t n = 0;
            for (int k = 0; k < 8; ++k) {
                w[n++] = Vec(k & 1 ? 1 : -1, k & 2 ? 1 : -1, k & 4 ? 1 : -1).normalized();
            }
            for (int a = 0; a < 3; ++a) {
                w[n++] = Vec::Unit(a);
                w[n++] = -Vec::Unit(a);
            }
            return w;
        }();
        std::size_t moved = 0;
        for (const auto i : poor(kPoor)) {
            fill_progress_poll();
            const Tet t = tets_[i];
            if (t[0] == t[1]) {
                continue;
            }
            for (const auto n : t) {
                Point& point = points_[n];
                const bool sliding = point.kind == BoundarySupportKind::kCadFace;
                if (!sliding && point.kind != BoundarySupportKind::kUnknown) {
                    continue;
                }
                double best = star_cost(n);
                if (best == stuck_[n]) {
                    continue; // nothing around it changed since it was last tried
                }
                for (double step = 0.3 * point.size; step > 0.02 * point.size; step *= 0.5) {
                    const Vec from = point.p;
                    Vec to = from;
                    for (const Vec& way : ways) {
                        Vec p = from + step * way;
                        if (sliding) {
                            // The cells around it stay right way out, so it cannot cross the
                            // outline, and the outline need not be looked at.
                            const Flat& flat = flats_[point.id];
                            if (!flat.normal.isZero()) {
                                p -= (p - flat.origin).dot(flat.normal) * flat.normal;
                            } else if (const auto q =
                                           geom::foot_on_face(cad_, point.id, p, false)) {
                                p = q->point;
                            } else {
                                continue;
                            }
                        }
                        point.p = p;
                        const double q = star_cost(n);
                        if (q < 0.999 * best) {
                            best = q;
                            to = p;
                        }
                    }
                    point.p = to;
                    if (to != from && sliding && flats_[point.id].normal.isZero() &&
                        !skin_holds(n)) {
                        point.p = from;
                        break;
                    }
                    moved += to != from ? 1U : 0U;
                }
                stuck_[n] = star_cost(n);
            }
        }
        return moved;
    }

    void finish(ConformingFillOutput& out) {
        std::vector<std::uint32_t> to(points_.size(), kNone);
        out.tets = tets_;
        for (Tet& t : out.tets) {
            for (auto& n : t) {
                if (to[n] == kNone) {
                    to[n] = static_cast<std::uint32_t>(out.nodes.size());
                    out.nodes.push_back(points_[n].p);
                    const bool corner = points_[n].kind == BoundarySupportKind::kCadVertex;
                    out.owners.push_back(
                        {points_[n].kind, corner ? vertex_id_[points_[n].id] : points_[n].id});
                }
                n = to[n];
            }
        }
        out.q_min = worst();
        out.h_min = size_.least();
        if (out.tets.empty()) {
            out.refused = "no tetrahedron lies inside the part";
            return;
        }
        if (!(out.q_min > 0.0)) {
            out.refused = "a flat tetrahedron could not be repaired";
            return;
        }
        out.refused = whole();
        if (!out.refused.empty()) {
            return;
        }
        out.ok = true;
    }

    const geom::CadModel& cad_;
    geom::CadTopology topo_;
    std::vector<std::uint32_t> vertex_id_; // the CAD id of each vertex that is left
    InsideTest inside_;
    SizeField size_;
    double h_;
    std::size_t max_tets_;
    Eigen::AlignedBox3d box_;
    std::vector<std::vector<std::uint32_t>> edge_faces_, vertex_faces_, vertex_edges_;
    std::vector<Flat> flats_; // one per face; a zero normal means the face is not flat
    std::vector<std::uint32_t> single_{0}, no_faces_;
    std::vector<Point> points_;
    std::vector<Segment> segments_;
    std::unordered_set<std::uint64_t> held_sides_;
    std::size_t n_surface_ = 0;
    std::vector<Tet> all_;
    std::vector<Tet> tets_;
    std::vector<std::vector<std::uint32_t>> star_; // tetrahedra around every node
    std::vector<double> stuck_; // cost around every node when moving it last came to its end
    std::vector<std::array<std::uint32_t, 3>> facets_;
    FillProgressScope progress_;
};

} // namespace

ConformingFillOutput conforming_tet_fill(const geom::CadModel& cad,
                                         const geom::CadTopology& topo,
                                         const geom::TriSurface& surface, double h,
                                         const SizeFieldFn& size_field, std::size_t max_tets,
                                         const FillOptions& options) {
    return Filler(cad, topo, surface, h, size_field, max_tets, options).run();
}

#else

ConformingFillOutput conforming_tet_fill(const geom::CadModel&, const geom::CadTopology&,
                                         const geom::TriSurface&, double, const SizeFieldFn&,
                                         std::size_t, const FillOptions&) {
    ConformingFillOutput out;
    out.refused = "this build has no Delaunay kernel";
    return out;
}

#endif

} // namespace polymesh::mesh
