// SPDX-License-Identifier: BSD-3-Clause
#include "mesh/sharp_edges.hpp"

#include "topology_keys.hpp"

#include "mesh/cell_validity.hpp"
#include "mesh/fill_progress.hpp"
#include "mesh/parallel_progress.hpp"
#include "mesh/tet_fill.hpp"

#include <Eigen/Geometry>

#include <algorithm>
#include <cmath>
#include <deque>
#include <functional>
#include <limits>
#include <numeric>
#include <optional>
#include <set>
#include <unordered_map>
#include <utility>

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

constexpr double kGoal = 0.12;   // cells below this shape quality get their nodes moved
constexpr double kAccept = 0.03; // no change may leave a cell below this
constexpr double kPlenty = 0.20; // shape above this does not make a change better

enum class On : std::uint8_t { kInside, kCorner, kCurve, kFace };

struct Place {
    On on = On::kInside;
    std::uint32_t id = kNone;           // CAD vertex, edge or face
    std::vector<std::uint32_t> patches; // sorted; the faces it lies on, joined over smooth edges
};

struct Curve {
    std::vector<double> at; // arc length at every sample
    Eigen::AlignedBox3d box;
    std::vector<std::uint32_t> patches;
    bool sharp = false;
    bool closed = false;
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
           std::vector<Tet>& tets, double h)
        : cad_(cad), topo_(topo), x_(nodes), t_(tets), h_(h), eps_(1e-6 * h) {}

    SharpEdgeReport run() {
        read_topology();
        if (sharp_.empty()) {
            return report_;
        }
        read_mesh();
        fill_progress_phase("sharp_edges_corners");
        place_corners();
        fill_progress_phase("sharp_edges_cuts");
        replace_cuts();
        fill_progress_phase("sharp_edges_gaps");
        close_gaps();
        replace_cuts();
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

    [[nodiscard]] const std::vector<Place>& places() const { return at_; }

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
        curves_.resize(topo_.edges.size());
        for (std::size_t e = 0; e < topo_.edges.size(); ++e) {
            Curve& c = curves_[e];
            const auto& edge = topo_.edges[e];
            c.sharp = edge.feature == geom::CadEdgeFeature::kSharp && edge.samples.size() > 1 &&
                      edge.length > 0.0;
            c.closed = edge.v0 == edge.v1;
            if (!c.sharp) {
                for (const auto f : faces_of[e]) {
                    root[find(f)] = find(faces_of[e].front());
                }
                continue;
            }
            c.at.push_back(0.0);
            c.box.extend(edge.samples.front());
            for (std::size_t i = 1; i < edge.samples.size(); ++i) {
                c.at.push_back(c.at.back() + (edge.samples[i] - edge.samples[i - 1]).norm());
                c.box.extend(edge.samples[i]);
            }
            sharp_.push_back(static_cast<std::uint32_t>(e));
        }
        patch_of_.resize(topo_.faces.size());
        for (std::uint32_t f = 0; f < topo_.faces.size(); ++f) {
            patch_of_[f] = find(f);
        }
        corner_patches_.resize(topo_.vertices.size());
        curves_at_.resize(topo_.vertices.size());
        for (const auto e : sharp_) {
            for (const auto f : faces_of[e]) {
                curves_[e].patches.push_back(patch_of_[f]);
            }
            sort_unique(curves_[e].patches);
            for (const auto v : {topo_.edges[e].v0, topo_.edges[e].v1}) {
                if (v < corner_patches_.size()) {
                    auto& p = corner_patches_[v];
                    p.insert(p.end(), curves_[e].patches.begin(), curves_[e].patches.end());
                    sort_unique(p);
                    curves_at_[v].push_back(e);
                    sort_unique(curves_at_[v]);
                }
            }
        }
    }

    // Arc length and point on a curve's samples next to `p`.
    [[nodiscard]] std::pair<double, Vec> on_samples(std::uint32_t e, const Vec& p) const {
        const auto& s = topo_.edges[e].samples;
        double best = kInf, at = 0.0;
        Vec q = s.front();
        for (std::size_t i = 0; i + 1 < s.size(); ++i) {
            const Vec d = s[i + 1] - s[i];
            const double l2 = d.squaredNorm();
            const double u = l2 > 0.0 ? std::clamp((p - s[i]).dot(d) / l2, 0.0, 1.0) : 0.0;
            const Vec r = s[i] + u * d;
            if ((r - p).squaredNorm() < best) {
                best = (r - p).squaredNorm();
                q = r;
                at = curves_[e].at[i] + u * std::sqrt(l2);
            }
        }
        return {at, q};
    }
    [[nodiscard]] Vec sample_at(std::uint32_t e, double at) const {
        const auto& s = topo_.edges[e].samples;
        const auto& a = curves_[e].at;
        const auto above = std::upper_bound(a.begin() + 1, a.end() - 1, at);
        const auto i = static_cast<std::size_t>(above - a.begin());
        const double span = a[i] - a[i - 1];
        const double u = span > 0.0 ? std::clamp((at - a[i - 1]) / span, 0.0, 1.0) : 0.0;
        return s[i - 1] + u * (s[i] - s[i - 1]);
    }
    [[nodiscard]] std::optional<Vec> exact_on(std::uint32_t e, const Vec& p) const {
        const auto r = geom::project_point_on_edge(cad_, e, p);
        return r ? std::optional<Vec>(r->point) : std::nullopt;
    }
    [[nodiscard]] double length(std::uint32_t e) const { return curves_[e].at.back(); }

    [[nodiscard]] Place corner_place(std::uint32_t v) const {
        return {On::kCorner, v, corner_patches_[v]};
    }
    [[nodiscard]] Place curve_place(std::uint32_t e) const {
        return {On::kCurve, e, curves_[e].patches};
    }
    [[nodiscard]] Place place_of(const Vec& p) const {
        for (std::uint32_t v = 0; v < topo_.vertices.size(); ++v) {
            if (!curves_at_[v].empty() && (topo_.vertices[v].position - p).norm() <= eps_) {
                return corner_place(v);
            }
        }
        for (const auto e : sharp_) {
            if (curves_[e].box.exteriorDistance(p) > 0.1 * h_ ||
                geom::edge_distance_lower_bound(cad_, e, p) > eps_) {
                continue;
            }
            if (const auto q = exact_on(e, p); q && (*q - p).norm() <= eps_) {
                return curve_place(e);
            }
        }
        const auto r = geom::project_point_on_surface(cad_, p);
        if (r && r->face_id < patch_of_.size()) {
            return {On::kFace, r->face_id, {patch_of_[r->face_id]}};
        }
        return {On::kFace, kNone, {}};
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
        star_.resize(x_.size());
        at_.resize(x_.size());
        std::unordered_map<TriKey, std::array<std::uint32_t, 3>, TriKeyMixHash> faces;
        faces.reserve(2 * t_.size());
        for (std::uint32_t i = 0; i < t_.size(); ++i) {
            Tet& n = t_[i];
            if (volume(n) < 0.0) {
                std::swap(n[1], n[2]);
            }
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
        undo_.push_back({Undo::kAddedNode, n, {}, {}});
        return n;
    }
    void add_tet(const Tet& n) {
        const auto i = static_cast<std::uint32_t>(t_.size());
        t_.push_back(n);
        live_.push_back(1);
        for (const auto m : n) {
            star_[m].push_back(i);
        }
        undo_.push_back({Undo::kAddedTet, i, {}, {}});
    }
    void kill(std::uint32_t i) {
        live_[i] = 0;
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
                break;
            case Undo::kAddedTet:
                for (const auto m : t_.back()) {
                    star_[m].pop_back();
                }
                t_.pop_back();
                live_.pop_back();
                break;
            case Undo::kKilledTet:
                live_[u.id] = 1;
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
            const auto r = geom::project_point_on_face(cad_, place.id, p);
            if (r && r->support_kind != geom::CadSupportKind::kEdge &&
                r->support_kind != geom::CadSupportKind::kVertex) {
                return r->point;
            }
        }
        return std::nullopt;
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
                    Vec p = base + step * size * w;
                    if (place.on != On::kInside) {
                        const auto q = held(n, p);
                        if (!q || (*q - base).norm() < 1e-3 * step * size ||
                            (*q - base).norm() > 1.5 * step * size) {
                            continue;
                        }
                        p = *q;
                    }
                    x_[n] = p;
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
        x_[n] = from;
        if (moved) {
            move(n, keep);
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
            for (const auto n : poor) {
                moved = improve(n) || moved;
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
    template <class Way> int best_way(std::vector<std::pair<double, Way>>& ways) {
        int best = -1;
        double top = -kInf;
        const std::size_t mark = undo_.size();
        for (std::size_t k = 0; k < ways.size(); ++k) {
            const auto seeds = ways[k].second();
            const double q = seeds.empty() ? -1.0 : relax(seeds);
            rollback(mark);
            if (q >= kAccept && std::min(q, kPlenty) - ways[k].first > top) {
                top = std::min(q, kPlenty) - ways[k].first;
                best = static_cast<int>(k);
            }
        }
        if (best >= 0) {
            touched_ = ways[static_cast<std::size_t>(best)].second();
            relax(touched_);
            undo_.clear();
        }
        return best;
    }
    using Way = std::function<std::vector<std::uint32_t>()>;

    // ---- corners -----------------------------------------------------------------------
    // The outer faces nearest to p, looked up around the outer nodes nearest to p.
    struct Spot {
        std::array<std::uint32_t, 3> face{};
        std::array<double, 3> w{};
        double distance = kInf;
    };
    [[nodiscard]] Spot nearest_skin(const Vec& p, const std::vector<std::uint32_t>& from) const {
        Spot best;
        for (const auto n : from) {
            for (const auto& f : skin_at(n)) {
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
    void add_insertions(std::vector<std::pair<double, Way>>& ways, const Spot& spot, const Vec& p,
                        const Place& place) {
        if (spot.distance == kInf) {
            return;
        }
        for (std::size_t k = 0; k < 3; ++k) {
            const auto a = spot.face[(k + 1) % 3], b = spot.face[(k + 2) % 3];
            if (spot.w[k] < 0.34) {
                ways.emplace_back(0.02, [this, a, b, p, place] {
                    const auto m = add_node(p, place);
                    split_edge(a, b, m);
                    return std::vector<std::uint32_t>{a, b, m};
                });
            }
        }
        if (*std::min_element(spot.w.begin(), spot.w.end()) > 0.05) {
            const auto f = spot.face;
            ways.emplace_back(0.02, [this, f, p, place] {
                const auto m = add_node(p, place);
                split_face(f, m);
                return std::vector<std::uint32_t>{f[0], f[1], f[2], m};
            });
        }
    }
    [[nodiscard]] std::vector<std::uint32_t> nearest_outer(const Vec& p, std::size_t count) const {
        std::vector<std::pair<double, std::uint32_t>> all;
        for (const auto n : outer_) {
            const double d = (x_[n] - p).squaredNorm();
            if (d < 9.0 * h_ * h_) {
                all.emplace_back(d, n);
            }
        }
        count = std::min(count, all.size());
        std::partial_sort(all.begin(), all.begin() + static_cast<std::ptrdiff_t>(count),
                          all.end());
        std::vector<std::uint32_t> out;
        for (std::size_t i = 0; i < count; ++i) {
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
            std::vector<std::pair<double, Way>> ways;
            for (const auto n : near) {
                const Place& was = at_[n];
                const bool free =
                    was.on == On::kFace ||
                    (was.on == On::kCurve && std::binary_search(curves_at_[v].begin(),
                                                                curves_at_[v].end(), was.id));
                const double way = (x_[n] - p).norm();
                if (free && ways.size() < 4 && way < 1.2 * local_size(n)) {
                    ways.emplace_back(0.05 * way / local_size(n), [this, n, p, place] {
                        move(n, p, place);
                        return std::vector<std::uint32_t>{n};
                    });
                }
            }
            add_insertions(ways, nearest_skin(p, near), p, place);
            const std::size_t before = x_.size();
            if (best_way(ways) >= 0) {
                ++report_.corners;
                note_new_nodes(before);
            }
        }
    }
    void note_new_nodes(std::size_t before) {
        for (std::size_t n = before; n < x_.size(); ++n) {
            outer_.push_back(static_cast<std::uint32_t>(n));
        }
    }

    // ---- outer mesh edges from one side of a curve to the other -------------------------
    [[nodiscard]] bool cuts(std::uint32_t a, std::uint32_t b) const {
        const Place &p = at_[a], &q = at_[b];
        return !p.patches.empty() && !q.patches.empty() && !meet(p.patches, q.patches);
    }
    // The curve that a-b crosses and the arc length there.
    [[nodiscard]] std::pair<std::uint32_t, double> crossed(std::uint32_t a,
                                                           std::uint32_t b) const {
        const Vec &p = x_[a], &q = x_[b];
        const double l = (q - p).norm();
        double least = kInf;
        std::pair<std::uint32_t, double> best{kNone, 0.0};
        Eigen::AlignedBox3d box(p);
        box.extend(q);
        for (const auto e : sharp_) {
            const Curve& c = curves_[e];
            const bool left = meet(c.patches, at_[a].patches);
            const bool right = meet(c.patches, at_[b].patches);
            if ((!left && !right) || c.box.exteriorDistance(box) > 2.0 * l) {
                continue;
            }
            const auto& s = topo_.edges[e].samples;
            for (std::size_t i = 0; i + 1 < s.size(); ++i) {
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
            std::vector<std::pair<double, Way>> ways;
            std::vector<int> kinds;
            if (on_curve(side[0], e) && on_curve(side[1], e)) {
                ways.emplace_back(-0.03, [this, a = a, b = b, c = side[0], d = side[1]] {
                    return swap_cell(a, b, c, d);
                });
                kinds.push_back(0);
            }
            for (const auto n : {a, b}) {
                if (at_[n].on != On::kFace) {
                    continue;
                }
                const auto q = exact_on(e, x_[n]);
                if (q && (*q - x_[n]).norm() < 0.7 * l) {
                    ways.emplace_back(0.03, [this, n, p = *q, e = e] {
                        move(n, p, curve_place(e));
                        return std::vector<std::uint32_t>{n};
                    });
                    kinds.push_back(1);
                }
            }
            const double end = curves_[e].closed ? 0.0 : std::min(0.3 * l, 0.5 * whole);
            const auto q = exact_on(e, sample_at(e, std::clamp(s, end, whole - end)));
            if (q) {
                ways.emplace_back(0.05, [this, a = a, b = b, p = *q, e = e] {
                    const auto m = add_node(p, curve_place(e));
                    split_edge(a, b, m);
                    return std::vector<std::uint32_t>{a, b, m};
                });
                kinds.push_back(2);
            }
            const std::size_t before = x_.size();
            const int k = best_way(ways);
            if (k < 0) {
                continue;
            }
            const int kind = kinds[static_cast<std::size_t>(k)];
            ++(kind == 0 ? report_.swapped : kind == 1 ? report_.moved : report_.split);
            note_new_nodes(before);
            push_skin(queue, touched_);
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
            if (at_[n].on == On::kCorner && !curves_[e].closed) {
                if (topo_.edges[e].v0 == at_[n].id) {
                    out.emplace_back(0.0, n);
                } else if (topo_.edges[e].v1 == at_[n].id) {
                    out.emplace_back(length(e), n);
                }
            } else {
                out.emplace_back(on_samples(e, x_[n]).first, n);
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
    void close_gaps() {
        auto by_curve = nodes_by_curve();
        for (const auto e : sharp_) {
            auto& nodes = by_curve[e];
            std::set<Edge> given_up;
            for (std::size_t budget = 4 * nodes.size() + 40; budget-- > 0;) {
                fill_progress_poll();
                const auto c = chain(e, nodes);
                std::size_t k = 0;
                const auto open = [&](std::size_t i) {
                    const auto a = c[i].second, b = c[i + 1].second;
                    return a != b && given_up.count(std::minmax(a, b)) == 0 &&
                           beside(a, b).size() != 2;
                };
                while (k + 1 < c.size() && !open(k)) {
                    ++k;
                }
                if (k + 1 >= c.size()) {
                    break;
                }
                const auto a = c[k].second, b = c[k + 1].second;
                double s = 0.5 * (c[k].first + c[k + 1].first);
                if (s > length(e)) {
                    s -= length(e);
                }
                const std::size_t before = x_.size();
                const auto added = close_gap(e, a, b, s);
                if (added == kNone) {
                    given_up.insert(std::minmax(a, b));
                    continue;
                }
                note_new_nodes(before);
                if (added != a) {
                    nodes.push_back(added);
                }
            }
        }
    }
    // One step on the stretch a..b of curve e: a cell swapped, or a node more on it. Returns
    // the new node, `a` for a swap, kNone when nothing sound was found.
    std::uint32_t close_gap(std::uint32_t e, std::uint32_t a, std::uint32_t b, double s) {
        const auto exact = exact_on(e, sample_at(e, s));
        if (!exact) {
            return kNone;
        }
        const Vec p = *exact;
        std::vector<std::pair<double, Way>> ways;
        std::vector<int> kinds;
        std::vector<std::uint32_t> near;
        for (const auto n : {a, b}) {
            for (const auto& f : skin_at(n)) {
                near.insert(near.end(), f.begin(), f.end());
            }
        }
        sort_unique(near);
        // One outer edge between a and b.
        if (ring(a, b).empty()) {
            for (const auto& f : skin_at(a)) {
                const auto side = beside(f[1], f[2]);
                if (side.size() == 2 && ((side[0] == a && side[1] == b) ||
                                         (side[0] == b && side[1] == a))) {
                    ways.emplace_back(-0.03, [this, u = f[1], v = f[2], a, b] {
                        return swap_cell(u, v, a, b);
                    });
                    kinds.push_back(0);
                }
            }
        }
        const double gap = (x_[a] - x_[b]).norm();
        for (const auto n : near) {
            if (at_[n].on != On::kFace || !meet(at_[n].patches, curves_[e].patches)) {
                continue;
            }
            const auto q = exact_on(e, x_[n]);
            if (q && (*q - x_[n]).norm() < 0.7 * local_size(n) &&
                (*q - x_[a]).norm() > 0.2 * gap && (*q - x_[b]).norm() > 0.2 * gap &&
                (*q - x_[a]).norm() < gap && (*q - x_[b]).norm() < gap) {
                ways.emplace_back(0.03, [this, n, q = *q, e] {
                    move(n, q, curve_place(e));
                    return std::vector<std::uint32_t>{n};
                });
                kinds.push_back(static_cast<int>(n) + 3);
            }
        }
        if (gap > 0.25 * std::min(local_size(a), local_size(b))) {
            add_insertions(ways, nearest_skin(p, near), p, curve_place(e));
        }
        const std::size_t before = x_.size();
        const int k = best_way(ways);
        if (k < 0) {
            return kNone;
        }
        if (static_cast<std::size_t>(k) < kinds.size()) {
            const int kind = kinds[static_cast<std::size_t>(k)];
            ++(kind == 0 ? report_.swapped : report_.moved);
            return kind == 0 ? a : static_cast<std::uint32_t>(kind - 3);
        }
        ++report_.split;
        return static_cast<std::uint32_t>(before);
    }

    // ---- the end ------------------------------------------------------------------------
    void settle() {
        std::vector<std::uint32_t> seeds = outer_;
        sort_unique(seeds);
        std::vector<std::uint32_t> poor;
        for (const auto n : seeds) {
            if (star_quality(n) < kGoal) {
                poor.push_back(n);
            }
        }
        report_.q_min = relax(poor, 6);
        undo_.clear();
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
        const auto by_curve = nodes_by_curve();
        for (const auto e : sharp_) {
            const auto c = chain(e, by_curve[e]);
            if (c.size() < 2) {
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
    double h_, eps_;
    std::vector<Curve> curves_;
    std::vector<std::uint32_t> sharp_, patch_of_;
    std::vector<std::vector<std::uint32_t>> corner_patches_, curves_at_;
    std::vector<Place> at_;
    std::vector<char> live_;
    std::vector<std::vector<std::uint32_t>> star_;
    std::vector<std::uint32_t> outer_, touched_;
    std::vector<Undo> undo_;
    SharpEdgeReport report_;
};

} // namespace

SharpEdgeReport hold_sharp_edges(const geom::CadModel& cad, const geom::CadTopology& topo,
                                 std::vector<Eigen::Vector3d>& nodes,
                                 std::vector<std::array<std::uint32_t, 4>>& tets, double h,
                                 std::vector<BoundarySupport>* owners) {
    const auto nodes_before = nodes;
    const auto tets_before = tets;
    Holder holder(cad, topo, nodes, tets, h);
    SharpEdgeReport report = holder.run();
    const auto buried = [&](const auto& x, const auto& t) {
        return count_buried_free_tet_faces(x, t, h).n_buried;
    };
    if (buried(nodes, tets) > buried(nodes_before, tets_before)) {
        nodes = nodes_before;
        tets = tets_before;
        report.reverted = true;
        return report;
    }
    if (owners != nullptr) {
        owners->resize(nodes.size());
        const auto& places = holder.places();
        for (std::size_t n = 0; n < places.size(); ++n) {
            if (places[n].on == On::kCorner) {
                (*owners)[n] = {BoundarySupportKind::kCadVertex, places[n].id};
            } else if (places[n].on == On::kCurve) {
                (*owners)[n] = {BoundarySupportKind::kCadEdge, places[n].id};
            }
        }
    }
    return report;
}

} // namespace polymesh::mesh
