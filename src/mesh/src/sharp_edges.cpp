// SPDX-License-Identifier: BSD-3-Clause
#include "mesh/sharp_edges.hpp"

#include "topology_keys.hpp"

#include "mesh/cell_validity.hpp"
#include "mesh/fill_progress.hpp"
#include "mesh/parallel_progress.hpp"
#include "mesh/tet_fill.hpp"

#include <Eigen/Geometry>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <iterator>
#include <limits>
#include <numeric>
#include <optional>
#include <set>
#include <unordered_map>
#include <utility>
#include <vector>

namespace polymesh::mesh {
namespace {

using detail::sorted_tri_key;
using detail::TriKey;
using detail::TriKeyMixHash;

using Vec = Eigen::Vector3d;
using Tet = std::array<std::uint32_t, 4>;
using Edge = std::pair<std::uint32_t, std::uint32_t>;
constexpr double kInf = std::numeric_limits<double>::infinity();
constexpr std::uint32_t kNone = std::numeric_limits<std::uint32_t>::max();

constexpr double kGoal = 0.12; // cells below this shape quality get their nodes moved
// No change may leave a cell below this, unless it was there before. The scaled Jacobian of
// a cell is never below its shape quality, and hosts repair cells under 0.034 by merging
// nodes, which would undo an edge again.
constexpr double kAccept = 0.035;
constexpr double kPlenty = 0.20; // shape above this does not make a change better

enum class On : std::uint8_t { kInside, kCorner, kCurve, kFace };

struct Place {
    On on = On::kInside;
    std::uint32_t id = kNone;           // CAD vertex, edge or face
    std::vector<std::uint32_t> faces;   // sorted; the CAD faces it lies on
    std::vector<std::uint32_t> patches; // sorted; the same, joined over smooth edges
};

// A sharp CAD edge from corner to corner: one BRep edge, or several that run on smoothly.
struct Curve {
    std::vector<Vec> pts;               // samples
    std::vector<double> at;             // arc length at every sample
    std::vector<std::uint32_t> edge_of; // the CAD edge of every segment
    Eigen::AlignedBox3d box;
    std::vector<std::uint32_t> faces;
    double sag = 0.0; // how far the curve can lie off its samples
    std::uint32_t v0 = kNone, v1 = kNone; // corners at its ends
    bool closed = false;                  // a ring without a corner
    bool straight = false;
};

struct Plane {
    Vec at = Vec::Zero(), normal = Vec::Zero(); // no normal: not a plane
};

// One change of the mesh. It is made on every mirror image of its nodes at once.
struct Step {
    enum Kind : std::uint8_t { kMove, kSplitEdge, kSplitFace, kSwap };
    Kind kind = kMove;
    std::array<std::uint32_t, 4> n{kNone, kNone, kNone, kNone};
    Vec p = Vec::Zero();
    Place place{};
};
struct Way {
    double cost = 0.0; // against the shape quality
    Step step{};
};

bool meet(const std::vector<std::uint32_t>& a, const std::vector<std::uint32_t>& b) {
    return std::any_of(a.begin(), a.end(), [&](std::uint32_t p) {
        return std::binary_search(b.begin(), b.end(), p);
    });
}

void sort_unique(std::vector<std::uint32_t>& v) {
    std::sort(v.begin(), v.end());
    v.erase(std::unique(v.begin(), v.end()), v.end());
}

class Holder {
  public:
    Holder(const geom::CadModel& cad, const geom::CadTopology& topo, std::vector<Vec>& nodes,
           std::vector<Tet>& tets, double h, const MirrorFrame* mirror,
           std::size_t max_nodes, std::size_t max_tets)
        : cad_(cad), topo_(topo), x_(nodes), t_(tets), h_(h), mirror_(mirror),
          max_nodes_(max_nodes > 0 ? max_nodes : kNone),
          max_tets_(max_tets > 0 ? max_tets : kNone) {
        // Mirrored nodes come back within 1e-7 of the part's size, so allow a little more.
        Eigen::AlignedBox3d box;
        for (const Vec& p : x_) {
            box.extend(p);
        }
        eps_ = std::max(1e-6 * h_, box.isEmpty() ? 0.0 : 3e-7 * box.diagonal().norm());
    }

    SharpEdgeReport run() {
        read_topology();
        if (curves_.empty()) {
            return report_;
        }
        for (const Tet& n : t_) {
            if (volume(n) <= 0.0) { // a fold: not a mesh whose cells can be judged
                report_.skipped = true;
                return report_;
            }
        }
        read_mesh();
        read_images();
        land();
        for (int round = 0; round < 3; ++round) {
            fill_progress_phase("sharp_edges_corners");
            place_corners();
            fill_progress_phase("sharp_edges_cuts");
            replace_cuts();
            fill_progress_phase("sharp_edges_gaps");
            if (!close_gaps()) {
                break;
            }
        }
        fill_progress_phase("sharp_edges_quality");
        settle();
        measure();
        std::size_t kept = 0;
        for (std::size_t i = 0; i < t_.size(); ++i) {
            if (live_[i] != 0) {
                t_[kept++] = t_[i];
            }
        }
        t_.resize(kept);
        return report_;
    }

    /// The CAD entity of a node it holds on a corner or a sharp edge.
    [[nodiscard]] std::optional<BoundarySupport> owner(std::uint32_t n) const {
        if (n >= at_.size() || (at_[n].on != On::kCorner && at_[n].on != On::kCurve)) {
            return std::nullopt;
        }
        if (at_[n].on == On::kCorner) {
            return BoundarySupport{BoundarySupportKind::kCadVertex, at_[n].id};
        }
        const Curve& c = curves_[at_[n].id];
        return BoundarySupport{BoundarySupportKind::kCadEdge,
                               c.edge_of[on_samples(at_[n].id, x_[n]).segment]};
    }

  private:
    // ---- the part ------------------------------------------------------------------
    void read_topology() {
        std::vector<std::uint32_t> root(topo_.faces.size());
        std::iota(root.begin(), root.end(), 0U);
        const auto find = [&](std::uint32_t f) {
            while (root[f] != f) {
                f = root[f] = root[root[f]];
            }
            return f;
        };
        std::vector<std::vector<std::uint32_t>> faces_of(topo_.edges.size());
        for (std::uint32_t f = 0; f < topo_.faces.size(); ++f) {
            for (const auto e : topo_.faces[f].edge_ids) {
                if (e < faces_of.size()) {
                    faces_of[e].push_back(f);
                }
            }
        }
        std::vector<std::vector<std::uint32_t>> sides(topo_.edges.size());
        curves_of_.resize(topo_.faces.size());
        corner_faces_.resize(topo_.vertices.size());
        std::vector<char> sharp(topo_.edges.size(), 0);
        for (std::size_t e = 0; e < topo_.edges.size(); ++e) {
            const auto& edge = topo_.edges[e];
            if (edge.feature == geom::CadEdgeFeature::kSharp && edge.samples.size() > 1 &&
                edge.length > 0.0) {
                sharp[e] = 1;
                continue;
            }
            for (const auto f : faces_of[e]) {
                root[find(f)] = find(faces_of[e].front());
            }
        }
        patch_of_.resize(topo_.faces.size());
        planes_.resize(topo_.faces.size());
        for (std::uint32_t f = 0; f < topo_.faces.size(); ++f) {
            patch_of_[f] = find(f);
            if (topo_.faces[f].kind == geom::CadSurfaceKind::kPlane) {
                planes_[f] = plane_of(topo_.faces[f]);
            }
        }
        bodies_ = count_bodies(faces_of);

        // Where the sharp edges end, and which of these points are corners. A ring that the
        // BRep closes in a seam point has no corner there.
        struct End {
            std::uint32_t edge = 0;
            bool last = false;
            Vec out = Vec::Zero();
        };
        std::vector<std::vector<End>> ends(topo_.vertices.size());
        for (std::uint32_t e = 0; e < topo_.edges.size(); ++e) {
            if (sharp[e] == 0) {
                continue;
            }
            for (const auto f : faces_of[e]) {
                sides[e].push_back(patch_of_[f]);
            }
            sort_unique(sides[e]);
            const auto& s = topo_.edges[e].samples;
            if (topo_.edges[e].v0 < ends.size() && topo_.edges[e].v1 < ends.size()) {
                const Vec out0 = (s[1] - s[0]).normalized();
                const Vec out1 = (s[s.size() - 2] - s.back()).normalized();
                ends[topo_.edges[e].v0].push_back(End{e, false, out0});
                ends[topo_.edges[e].v1].push_back(End{e, true, out1});
            }
        }
        const auto runs_on = [&](std::uint32_t v) {
            return ends[v].size() == 2 &&
                   ends[v][0].out.dot(ends[v][1].out) < -std::cos(0.436) && // 25 degrees
                   sides[ends[v][0].edge] == sides[ends[v][1].edge];
        };
        // The edge that runs on from one end of e.
        const auto next = [&](std::uint32_t e, bool last) -> std::optional<End> {
            const auto v = last ? topo_.edges[e].v1 : topo_.edges[e].v0;
            if (v >= ends.size() || !runs_on(v)) {
                return std::nullopt;
            }
            const auto& pair = ends[v];
            return pair[0].edge == e && pair[0].last == last ? pair[1] : pair[0];
        };
        curves_at_.resize(topo_.vertices.size());
        std::vector<char> used(topo_.edges.size(), 0);
        for (std::uint32_t first = 0; first < topo_.edges.size(); ++first) {
            if (sharp[first] == 0 || used[first] != 0) {
                continue;
            }
            // Back to a corner or once around, then forward from there.
            std::uint32_t e = first;
            bool forward = true;
            for (std::size_t guard = 0; guard < topo_.edges.size(); ++guard) {
                const auto before = next(e, !forward);
                if (!before || before->edge == first) {
                    break;
                }
                e = before->edge;
                forward = before->last;
            }
            Curve c;
            const std::uint32_t start = e;
            c.v0 = forward ? topo_.edges[e].v0 : topo_.edges[e].v1;
            for (;;) {
                used[e] = 1;
                auto s = topo_.edges[e].samples;
                if (!forward) {
                    std::reverse(s.begin(), s.end());
                }
                if (c.pts.empty()) {
                    c.pts.push_back(s.front());
                    c.at.push_back(0.0);
                }
                for (std::size_t i = 1; i < s.size(); ++i) {
                    c.at.push_back(c.at.back() + (s[i] - c.pts.back()).norm());
                    c.pts.push_back(s[i]);
                    c.edge_of.push_back(e);
                }
                c.faces.insert(c.faces.end(), faces_of[e].begin(), faces_of[e].end());
                c.v1 = forward ? topo_.edges[e].v1 : topo_.edges[e].v0;
                const auto after = next(e, forward);
                if (!after) {
                    break;
                }
                if (after->edge == start) {
                    c.closed = true;
                    c.v0 = c.v1 = kNone;
                    break;
                }
                e = after->edge;
                forward = !after->last;
                if (used[e] != 0) {
                    break;
                }
            }
            for (const Vec& p : c.pts) {
                c.box.extend(p);
            }
            sort_unique(c.faces);
            // Twice the height of a sample over its neighbours is well above the arc between.
            for (std::size_t i = 1; i + 1 < c.pts.size(); ++i) {
                const Vec d = c.pts[i + 1] - c.pts[i - 1];
                const Vec up = c.pts[i] - c.pts[i - 1];
                if (d.squaredNorm() > 0.0) {
                    c.sag = std::max(
                        c.sag, 2.0 * (up - up.dot(d) / d.squaredNorm() * d).norm());
                }
            }
            c.straight = !c.closed && c.v0 != c.v1;
            const Vec along = (c.pts.back() - c.pts.front()).normalized();
            for (const Vec& p : c.pts) {
                const Vec d = p - c.pts.front();
                const Vec across = d - d.dot(along) * along;
                c.straight = c.straight && across.norm() < 1e-9 * c.at.back();
            }
            const auto id = static_cast<std::uint32_t>(curves_.size());
            for (const auto v : {c.v0, c.v1}) {
                if (v < curves_at_.size()) {
                    curves_at_[v].push_back(id);
                    sort_unique(curves_at_[v]);
                    auto& at_corner = corner_faces_[v];
                    at_corner.insert(at_corner.end(), c.faces.begin(), c.faces.end());
                    sort_unique(at_corner);
                }
            }
            for (const auto f : c.faces) {
                curves_of_[f].push_back(id);
            }
            curves_.push_back(std::move(c));
        }
        faces_of_ = std::move(faces_of);
    }
    [[nodiscard]] Plane plane_of(const geom::CadFace& face) const {
        Plane best;
        double most = 0.0;
        std::vector<Vec> p;
        for (const auto e : face.edge_ids) {
            if (e < topo_.edges.size()) {
                const auto& s = topo_.edges[e].samples;
                p.insert(p.end(), s.begin(), s.end());
            }
        }
        if (p.empty()) {
            return best;
        }
        const Vec origin = p.front();
        Vec reach = Vec::Zero();
        for (const Vec& q : p) {
            if ((q - origin).squaredNorm() > reach.squaredNorm()) {
                reach = q - origin;
            }
        }
        for (const Vec& q : p) {
            const Vec n = reach.cross(q - origin);
            if (n.norm() > most) {
                most = n.norm();
                best.at = origin;
                best.normal = n / most;
            }
        }
        return best;
    }
    // Groups of faces that share edges.
    [[nodiscard]] std::size_t
    count_bodies(const std::vector<std::vector<std::uint32_t>>& faces_of) const {
        std::vector<std::uint32_t> root(topo_.faces.size());
        std::iota(root.begin(), root.end(), 0U);
        const auto find = [&](std::uint32_t f) {
            while (root[f] != f) {
                f = root[f] = root[root[f]];
            }
            return f;
        };
        std::size_t bodies = root.size();
        for (const auto& faces : faces_of) {
            for (const auto f : faces) {
                const auto a = find(f), b = find(faces.front());
                if (a != b) {
                    root[a] = b;
                    --bodies;
                }
            }
        }
        return bodies;
    }

    // The point on a curve's samples next to `p`.
    struct Foot {
        double at = 0.0;
        double distance = kInf;
        std::size_t segment = 0;
    };
    [[nodiscard]] Foot on_samples(std::uint32_t e, const Vec& p) const {
        const Curve& c = curves_[e];
        Foot best;
        for (std::size_t i = 0; i + 1 < c.pts.size(); ++i) {
            const Vec d = c.pts[i + 1] - c.pts[i];
            const double l2 = d.squaredNorm();
            const double u = l2 > 0.0 ? std::clamp((p - c.pts[i]).dot(d) / l2, 0.0, 1.0) : 0.0;
            const double away = (c.pts[i] + u * d - p).norm();
            if (away < best.distance) {
                best = Foot{c.at[i] + u * std::sqrt(l2), away, i};
            }
        }
        return best;
    }
    [[nodiscard]] Vec sample_at(std::uint32_t e, double at) const {
        const auto& s = curves_[e].pts;
        const auto& a = curves_[e].at;
        const auto above = std::upper_bound(a.begin() + 1, a.end() - 1, at);
        const auto i = static_cast<std::size_t>(above - a.begin());
        const double span = a[i] - a[i - 1];
        const double u = span > 0.0 ? std::clamp((at - a[i - 1]) / span, 0.0, 1.0) : 0.0;
        return s[i - 1] + u * (s[i] - s[i - 1]);
    }
    [[nodiscard]] std::optional<Vec> exact_on(std::uint32_t e, const Vec& p) const {
        const Curve& c = curves_[e];
        if (c.straight) {
            const Vec d = c.pts.back() - c.pts.front();
            const double u = std::clamp((p - c.pts.front()).dot(d) / d.squaredNorm(), 0.0, 1.0);
            return Vec(c.pts.front() + u * d);
        }
        const std::size_t i = on_samples(e, p).segment, n = c.edge_of.size();
        std::optional<Vec> best;
        std::uint32_t last = kNone;
        for (const std::size_t k : {i, (i + n - 1) % n, (i + 1) % n}) {
            if (c.edge_of[k] == last) {
                continue;
            }
            last = c.edge_of[k];
            const auto q = geom::project_point_on_edge(cad_, last, p);
            if (q && (!best || (q->point - p).norm() < (*best - p).norm())) {
                best = q->point;
            }
        }
        return best;
    }
    [[nodiscard]] double length(std::uint32_t e) const { return curves_[e].at.back(); }

    // Bodies that touch share points without sharing edges: there, a point also lies on the
    // other body's faces.
    [[nodiscard]] Place on_faces(On on, std::uint32_t id, std::vector<std::uint32_t> faces,
                                 const Vec& p) const {
        for (std::uint32_t f = 0; bodies_ > 1 && f < topo_.faces.size(); ++f) {
            const Plane& plane = planes_[f];
            if (std::find(faces.begin(), faces.end(), f) != faces.end() ||
                (!plane.normal.isZero() && std::abs((p - plane.at).dot(plane.normal)) > eps_)) {
                continue;
            }
            const auto q = geom::project_point_on_face(cad_, f, p);
            if (q && (q->point - p).norm() <= eps_) {
                faces.push_back(f);
            }
        }
        sort_unique(faces);
        std::vector<std::uint32_t> patches;
        for (const auto f : faces) {
            patches.push_back(patch_of_[f]);
        }
        sort_unique(patches);
        return Place{on, id, std::move(faces), std::move(patches)};
    }
    [[nodiscard]] Place corner_place(std::uint32_t v) const {
        return on_faces(On::kCorner, v, corner_faces_[v], topo_.vertices[v].position);
    }
    [[nodiscard]] Place curve_place(std::uint32_t e, const Vec& p) const {
        return on_faces(On::kCurve, e, curves_[e].faces, p);
    }
    // Is p on curve e, within `reach`?
    [[nodiscard]] bool beside_curve(std::uint32_t e, const Vec& p, double reach) const {
        const Curve& c = curves_[e];
        if (c.box.exteriorDistance(p) > c.sag + reach ||
            on_samples(e, p).distance > c.sag + reach) {
            return false;
        }
        const auto q = exact_on(e, p);
        return q && (*q - p).norm() <= reach;
    }
    [[nodiscard]] Place place_of(const Vec& p) const {
        for (std::uint32_t v = 0; v < topo_.vertices.size(); ++v) {
            if (!curves_at_[v].empty() && (topo_.vertices[v].position - p).norm() <= eps_) {
                return corner_place(v);
            }
        }
        for (std::uint32_t e = 0; e < curves_.size(); ++e) {
            if (beside_curve(e, p, eps_)) {
                return curve_place(e, p);
            }
        }
        const auto r = geom::project_point_on_surface(cad_, p);
        if (r && r->face_id < patch_of_.size()) {
            return on_faces(On::kFace, r->face_id, {r->face_id}, p);
        }
        return Place{On::kFace, kNone, {}, {}};
    }
    [[nodiscard]] bool on_curve(std::uint32_t n, std::uint32_t e) const {
        const Place& p = at_[n];
        return p.on == On::kCurve
                   ? p.id == e
                   : p.on == On::kCorner && std::binary_search(curves_at_[p.id].begin(),
                                                               curves_at_[p.id].end(), e);
    }

    // ---- the mesh ------------------------------------------------------------------
    void read_mesh() {
        live_.assign(t_.size(), 1);
        alive_ = t_.size();
        star_.resize(x_.size());
        at_.resize(x_.size());
        std::unordered_map<TriKey, std::array<std::uint32_t, 3>, TriKeyMixHash> faces;
        faces.reserve(2 * t_.size());
        for (std::uint32_t i = 0; i < t_.size(); ++i) {
            const Tet& n = t_[i];
            for (int k = 0; k < 4; ++k) {
                star_[n[at(k)]].push_back(i);
                const std::array<std::uint32_t, 3> f{n[at(k + 1)], n[at(k + 2)], n[at(k + 3)]};
                const auto [it, fresh] = faces.try_emplace(sorted_tri_key(f[0], f[1], f[2]), f);
                if (!fresh) {
                    faces.erase(it);
                }
            }
        }
        std::vector<std::uint32_t> outer;
        for (const auto& [key, f] : faces) {
            outer.insert(outer.end(), f.begin(), f.end());
        }
        sort_unique(outer);
        std::vector<Place> found(outer.size());
        parallel_for_progress(outer.size(),
                              [&](std::size_t k) { found[k] = place_of(x_[outer[k]]); });
        for (std::size_t k = 0; k < outer.size(); ++k) {
            at_[outer[k]] = std::move(found[k]);
        }
        outer_ = std::move(outer);
        reach_.assign(x_.size(), 0.0);
        bucket_of_.resize(x_.size());
        for (const auto n : outer_) {
            set_reach(n);
            put(n);
        }
    }
    // Outer nodes by place, in cubes of the element size.
    using Cube = std::array<long long, 3>;
    struct CubeHash {
        std::size_t operator()(const Cube& c) const noexcept {
            return static_cast<std::size_t>(c[0]) * 73856093U ^
                   static_cast<std::size_t>(c[1]) * 19349663U ^
                   static_cast<std::size_t>(c[2]) * 83492791U;
        }
    };
    [[nodiscard]] Cube cube(const Vec& p) const {
        Cube c{};
        for (int a = 0; a < 3; ++a) {
            c[static_cast<std::size_t>(a)] = static_cast<long long>(std::floor(p[a] / h_));
        }
        return c;
    }
    void put(std::uint32_t n) {
        bucket_of_[n] = cube(x_[n]);
        buckets_[bucket_of_[n]].push_back(n);
    }
    void take(std::uint32_t n) {
        auto& bucket = buckets_[bucket_of_[n]];
        bucket.erase(std::remove(bucket.begin(), bucket.end(), n), bucket.end());
    }
    template <class Do> void each_outer_in(const Vec& low, const Vec& high, Do&& act) const {
        const Cube a = cube(low), b = cube(high);
        for (long long i = a[0]; i <= b[0]; ++i) {
            for (long long j = a[1]; j <= b[1]; ++j) {
                for (long long k = a[2]; k <= b[2]; ++k) {
                    const auto it = buckets_.find(Cube{i, j, k});
                    if (it != buckets_.end()) {
                        for (const auto n : it->second) {
                            act(n);
                        }
                    }
                }
            }
        }
    }
    // The longest outer mesh edge at n.
    void set_reach(std::uint32_t n) {
        reach_[n] = 0.0;
        for (const auto& f : skin_at(n)) {
            reach_[n] = std::max(
                {reach_[n], (x_[f[1]] - x_[n]).norm(), (x_[f[2]] - x_[n]).norm()});
        }
        longest_ = std::max(longest_, reach_[n]);
    }

    // ---- does the skin run through itself? ---------------------------------------------
    using Tri = std::array<std::uint32_t, 3>;
    [[nodiscard]] bool pierces(std::uint32_t from, std::uint32_t to, const Tri& f) const {
        const Vec &p = x_[from], &q = x_[to], &a = x_[f[0]], &b = x_[f[1]], &c = x_[f[2]];
        const double none = 1e-9 * h_ * h_ * h_; // touching is not passing through
        const Vec n = (b - a).cross(c - a);
        const double over = n.dot(p - a), under = n.dot(q - a);
        if (std::min(std::abs(over), std::abs(under)) <= none || (over > 0.0) == (under > 0.0)) {
            return false;
        }
        const Vec d = q - p;
        const double u = d.dot((a - p).cross(b - p)), v = d.dot((b - p).cross(c - p)),
                     w = d.dot((c - p).cross(a - p));
        return (u > none && v > none && w > none) || (u < -none && v < -none && w < -none);
    }
    [[nodiscard]] bool cross(const Tri& f, const Tri& g) const {
        const auto on = [](const Tri& t, std::uint32_t n) {
            return t[0] == n || t[1] == n || t[2] == n;
        };
        int shared = 0;
        for (const auto n : f) {
            shared += on(g, n) ? 1 : 0;
        }
        if (shared > 1) {
            return false; // side by side: their cells are sound, so they do not fold over
        }
        const auto one_way = [&](const Tri& e, const Tri& t) {
            for (std::size_t k = 0; k < 3; ++k) {
                const auto a = e[k], b = e[(k + 1) % 3];
                if (!on(t, a) && !on(t, b) && pierces(a, b, t)) {
                    return true;
                }
            }
            return false;
        };
        return one_way(f, g) || one_way(g, f);
    }
    // Pairs of outer faces that run through each other, with at least one at these nodes. The
    // quality of the cells at a node cannot show this: the other face is across a gap. Where
    // the skin did so from the start, nothing is changed.
    [[nodiscard]] std::size_t crossings(const std::vector<std::uint32_t>& at_nodes) const {
        const auto sorted = [](Tri f) {
            std::sort(f.begin(), f.end());
            return f;
        };
        std::set<Tri> own;
        Eigen::AlignedBox3d box;
        for (const auto n : at_nodes) {
            for (const auto& f : skin_at(n)) {
                own.insert(sorted(f));
                for (const auto m : f) {
                    box.extend(x_[m]);
                }
            }
        }
        if (own.empty()) {
            return 0;
        }
        std::set<Tri> others;
        const Vec margin = Vec::Constant(longest_);
        each_outer_in(box.min() - margin, box.max() + margin, [&](std::uint32_t n) {
            if (box.exteriorDistance(x_[n]) > reach_[n]) {
                return;
            }
            for (const auto& f : skin_at(n)) {
                const Tri k = sorted(f);
                if (own.count(k) == 0) {
                    others.insert(k);
                }
            }
        });
        const auto box_of = [&](const Tri& f) {
            Eigen::AlignedBox3d b(x_[f[0]]);
            b.extend(x_[f[1]]);
            b.extend(x_[f[2]]);
            return b;
        };
        std::size_t count = 0;
        for (auto f = own.begin(); f != own.end(); ++f) {
            const auto b = box_of(*f);
            for (auto g = std::next(f); g != own.end(); ++g) {
                count += b.intersects(box_of(*g)) && cross(*f, *g) ? 1U : 0U;
            }
            for (const auto& g : others) {
                count += b.intersects(box_of(g)) && cross(*f, g) ? 1U : 0U;
            }
        }
        return count;
    }
    // Did the changes since `mark` push the skin through itself? Takes them back if so.
    bool pushed_through(std::size_t mark) {
        std::vector<std::uint32_t> nodes;
        for (std::size_t i = mark; i < undo_.size(); ++i) {
            const Undo& u = undo_[i];
            if (u.what == Undo::kMoved || u.what == Undo::kAddedNode) {
                nodes.push_back(u.id);
            } else {
                nodes.insert(nodes.end(), t_[u.id].begin(), t_[u.id].end());
            }
        }
        sort_unique(nodes);
        const std::size_t after = crossings(nodes);
        if (after == 0) {
            return false;
        }
        rollback(mark);
        ++report_.blocked;
        return true;
    }
    // Mirror images of nodes, curves and corners. Left out unless the whole mesh is symmetric.
    void read_images() {
        if (mirror_ == nullptr || !mirror_->any()) {
            return;
        }
        const double near_enough = std::max(1e-5 * h_, 3.0 * eps_);
        const MirrorNodeOrbit orbit(*mirror_, x_, near_enough);
        const unsigned count = orbit.reflection_count() + 1U;
        std::vector<std::vector<std::uint32_t>> nodes(count), curves(count), corners(count);
        std::vector<char> in_use(x_.size(), 0);
        std::set<Tet> all;
        const auto sorted = [](Tet n) {
            std::sort(n.begin(), n.end());
            return n;
        };
        for (const Tet& n : t_) {
            all.insert(sorted(n));
            for (const auto m : n) {
                in_use[m] = 1;
            }
        }
        for (unsigned m = 1; m < count; ++m) {
            nodes[m].assign(x_.size(), kNone);
            for (std::uint32_t n = 0; n < x_.size(); ++n) {
                if (in_use[n] == 0) {
                    continue;
                }
                nodes[m][n] = orbit.reflected(n, m);
                if (nodes[m][n] == kNone) {
                    return;
                }
            }
            for (const Tet& n : t_) {
                const Tet other{nodes[m][n[0]], nodes[m][n[1]], nodes[m][n[2]], nodes[m][n[3]]};
                if (all.count(sorted(other)) == 0) {
                    return;
                }
            }
            corners[m].assign(topo_.vertices.size(), kNone);
            for (std::uint32_t v = 0; v < topo_.vertices.size(); ++v) {
                if (curves_at_[v].empty()) {
                    continue;
                }
                const Vec q = orbit.reflect(topo_.vertices[v].position, m);
                for (std::uint32_t w = 0; w < topo_.vertices.size(); ++w) {
                    if (!curves_at_[w].empty() &&
                        (topo_.vertices[w].position - q).norm() < near_enough) {
                        corners[m][v] = w;
                    }
                }
                if (corners[m][v] == kNone) {
                    return;
                }
            }
            for (std::uint32_t e = 0; e < curves_.size(); ++e) {
                std::uint32_t found = kNone;
                for (std::uint32_t f = 0; f < curves_.size() && found == kNone; ++f) {
                    bool same = std::abs(length(e) - length(f)) < 1e-2 * length(e);
                    for (const double u : {0.21, 0.5, 0.83}) {
                        if (!same) {
                            break;
                        }
                        const auto here = exact_on(e, sample_at(e, u * length(e)));
                        if (!here) {
                            same = false;
                            break;
                        }
                        const Vec q = orbit.reflect(*here, m);
                        const auto there = exact_on(f, q);
                        same = there && (*there - q).norm() < near_enough;
                    }
                    if (same) {
                        found = f;
                    }
                }
                if (found == kNone) {
                    return;
                }
                curves[m].push_back(found);
            }
        }
        for (int a = 0; a < 3; ++a) {
            if (mirror_->plane[static_cast<std::size_t>(a)]) {
                axes_.push_back(a);
            }
        }
        images_ = count;
        node_image_ = std::move(nodes);
        curve_image_ = std::move(curves);
        corner_image_ = std::move(corners);
    }
    [[nodiscard]] Vec reflect(Vec p, unsigned m) const {
        for (std::size_t i = 0; i < axes_.size(); ++i) {
            if ((m & (1U << i)) != 0U) {
                p[axes_[i]] = 2.0 * mirror_->center[axes_[i]] - p[axes_[i]];
            }
        }
        return p;
    }
    [[nodiscard]] std::uint32_t image(std::uint32_t n, unsigned m) const {
        return m == 0U || n == kNone ? n : node_image_[m][n];
    }
    // `p` held on every mirror plane that node n lies on.
    [[nodiscard]] Vec on_planes(std::uint32_t n, Vec p) const {
        for (std::size_t i = 0; i < axes_.size(); ++i) {
            if (image(n, 1U << i) == n) {
                p[axes_[i]] = mirror_->center[axes_[i]];
            }
        }
        return p;
    }

    static constexpr std::size_t at(int k) { return static_cast<std::size_t>(k & 3); }

    [[nodiscard]] double volume(const Tet& n) const {
        return validity::tet_signed_volume(x_[n[0]], x_[n[1]], x_[n[2]], x_[n[3]]);
    }
    [[nodiscard]] double quality(const Tet& n) const {
        return volume(n) > 0.0
                   ? validity::tet_shape_quality(x_[n[0]], x_[n[1]], x_[n[2]], x_[n[3]])
                   : -1.0;
    }
    [[nodiscard]] double star_quality(std::uint32_t n) const {
        double q = 1.0;
        for (const auto i : star_[n]) {
            if (live_[i] != 0) {
                q = std::min(q, quality(t_[i]));
            }
        }
        return q;
    }
    static bool has(const Tet& n, std::uint32_t a) {
        return n[0] == a || n[1] == a || n[2] == a || n[3] == a;
    }
    [[nodiscard]] std::vector<std::uint32_t> ring(std::uint32_t a, std::uint32_t b) const {
        std::vector<std::uint32_t> out;
        for (const auto i : star_[a]) {
            if (live_[i] != 0 && has(t_[i], b)) {
                out.push_back(i);
            }
        }
        return out;
    }
    // The nodes across the outer faces beside the mesh edge a-b; empty inside the part.
    [[nodiscard]] std::vector<std::uint32_t> beside(std::uint32_t a, std::uint32_t b) const {
        std::vector<std::uint32_t> all, once;
        for (const auto i : ring(a, b)) {
            for (const auto n : t_[i]) {
                if (n != a && n != b) {
                    all.push_back(n);
                }
            }
        }
        std::sort(all.begin(), all.end());
        for (std::size_t i = 0; i < all.size();) {
            const std::size_t j =
                static_cast<std::size_t>(std::upper_bound(all.begin(), all.end(), all[i]) -
                                         all.begin());
            if (j - i == 1) {
                once.push_back(all[i]);
            }
            i = j;
        }
        return once;
    }
    // Outer faces that have the corner n.
    [[nodiscard]] std::vector<std::array<std::uint32_t, 3>> skin_at(std::uint32_t n) const {
        std::vector<std::array<std::uint32_t, 3>> all, once;
        for (const auto i : star_[n]) {
            if (live_[i] == 0) {
                continue;
            }
            std::array<std::uint32_t, 3> o{};
            std::size_t k = 0;
            for (const auto m : t_[i]) {
                if (m != n) {
                    o[k++] = m;
                }
            }
            std::sort(o.begin(), o.end());
            all.push_back({n, o[0], o[1]});
            all.push_back({n, o[0], o[2]});
            all.push_back({n, o[1], o[2]});
        }
        std::sort(all.begin(), all.end());
        for (std::size_t i = 0; i < all.size(); ++i) {
            const bool twice = (i > 0 && all[i - 1] == all[i]) ||
                               (i + 1 < all.size() && all[i + 1] == all[i]);
            if (!twice) {
                once.push_back(all[i]);
            }
        }
        return once;
    }
    [[nodiscard]] double local_size(std::uint32_t n) const {
        double sum = 0.0;
        std::size_t count = 0;
        for (const auto i : star_[n]) {
            if (live_[i] == 0) {
                continue;
            }
            for (const auto m : t_[i]) {
                if (m != n) {
                    sum += (x_[m] - x_[n]).norm();
                    ++count;
                }
            }
        }
        return count > 0 ? sum / static_cast<double>(count) : h_;
    }

    // ---- changes that can be taken back ----------------------------------------------
    struct Undo {
        enum What : std::uint8_t { kMoved, kAddedNode, kAddedTet, kKilledTet } what;
        std::uint32_t id;
        Vec from;
        Place place;
    };
    void move(std::uint32_t n, const Vec& p) {
        undo_.push_back({Undo::kMoved, n, x_[n], at_[n]});
        x_[n] = p;
    }
    void move(std::uint32_t n, const Vec& p, Place place) {
        move(n, p);
        at_[n] = std::move(place);
    }
    std::uint32_t add_node(const Vec& p, Place place) {
        const auto n = static_cast<std::uint32_t>(x_.size());
        x_.push_back(p);
        at_.push_back(std::move(place));
        star_.emplace_back();
        for (unsigned m = 1; m < images_; ++m) {
            node_image_[m].push_back(kNone);
        }
        undo_.push_back({Undo::kAddedNode, n, {}, {}});
        return n;
    }
    void add_tet(const Tet& n) {
        const auto i = static_cast<std::uint32_t>(t_.size());
        t_.push_back(n);
        live_.push_back(1);
        ++alive_;
        for (const auto m : n) {
            star_[m].push_back(i);
        }
        undo_.push_back({Undo::kAddedTet, i, {}, {}});
    }
    void kill(std::uint32_t i) {
        live_[i] = 0;
        --alive_;
        undo_.push_back({Undo::kKilledTet, i, {}, {}});
    }
    void rollback(std::size_t mark) {
        while (undo_.size() > mark) {
            Undo& u = undo_.back();
            switch (u.what) {
            case Undo::kMoved:
                x_[u.id] = u.from;
                at_[u.id] = std::move(u.place);
                break;
            case Undo::kAddedNode:
                x_.pop_back();
                at_.pop_back();
                star_.pop_back();
                for (unsigned m = 1; m < images_; ++m) {
                    node_image_[m].pop_back();
                }
                break;
            case Undo::kAddedTet:
                for (const auto m : t_.back()) {
                    star_[m].pop_back();
                }
                t_.pop_back();
                live_.pop_back();
                --alive_;
                break;
            case Undo::kKilledTet:
                live_[u.id] = 1;
                ++alive_;
                break;
            }
            undo_.pop_back();
        }
    }
    void split_edge(std::uint32_t a, std::uint32_t b, std::uint32_t m) {
        for (const auto i : ring(a, b)) {
            Tet p = t_[i], q = t_[i];
            std::replace(p.begin(), p.end(), b, m);
            std::replace(q.begin(), q.end(), a, m);
            kill(i);
            add_tet(p);
            add_tet(q);
        }
    }
    // The cell behind an outer face becomes three, around a node in that face.
    bool split_face(const std::array<std::uint32_t, 3>& f, std::uint32_t m) {
        for (const auto i : ring(f[0], f[1])) {
            if (!has(t_[i], f[2])) {
                continue;
            }
            const Tet n = t_[i];
            kill(i);
            for (const auto corner : f) {
                Tet p = n;
                std::replace(p.begin(), p.end(), corner, m);
                add_tet(p);
            }
            return true;
        }
        return false;
    }

    // Does the outer mesh edge a-b follow a sharp curve that `keep` is not on?
    [[nodiscard]] bool follows_other(std::uint32_t a, std::uint32_t b, const Place& keep) const {
        const auto curves_at = [&](const Place& p) {
            return p.on == On::kCorner  ? curves_at_[p.id]
                   : p.on == On::kCurve ? std::vector<std::uint32_t>{p.id}
                                        : std::vector<std::uint32_t>{};
        };
        const auto kept = curves_at(keep);
        for (const auto e : curves_at(at_[a])) {
            if (on_curve(b, e) && !std::binary_search(kept.begin(), kept.end(), e) &&
                beside_curve(e, 0.5 * (x_[a] + x_[b]), 0.1 * (x_[a] - x_[b]).norm())) {
                return true;
            }
        }
        return false;
    }
    // The step on one side only: the nodes it touched, none when it cannot be made. The last
    // one is the new node of a split.
    std::vector<std::uint32_t> make_one(const Step& s) {
        const auto& n = s.n;
        if ((s.kind == Step::kSwap || s.kind == Step::kSplitEdge) &&
            follows_other(n[0], n[1], s.place)) {
            return {};
        }
        if (s.kind == Step::kSwap) {
            return swap_cell(n[0], n[1], n[2], n[3]);
        }
        if (s.kind != Step::kMove && (alive_ + 40 > max_tets_ || x_.size() >= max_nodes_)) {
            return {}; // the caller's limit
        }
        if (s.kind == Step::kMove) {
            move(n[0], s.p, s.place);
            return {n[0]};
        }
        if (s.kind == Step::kSplitEdge) {
            if (ring(n[0], n[1]).empty()) {
                return {};
            }
            const auto m = add_node(s.p, s.place);
            split_edge(n[0], n[1], m);
            return {n[0], n[1], m};
        }
        const auto m = add_node(s.p, s.place);
        if (!split_face({n[0], n[1], n[2]}, m)) {
            return {};
        }
        return {n[0], n[1], n[2], m};
    }
    // The nodes of a step without their order.
    static std::array<std::uint32_t, 4> key(const Step& s) {
        auto k = s.n;
        if (s.kind == Step::kSwap) {
            std::sort(k.begin(), k.begin() + 2);
            std::sort(k.begin() + 2, k.end());
        } else {
            std::sort(k.begin(), k.end());
        }
        return k;
    }
    // The step on mirror image m.
    [[nodiscard]] Step mirrored(const Step& from, unsigned m) const {
        Step to = from;
        if (m == 0U) {
            return to;
        }
        for (auto& n : to.n) {
            n = image(n, m);
        }
        to.p = reflect(from.p, m);
        if (from.kind == Step::kSwap) {
            return to;
        }
        if (from.place.on == On::kCurve) {
            to.place = curve_place(curve_image_[m][from.place.id], to.p);
        } else if (from.place.on == On::kCorner) {
            to.place = corner_place(corner_image_[m][from.place.id]);
        } else {
            to.place = at_[to.n[0]]; // a move on its own face
        }
        return to;
    }
    // Moves the point of a step onto the mirror planes it is its own image about.
    [[nodiscard]] bool centre(Step& s) const {
        std::vector<unsigned> self;
        for (unsigned m = 1; m < images_; ++m) {
            if (key(mirrored(s, m)) == key(s)) {
                self.push_back(m);
            }
        }
        if (self.empty() || s.kind == Step::kSwap) {
            return true;
        }
        for (const auto m : self) {
            if ((s.place.on == On::kCurve && curve_image_[m][s.place.id] != s.place.id) ||
                (s.place.on == On::kCorner && corner_image_[m][s.place.id] != s.place.id)) {
                return false;
            }
        }
        const auto middle = [&](const Vec& p) -> Vec {
            Vec sum = p;
            for (const auto m : self) {
                sum += reflect(p, m);
            }
            return sum / static_cast<double>(self.size() + 1);
        };
        Vec p = middle(s.p);
        if (s.place.on == On::kCurve) { // where the curve crosses the planes
            for (int i = 0; i < 20; ++i) {
                const auto q = exact_on(s.place.id, p);
                if (!q) {
                    return false;
                }
                if ((*q - p).norm() < eps_) {
                    break;
                }
                p = middle(*q);
            }
            const auto q = exact_on(s.place.id, p);
            if (!q || (*q - p).norm() > eps_) {
                return false;
            }
        }
        if ((p - s.p).norm() > (s.place.on == On::kCorner ? 3.0 * eps_ : h_)) {
            return false;
        }
        s.p = p;
        return true;
    }
    // The step on every mirror image. Touched nodes, none when it cannot be made.
    std::vector<std::uint32_t> make(Step s) {
        if (images_ == 1U) {
            return make_one(s);
        }
        if (!centre(s)) {
            return {};
        }
        std::vector<Step> steps;
        std::vector<std::size_t> which(images_, 0);
        for (unsigned m = 0; m < images_; ++m) {
            const Step to = mirrored(s, m);
            std::size_t k = 0;
            while (k < steps.size() && key(steps[k]) != key(to)) {
                ++k;
            }
            which[m] = k;
            if (k == steps.size()) {
                steps.push_back(to);
            }
        }
        const bool splits = s.kind == Step::kSplitEdge || s.kind == Step::kSplitFace;
        if (splits && !independent(steps)) {
            return {};
        }
        std::vector<std::uint32_t> touched, fresh;
        for (const Step& one : steps) {
            const auto got = make_one(one);
            if (got.empty()) {
                return {};
            }
            touched.insert(touched.end(), got.begin(), got.end());
            fresh.push_back(got.back());
        }
        for (unsigned a = 0; splits && a < images_; ++a) {
            for (unsigned m = 1; m < images_; ++m) {
                node_image_[m][fresh[which[a]]] = fresh[which[a ^ m]];
            }
        }
        sort_unique(touched);
        return touched;
    }
    // Two splits in one cell that share a node give a different mesh in the other order, so
    // they cannot be symmetric.
    [[nodiscard]] bool independent(const std::vector<Step>& steps) const {
        const std::size_t size = steps.front().kind == Step::kSplitEdge ? 2 : 3;
        const auto inside = [&](const Tet& cell, const Step& s) {
            for (std::size_t k = 0; k < size; ++k) {
                if (!has(cell, s.n[k])) {
                    return false;
                }
            }
            return true;
        };
        for (std::size_t i = 0; i < steps.size(); ++i) {
            for (const auto c : ring(steps[i].n[0], steps[i].n[1])) {
                if (!inside(t_[c], steps[i])) {
                    continue;
                }
                for (std::size_t j = i + 1; j < steps.size(); ++j) {
                    bool share = false;
                    for (std::size_t k = 0; k < size; ++k) {
                        const auto n = steps[i].n[k];
                        share = share || n == steps[j].n[0] || n == steps[j].n[1] ||
                                n == steps[j].n[2];
                    }
                    if (share && inside(t_[c], steps[j])) {
                        return false;
                    }
                }
            }
        }
        return true;
    }

    // ---- moving nodes for shape --------------------------------------------------------
    // Where node n goes when pushed to p: it keeps to its own curve or face.
    [[nodiscard]] std::optional<Vec> held(std::uint32_t n, const Vec& p) const {
        const Place& place = at_[n];
        if (place.on == On::kInside) {
            return p;
        }
        if (place.on == On::kCurve) {
            return exact_on(place.id, p);
        }
        if (place.on == On::kFace && place.id != kNone) {
            if (const Plane& plane = planes_[place.id]; !plane.normal.isZero()) {
                const Vec q = p - (p - x_[n]).dot(plane.normal) * plane.normal;
                return at_border(place.id, q) ? std::nullopt : std::optional<Vec>(q);
            }
            const auto r = geom::project_point_on_face(cad_, place.id, p);
            if (r && !at_border(place.id, r->point)) {
                return r->point;
            }
        }
        return std::nullopt;
    }
    // A node of a face that reaches one of its sharp edges would be on it without knowing.
    [[nodiscard]] bool at_border(std::uint32_t face, const Vec& p) const {
        return std::any_of(curves_of_[face].begin(), curves_of_[face].end(),
                           [&](std::uint32_t e) { return beside_curve(e, p, 1e-2 * h_); });
    }
    bool improve(std::uint32_t n) {
        const Place& place = at_[n];
        if (place.on == On::kCorner) {
            return false;
        }
        double best = star_quality(n);
        if (best >= kGoal) {
            return false;
        }
        const Vec from = x_[n];
        Vec keep = from;
        std::vector<unsigned> others; // the images that are another node
        for (unsigned m = 1; m < images_; ++m) {
            if (image(n, m) != n) {
                others.push_back(m);
            }
        }
        const auto set = [&](const Vec& p) {
            x_[n] = p;
            for (const auto m : others) {
                x_[image(n, m)] = reflect(p, m);
            }
        };
        std::vector<Vec> ways;
        Vec middle = Vec::Zero();
        double size = 0.0;
        std::size_t count = 0;
        for (const auto i : star_[n]) {
            if (live_[i] == 0) {
                continue;
            }
            Tet m = t_[i];
            const auto k = static_cast<int>(std::find(m.begin(), m.end(), n) - m.begin());
            const Vec &a = x_[m[at(k + 1)]], &b = x_[m[at(k + 2)]], &c = x_[m[at(k + 3)]];
            middle += a + b + c;
            size += (a - from).norm() + (b - from).norm() + (c - from).norm();
            count += 3;
            if (quality(m) < kGoal) { // away from the face across
                Vec w = (b - a).cross(c - a);
                const double l = w.norm();
                if (l > 0.0) {
                    w /= l;
                    ways.push_back(w);
                    ways.push_back(-w);
                }
            }
        }
        if (count == 0) {
            return false;
        }
        middle /= static_cast<double>(count);
        size /= static_cast<double>(count);
        if ((middle - from).norm() > 1e-9 * size) {
            ways.push_back((middle - from).normalized());
        }
        for (int a = 0; a < 3; ++a) {
            ways.push_back(Vec::Unit(a));
            ways.push_back(-Vec::Unit(a));
        }
        bool moved = false;
        for (const double step : {0.3, 0.12, 0.05}) {
            for (int round = 0; round < 3; ++round) {
                const Vec base = keep;
                bool better = false;
                for (const Vec& w : ways) {
                    Vec p = on_planes(n, base + step * size * w);
                    if (place.on != On::kInside) {
                        const auto q = held(n, p);
                        if (!q || (*q - base).norm() < 1e-3 * step * size ||
                            (*q - base).norm() > 1.5 * step * size) {
                            continue;
                        }
                        p = on_planes(n, *q);
                    }
                    set(p);
                    const double q = star_quality(n);
                    if (q > best + 1e-6) {
                        best = q;
                        keep = p;
                        better = moved = true;
                    }
                }
                if (!better || best >= kPlenty) {
                    break;
                }
            }
        }
        set(from);
        if (moved && place.on == On::kFace && !planes_[place.id].normal.isZero()) {
            // Still inside the outline of the face?
            const auto r = geom::project_point_on_face(cad_, place.id, keep);
            moved = r && (r->point - keep).norm() <= 1e-3 * h_;
        }
        if (moved) {
            move(n, keep);
            std::set<std::uint32_t> done{n};
            for (const auto m : others) {
                if (done.insert(image(n, m)).second) {
                    move(image(n, m), reflect(keep, m));
                }
            }
        }
        return moved;
    }
    // Moves the nodes of poor cells around `seeds`; returns the worst cell left there.
    double relax(const std::vector<std::uint32_t>& seeds, int sweeps = 4) {
        std::vector<std::uint32_t> cells;
        for (const auto n : seeds) {
            for (const auto i : star_[n]) {
                if (live_[i] != 0) {
                    cells.push_back(i);
                }
            }
        }
        sort_unique(cells);
        for (int sweep = 0; sweep < sweeps; ++sweep) {
            std::vector<std::uint32_t> poor;
            for (const auto i : cells) {
                if (quality(t_[i]) < kGoal) {
                    poor.insert(poor.end(), t_[i].begin(), t_[i].end());
                }
            }
            sort_unique(poor);
            bool moved = false;
            std::set<std::uint32_t> done;
            for (const auto n : poor) {
                if (done.count(n) != 0) {
                    continue;
                }
                moved = improve(n) || moved;
                for (unsigned m = 1; m < images_; ++m) {
                    done.insert(image(n, m));
                }
            }
            if (!moved) {
                break;
            }
        }
        double worst = 1.0;
        for (const auto i : cells) {
            worst = std::min(worst, quality(t_[i]));
        }
        return worst;
    }

    // Tries every way, keeps the one with the best worst cell; -1 when none is sound.
    int best_way(const std::vector<Way>& ways) {
        std::vector<std::pair<double, int>> sound;
        const std::size_t mark = undo_.size();
        for (std::size_t k = 0; k < ways.size(); ++k) {
            double before = 1.0;
            for (const auto n : ways[k].step.n) {
                if (n != kNone) {
                    before = std::min(before, star_quality(n));
                }
            }
            const auto seeds = make(ways[k].step);
            const double q = seeds.empty() ? -1.0 : relax(seeds);
            rollback(mark);
            if (q > 0.0 && q >= std::min(kAccept, before)) {
                sound.emplace_back(ways[k].cost - std::min(q, kPlenty), static_cast<int>(k));
            }
        }
        std::sort(sound.begin(), sound.end());
        for (const auto& [value, k] : sound) {
            const std::size_t old = x_.size();
            touched_ = make(ways[static_cast<std::size_t>(k)].step);
            relax(touched_);
            if (pushed_through(mark)) {
                continue;
            }
            for (std::size_t n = old; n < x_.size(); ++n) {
                outer_.push_back(static_cast<std::uint32_t>(n));
            }
            commit();
            return k;
        }
        return -1;
    }
    void commit() {
        const std::size_t known = reach_.size();
        changed_.resize(x_.size(), 0);
        reach_.resize(x_.size(), 0.0);
        bucket_of_.resize(x_.size());
        std::vector<std::uint32_t> skin;
        for (const Undo& u : undo_) {
            if (u.what == Undo::kMoved || u.what == Undo::kAddedNode) {
                changed_[u.id] = 1;
                skin.push_back(u.id);
            } else {
                for (const auto n : t_[u.id]) {
                    changed_[n] = 1;
                    skin.push_back(n);
                }
            }
        }
        sort_unique(skin);
        std::vector<std::uint32_t> beside_them;
        for (const auto n : skin) {
            if (at_[n].on == On::kInside) {
                continue;
            }
            if (n < known) {
                take(n);
            }
            put(n);
            for (const auto& f : skin_at(n)) {
                beside_them.insert(beside_them.end(), f.begin(), f.end());
            }
        }
        sort_unique(beside_them);
        for (const auto n : beside_them) {
            set_reach(n);
        }
        undo_.clear();
    }
    static Way move_way(double cost, std::uint32_t n, const Vec& p, const Place& place) {
        return Way{cost, Step{Step::kMove, {n, kNone, kNone, kNone}, p, place}};
    }

    // Nodes the fill left beside the surface.
    void land() {
        const std::vector<std::uint32_t> all = outer_;
        for (const auto n : all) {
            fill_progress_poll();
            if (at_[n].on != On::kFace || at_[n].id == kNone) {
                continue;
            }
            const auto r = geom::project_point_on_surface(cad_, x_[n]);
            if (r && (r->point - x_[n]).norm() > 1e-3 * h_) {
                std::vector<Way> ways;
                ways.push_back(move_way(0.0, n, r->point, place_of(r->point)));
                best_way(ways);
            }
        }
    }

    // ---- corners -----------------------------------------------------------------------
    // The outer faces nearest to p, looked up around the outer nodes nearest to p.
    struct Spot {
        std::array<std::uint32_t, 3> face{};
        std::array<double, 3> w{};
        double distance = kInf;
    };
    [[nodiscard]] Spot nearest_skin(const Vec& p, const std::vector<std::uint32_t>& from,
                                    const std::vector<std::uint32_t>& faces) const {
        Spot best;
        for (const auto n : from) {
            for (const auto& f : skin_at(n)) {
                if (!meet(at_[f[0]].faces, faces) && !meet(at_[f[1]].faces, faces) &&
                    !meet(at_[f[2]].faces, faces)) {
                    continue; // the other side of a thin wall
                }
                const auto w = nearest_weights(p, x_[f[0]], x_[f[1]], x_[f[2]]);
                const double d =
                    (w[0] * x_[f[0]] + w[1] * x_[f[1]] + w[2] * x_[f[2]] - p).norm();
                if (d < best.distance - 1e-12) {
                    best = {f, w, d};
                }
            }
        }
        return best;
    }
    static std::array<double, 3> nearest_weights(const Vec& p, const Vec& a, const Vec& b,
                                                 const Vec& c) {
        const Vec ab = b - a, ac = c - a, n = ab.cross(ac);
        const double n2 = n.squaredNorm();
        if (n2 > 0.0) {
            const double v = (p - a).cross(ac).dot(n) / n2, w = ab.cross(p - a).dot(n) / n2;
            if (v >= 0.0 && w >= 0.0 && v + w <= 1.0) {
                return {1.0 - v - w, v, w};
            }
        }
        std::array<double, 3> best{1.0, 0.0, 0.0};
        double least = kInf;
        const std::array<const Vec*, 3> q{&a, &b, &c};
        for (std::size_t i = 0; i < 3; ++i) {
            const std::size_t j = (i + 1) % 3;
            const Vec d = *q[j] - *q[i];
            const double l2 = d.squaredNorm();
            const double u = l2 > 0.0 ? std::clamp((p - *q[i]).dot(d) / l2, 0.0, 1.0) : 0.0;
            const double far = (*q[i] + u * d - p).squaredNorm();
            if (far < least) {
                least = far;
                best = {0.0, 0.0, 0.0};
                best[i] = 1.0 - u;
                best[j] = u;
            }
        }
        return best;
    }
    // Ways to get a node at p by opening the outer face there.
    static void add_insertions(std::vector<Way>& ways, const Spot& spot, const Vec& p,
                               const Place& place) {
        if (spot.distance == kInf) {
            return;
        }
        const auto& f = spot.face;
        for (std::size_t k = 0; k < 3; ++k) {
            if (spot.w[k] < 0.34) {
                ways.push_back(
                    Way{0.02, Step{Step::kSplitEdge,
                                   {f[(k + 1) % 3], f[(k + 2) % 3], kNone, kNone},
                                   p,
                                   place}});
            }
        }
        if (*std::min_element(spot.w.begin(), spot.w.end()) > 0.05) {
            ways.push_back(
                Way{0.02, Step{Step::kSplitFace, {f[0], f[1], f[2], kNone}, p, place}});
        }
    }
    [[nodiscard]] std::vector<std::uint32_t> nearest_outer(const Vec& p, std::size_t count) const {
        std::vector<std::pair<double, std::uint32_t>> all;
        for (const double reach : {1.0, 3.0}) {
            all.clear();
            const Vec margin = Vec::Constant(reach * h_);
            each_outer_in(p - margin, p + margin, [&](std::uint32_t n) {
                const double d = (x_[n] - p).norm();
                if (d <= reach * h_) {
                    all.emplace_back(d, n);
                }
            });
            if (all.size() >= count) {
                break;
            }
        }
        std::sort(all.begin(), all.end());
        std::vector<std::uint32_t> out;
        for (std::size_t i = 0; i < std::min(count, all.size()); ++i) {
            out.push_back(all[i].second);
        }
        return out;
    }
    void place_corners() {
        std::vector<char> done(topo_.vertices.size(), 0);
        for (const auto n : outer_) {
            if (at_[n].on == On::kCorner) {
                done[at_[n].id] = 1;
            }
        }
        for (std::uint32_t v = 0; v < topo_.vertices.size(); ++v) {
            fill_progress_poll(v, topo_.vertices.size());
            if (done[v] != 0 || curves_at_[v].empty()) {
                continue;
            }
            const auto exact = geom::project_point_on_vertex(cad_, v, topo_.vertices[v].position);
            const Vec p = exact ? exact->point : topo_.vertices[v].position;
            const Place place = corner_place(v);
            const auto near = nearest_outer(p, 8);
            std::vector<Way> ways;
            for (const auto n : near) {
                const Place& was = at_[n];
                const bool free =
                    (was.on == On::kFace && meet(was.faces, place.faces)) ||
                    (was.on == On::kCurve && std::binary_search(curves_at_[v].begin(),
                                                                curves_at_[v].end(), was.id));
                const double way = (x_[n] - p).norm();
                if (free && ways.size() < 4 && way < 1.2 * local_size(n)) {
                    ways.push_back(move_way(0.05 * way / local_size(n), n, p, place));
                }
            }
            add_insertions(ways, nearest_skin(p, near, place.faces), p, place);
            if (best_way(ways) < 0) {
                continue;
            }
            for (const auto n : touched_) {
                if (at_[n].on == On::kCorner && done[at_[n].id] == 0) {
                    done[at_[n].id] = 1;
                    ++report_.corners;
                }
            }
        }
    }

    // ---- outer mesh edges from one side of a curve to the other -------------------------
    [[nodiscard]] bool cuts(std::uint32_t a, std::uint32_t b) const {
        const Place &p = at_[a], &q = at_[b];
        if (p.faces.empty() || q.faces.empty() || meet(p.faces, q.faces)) {
            return false;
        }
        if (!meet(p.patches, q.patches)) {
            return true;
        }
        // Their faces also join over a rounded edge elsewhere. It is a cut where the two are
        // on either side of one curve and it passes between them.
        return crossed(a, b).first != kNone;
    }
    // The curve that a-b crosses and the arc length there.
    [[nodiscard]] std::pair<std::uint32_t, double> crossed(std::uint32_t a,
                                                           std::uint32_t b) const {
        const Vec &p = x_[a], &q = x_[b];
        const double l = (q - p).norm();
        const bool joined = meet(at_[a].patches, at_[b].patches);
        double least = joined ? 0.35 * l : kInf;
        std::pair<std::uint32_t, double> best{kNone, 0.0};
        Eigen::AlignedBox3d box(p);
        box.extend(q);
        for (std::uint32_t e = 0; e < curves_.size(); ++e) {
            const Curve& c = curves_[e];
            const bool left = meet(c.faces, at_[a].faces);
            const bool right = meet(c.faces, at_[b].faces);
            if ((!left && !right) || (joined && !(left && right)) ||
                c.box.exteriorDistance(box) > 2.0 * l) {
                continue;
            }
            const auto& s = c.pts;
            for (std::size_t i = 0; i + 1 < s.size(); ++i) {
                // Two walls of one rim are not on either side of it.
                if (joined && !(meet(at_[a].faces, faces_of_[c.edge_of[i]]) &&
                                meet(at_[b].faces, faces_of_[c.edge_of[i]]))) {
                    continue;
                }
                const Vec d1 = q - p, d2 = s[i + 1] - s[i], r = p - s[i];
                const double A = d1.squaredNorm(), E = d2.squaredNorm(), f = d2.dot(r);
                const double cc = d1.dot(r), B = d1.dot(d2), den = A * E - B * B;
                double u = den > 1e-12 * A * E ? std::clamp((B * f - cc * E) / den, 0.0, 1.0) : 0.5;
                double v = E > 0.0 ? std::clamp((B * u + f) / E, 0.0, 1.0) : 0.0;
                u = std::clamp((B * v - cc) / A, 0.0, 1.0);
                const double d = (r + u * d1 - v * d2).norm() + (left && right ? 0.0 : l);
                if (d < least) {
                    least = d;
                    best = {e, c.at[i] + v * std::sqrt(E)};
                }
            }
        }
        return best;
    }
    void push_skin(std::deque<Edge>& queue, const std::vector<std::uint32_t>& around) const {
        std::set<Edge> seen;
        for (const auto n : around) {
            for (const auto& f : skin_at(n)) {
                for (std::size_t k = 0; k < 3; ++k) {
                    const Edge e = std::minmax(f[k], f[(k + 1) % 3]);
                    if (cuts(e.first, e.second) && seen.insert(e).second) {
                        queue.push_back(e);
                    }
                }
            }
        }
    }
    void replace_cuts() {
        std::deque<Edge> queue;
        std::vector<std::uint32_t> from = outer_;
        sort_unique(from);
        push_skin(queue, from);
        std::sort(queue.begin(), queue.end());
        queue.erase(std::unique(queue.begin(), queue.end()), queue.end());
        std::size_t budget = 40 * queue.size() + 200;
        while (!queue.empty() && budget-- > 0) {
            fill_progress_poll();
            const auto [a, b] = queue.front();
            queue.pop_front();
            if (!cuts(a, b)) {
                continue;
            }
            const auto side = beside(a, b);
            if (side.size() != 2) {
                continue;
            }
            auto [e, s] = crossed(a, b);
            if (e == kNone) {
                continue;
            }
            const double l = (x_[a] - x_[b]).norm(), whole = length(e);
            std::vector<Way> ways;
            if (on_curve(side[0], e) && on_curve(side[1], e)) {
                ways.push_back(Way{-0.03, Step{Step::kSwap, {a, b, side[0], side[1]}}});
            }
            for (const auto n : {a, b}) {
                const auto q = exact_on(e, x_[n]);
                if (at_[n].on == On::kFace && meet(at_[n].faces, curves_[e].faces) && q &&
                    (*q - x_[n]).norm() < 0.7 * l) {
                    ways.push_back(move_way(0.03, n, *q, curve_place(e, *q)));
                }
            }
            const double end = curves_[e].closed ? 0.0 : std::min(0.3 * l, 0.5 * whole);
            if (const auto q = exact_on(e, sample_at(e, std::clamp(s, end, whole - end)))) {
                ways.push_back(Way{0.05, Step{Step::kSplitEdge,
                                              {a, b, kNone, kNone},
                                              *q,
                                              curve_place(e, *q)}});
            }
            const int k = best_way(ways);
            if (k < 0) {
                continue;
            }
            tally(ways[static_cast<std::size_t>(k)].step.kind);
            push_skin(queue, touched_);
        }
    }
    void tally(Step::Kind kind) {
        if (kind == Step::kSwap) {
            ++report_.swapped;
        } else if (kind == Step::kMove) {
            ++report_.moved;
        } else {
            ++report_.split;
        }
    }
    // The outer edge a-b, with c and d across it, becomes c-d: one cell more where the skin
    // dips under the curve, one cell less where it bridges it.
    std::vector<std::uint32_t> swap_cell(std::uint32_t a, std::uint32_t b, std::uint32_t c,
                                         std::uint32_t d) {
        const auto cells = ring(a, b);
        const auto joined = ring(c, d);
        if (cells.size() == 1 && joined.size() > 1 && beside(c, d).empty()) {
            kill(cells.front());
            return {a, b, c, d};
        }
        if (!joined.empty()) {
            return {};
        }
        // Outward of the face a-b-c is away from its own cell.
        for (const auto i : cells) {
            if (!has(t_[i], c)) {
                continue;
            }
            Tet n = t_[i];
            std::uint32_t inner = kNone;
            for (const auto m : n) {
                if (m != a && m != b && m != c) {
                    inner = m;
                }
            }
            std::replace(n.begin(), n.end(), inner, d);
            if (volume(n) >= 0.0) {
                return {}; // d is on the inner side: the skin does not dip here
            }
            std::swap(n[1], n[2]);
            add_tet(n);
            return {a, b, c, d};
        }
        return {};
    }

    // ---- stretches of a curve between two of its nodes that no outer mesh edge joins ------
    [[nodiscard]] std::vector<std::pair<double, std::uint32_t>>
    chain(std::uint32_t e, const std::vector<std::uint32_t>& nodes) const {
        std::vector<std::pair<double, std::uint32_t>> out;
        for (const auto n : nodes) {
            if (at_[n].on == On::kCorner) { // both ends when the curve comes back to it
                if (curves_[e].v0 == at_[n].id) {
                    out.emplace_back(0.0, n);
                }
                if (curves_[e].v1 == at_[n].id) {
                    out.emplace_back(length(e), n);
                }
            } else {
                out.emplace_back(on_samples(e, x_[n]).at, n);
            }
        }
        std::sort(out.begin(), out.end());
        if (curves_[e].closed && !out.empty()) {
            out.emplace_back(out.front().first + length(e), out.front().second);
        }
        return out;
    }
    [[nodiscard]] std::vector<std::vector<std::uint32_t>> nodes_by_curve() const {
        std::vector<std::vector<std::uint32_t>> out(curves_.size());
        std::vector<std::uint32_t> all = outer_;
        sort_unique(all);
        for (const auto n : all) {
            if (at_[n].on == On::kCurve) {
                out[at_[n].id].push_back(n);
            } else if (at_[n].on == On::kCorner) {
                for (const auto e : curves_at_[at_[n].id]) {
                    out[e].push_back(n);
                }
            }
        }
        return out;
    }
    // True when it changed something.
    bool close_gaps() {
        bool changed = false;
        std::set<Edge> given_up;
        for (std::uint32_t e = 0; e < curves_.size(); ++e) {
            auto nodes = nodes_by_curve()[e];
            for (std::size_t budget = 4 * nodes.size() + 40; budget-- > 0;) {
                fill_progress_poll();
                auto c = chain(e, nodes);
                if (c.empty() && curves_[e].closed) { // a rim without a node: from its start
                    c = {{0.0, kNone}, {length(e), kNone}};
                }
                std::size_t k = 0;
                // One or two nodes do not go around a ring, however they are joined.
                const bool ring_open = curves_[e].closed && c.size() < 4;
                const auto open = [&](std::size_t i) {
                    const auto a = c[i].second, b = c[i + 1].second;
                    return given_up.count(std::minmax(a, b)) == 0 &&
                           (ring_open || (a != b && beside(a, b).size() != 2));
                };
                while (k + 1 < c.size() && !open(k)) {
                    ++k;
                }
                if (k + 1 >= c.size()) {
                    break;
                }
                const auto a = c[k].second, b = c[k + 1].second;
                if (!close_gap(e, a, b, c[k].first, c[k + 1].first)) {
                    given_up.insert(std::minmax(a, b));
                    continue;
                }
                changed = true;
                for (const auto n : touched_) {
                    if (on_curve(n, e)) {
                        nodes.push_back(n);
                    }
                }
                sort_unique(nodes);
            }
        }
        return changed;
    }
    // One step on the stretch a..b of curve e: a cell swapped, or a node more on it.
    bool close_gap(std::uint32_t e, std::uint32_t a, std::uint32_t b, double from, double to) {
        std::vector<Way> ways;
        const auto add_swap = [&](std::uint32_t u, std::uint32_t v) {
            const auto side = beside(u, v);
            if (side.size() == 2 && ((side[0] == a && side[1] == b) ||
                                     (side[0] == b && side[1] == a))) {
                ways.push_back(Way{-0.03, Step{Step::kSwap, {u, v, a, b}}});
            }
        };
        const bool apart = a != b && beside(a, b).size() != 2;
        const auto between = apart ? ring(a, b) : std::vector<std::uint32_t>{};
        if (apart && between.empty()) {
            for (const auto& f : skin_at(a)) {
                add_swap(f[1], f[2]);
            }
        }
        for (const auto i : between) { // a cell bridges the inner edge a-b
            std::vector<std::uint32_t> rest;
            for (const auto n : t_[i]) {
                if (n != a && n != b) {
                    rest.push_back(n);
                }
            }
            add_swap(rest[0], rest[1]);
        }
        const double gap = to - from;
        const double size = a == kNone ? h_ : std::min(local_size(a), local_size(b));
        std::vector<double> stops;
        if (a == kNone) {
            stops = {0.0, 0.5 * to};
        } else if (gap > 2.0 * size) {
            stops = {from + size, to - size};
        } else if (gap > 0.25 * size) {
            stops = {0.5 * (from + to)};
        }
        for (const double stop : stops) {
            const double s = curves_[e].closed ? std::fmod(stop, length(e)) : stop;
            const auto exact = exact_on(e, sample_at(e, s));
            if (!exact) {
                continue;
            }
            const Vec p = *exact;
            const auto near = nearest_outer(p, 12);
            for (const auto n : near) {
                if (at_[n].on != On::kFace || !meet(at_[n].faces, curves_[e].faces)) {
                    continue;
                }
                const auto q = exact_on(e, x_[n]);
                if (!q || (*q - x_[n]).norm() > 0.7 * local_size(n)) {
                    continue;
                }
                double where = on_samples(e, *q).at;
                if (curves_[e].closed && where < from) {
                    where += length(e);
                }
                if (a == kNone ||
                    std::min(where - from, to - where) > 0.2 * std::min(gap, size)) {
                    ways.push_back(move_way(0.03, n, *q, curve_place(e, *q)));
                }
            }
            add_insertions(ways, nearest_skin(p, near, curves_[e].faces), p,
                           curve_place(e, p));
        }
        const int k = best_way(ways);
        if (k < 0) {
            return false;
        }
        tally(ways[static_cast<std::size_t>(k)].step.kind);
        return true;
    }

    // ---- the end ------------------------------------------------------------------------
    void settle() {
        changed_.resize(x_.size(), 0);
        std::vector<std::uint32_t> seeds;
        for (std::uint32_t n = 0; n < x_.size(); ++n) {
            if (changed_[n] != 0) {
                seeds.push_back(n);
            }
        }
        if (seeds.empty()) {
            return;
        }
        for (int sweep = 0; sweep < 4; ++sweep) {
            bool moved = false;
            for (const auto n : seeds) {
                fill_progress_poll();
                const std::size_t mark = undo_.size();
                if (star_quality(n) < kGoal && improve(n) && !pushed_through(mark)) {
                    commit();
                    moved = true;
                }
            }
            if (!moved) {
                break;
            }
        }
    }
    void measure() {
        std::vector<char> done(topo_.vertices.size(), 0);
        for (const auto n : outer_) {
            if (at_[n].on == On::kCorner) {
                done[at_[n].id] = 1;
            }
        }
        for (std::size_t v = 0; v < done.size(); ++v) {
            if (done[v] == 0 && !curves_at_[v].empty()) {
                ++report_.corners_left;
            }
        }
        report_.q_min = 1.0;
        for (std::uint32_t n = 0; n < changed_.size(); ++n) {
            if (changed_[n] != 0) {
                report_.q_min = std::min(report_.q_min, star_quality(n));
            }
        }
        const auto by_curve = nodes_by_curve();
        for (std::uint32_t e = 0; e < curves_.size(); ++e) {
            const auto c = chain(e, by_curve[e]);
            if (c.size() < 2 || (curves_[e].closed && c.size() < 4)) {
                report_.length_left += length(e);
                continue;
            }
            if (!curves_[e].closed) {
                report_.length_left += c.front().first + length(e) - c.back().first;
            }
            for (std::size_t i = 0; i + 1 < c.size(); ++i) {
                if (c[i].second != c[i + 1].second &&
                    beside(c[i].second, c[i + 1].second).size() != 2) {
                    report_.length_left += c[i + 1].first - c[i].first;
                }
            }
        }
    }

    const geom::CadModel& cad_;
    const geom::CadTopology& topo_;
    std::vector<Vec>& x_;
    std::vector<Tet>& t_;
    double h_, eps_ = 0.0;
    const MirrorFrame* mirror_;
    std::size_t max_nodes_, max_tets_;
    std::size_t alive_ = 0;
    std::vector<int> axes_; // normals of the mirror planes
    unsigned images_ = 1;   // the mesh and its mirror images
    std::vector<std::vector<std::uint32_t>> node_image_, curve_image_, corner_image_;
    std::vector<Curve> curves_;
    std::vector<std::uint32_t> patch_of_;
    std::vector<Plane> planes_;
    std::size_t bodies_ = 1;
    std::vector<std::vector<std::uint32_t>> corner_faces_, curves_at_, curves_of_, faces_of_;
    std::vector<Place> at_;
    std::vector<char> live_;
    std::vector<std::vector<std::uint32_t>> star_;
    std::vector<std::uint32_t> outer_, touched_;
    std::unordered_map<Cube, std::vector<std::uint32_t>, CubeHash> buckets_;
    std::vector<Cube> bucket_of_;
    std::vector<double> reach_;
    double longest_ = 0.0;
    std::vector<char> changed_; // nodes of accepted changes
    std::vector<Undo> undo_;
    SharpEdgeReport report_;
};

// Edges of the skin that are not between two faces.
std::size_t torn_edges(const std::vector<Tet>& tets) {
    std::unordered_map<TriKey, char, TriKeyMixHash> faces;
    faces.reserve(2 * tets.size());
    for (const Tet& n : tets) {
        for (const auto& f : detail::kTetFaces) {
            const auto at = [&](int i) { return n[static_cast<std::size_t>(f[i])]; };
            const TriKey k = sorted_tri_key(at(0), at(1), at(2));
            const auto [it, fresh] = faces.try_emplace(k, char{1});
            if (!fresh) {
                faces.erase(it);
            }
        }
    }
    std::vector<Edge> edges;
    edges.reserve(3 * faces.size());
    for (const auto& [f, one] : faces) {
        edges.emplace_back(f[0], f[1]);
        edges.emplace_back(f[1], f[2]);
        edges.emplace_back(f[0], f[2]);
    }
    std::sort(edges.begin(), edges.end());
    std::size_t torn = 0;
    for (auto it = edges.begin(); it != edges.end();) {
        const auto next = std::upper_bound(it, edges.end(), *it);
        torn += next - it != 2 ? 1U : 0U;
        it = next;
    }
    return torn;
}

} // namespace

SharpEdgeReport hold_sharp_edges(const geom::CadModel& cad, const geom::CadTopology& topo,
                                 std::vector<Eigen::Vector3d>& nodes,
                                 std::vector<std::array<std::uint32_t, 4>>& tets, double h,
                                 const MirrorFrame* mirror,
                                 std::vector<BoundarySupport>* owners, std::size_t max_nodes,
                                 std::size_t max_tets) {
    const auto nodes_before = nodes;
    const auto tets_before = tets;
    Holder holder(cad, topo, nodes, tets, h, mirror, max_nodes, max_tets);
    const SharpEdgeReport report = holder.run();
    if (report.skipped) {
        return report;
    }
    const auto buried = [&](const auto& x, const auto& t) {
        return count_buried_free_tet_faces(x, t, h).n_buried;
    };
    if (torn_edges(tets) > torn_edges(tets_before) ||
        buried(nodes, tets) > buried(nodes_before, tets_before)) {
        nodes = nodes_before;
        tets = tets_before;
        SharpEdgeReport nothing;
        nothing.reverted = true;
        return nothing;
    }
    if (owners != nullptr) {
        owners->resize(nodes.size());
        for (std::uint32_t n = 0; n < nodes.size(); ++n) {
            if (const auto owner = holder.owner(n)) {
                (*owners)[n] = *owner;
            }
        }
    }
    return report;
}

} // namespace polymesh::mesh
