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
#include <atomic>
#include <bit>
#include <cmath>
#include <deque>
#include <exception>
#include <format>
#include <limits>
#include <map>
#include <numbers>
#include <numeric>
#include <optional>
#include <span>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>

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
constexpr double kShrink = 0.62;     // size factor at a place that did not come out right
constexpr double kPoor = 0.35;       // shape quality below which a tetrahedron is worked on
constexpr double kNearlyFlat = 0.03; // and below which it encloses next to nothing
// Where two faces touch, the gap or the wall between them narrows to nothing and no size draws
// it. Below this share of the size a place started with, it is left as it came out.
constexpr double kLeaveOpen = 0.02;
// Nor is anything drawn with sides below this share of the requested size. A fillet that runs
// out to nothing has a radius of a micron at its tip, and the skin there is no further from
// the part than that radius.
constexpr double kLeastSide = 0.012;
constexpr double kOpenArea = 0.25; // share of a face, and of the part, such places may cost
constexpr double kOpenVolume = 0.01;
constexpr double kOpened = 1e-3;   // and what moving nodes may add, in squares of the size
constexpr int kMaxRounds = 24;     // layouts of the whole surface
constexpr int kMaxEdgeRounds = 72; // layouts of the edges alone, which cost next to nothing
constexpr int kMaxGrowing = 5;  // rounds in a row that each refine more places than the last
constexpr int kMaxNotFewer = 3; // whole rounds that refine about as many places as any before
constexpr std::size_t kFewPlaces = 50; // and more than this
// A side that turns by one radian bulges by tan(1/4)/2 = 0.128 of its length, the middle of a
// facet by a sixth. A side across a bore is a third of its length away from the wall or more.
constexpr double kSideBulge = 0.16;
// A step in the skin no higher than this is left out: in requested sizes, and on a curve in
// the longest element side its bend allows.
constexpr double kLedge = 0.01;
// A higher step is drawn, up to this height. The nodes on its two edges lie opposite each
// other, and the elements beside it are at most so many times as long as it is high there.
constexpr double kHighLedge = 0.25;
constexpr double kDrawnSides = 20.0;
// Where the two edges of a face run into each other, it is left out as far as it is thinner
// than this, and a step as far as it is lower than this.
constexpr double kThinEnd = 0.0075;
constexpr double kLowEnd = 0.005;
constexpr double kLedgeOnCurve = 0.2;
constexpr double kHair = 1e-3;      // what is thinner than this, in sizes, comes from rounding
constexpr double kLedgeSides = 5.0; // least element side beside such a step, in its heights
constexpr double kLedgeSlender = 4.0; // so many times longer is an outline than it is high
constexpr double kLedgeLong = 25.0;   // and the step this many times: a shorter one is drawn
constexpr double kTinyPatch = 0.2;    // or this small beside the highest step that is left out
constexpr double kFacetBulge = 0.22;
// Gap, in sizes, below which faces that run into each other share their layout.
constexpr double kMatched = 1.2;
constexpr double kClose = 0.25; // the same for faces that meet nowhere, at their closest
// Faces meet at an angle that small where its cosine is above the first of these, 16 degrees,
// in the middle of their edge, or above the second, 46 degrees, all along it.
constexpr double kTangent = 0.96;
constexpr double kNarrow = 0.70;
constexpr double kFacing = 0.86;   // the same for faces without a common edge, 30 degrees
constexpr double kBesideRim = 0.9; // `kEncroach` for the nodes one takes over
// The gap up to which only the nodes of one belong on the other, and the same for two edges.
// Beyond it no node of one lies in the ball of a facet of the other. It is less than
// `kMatched`: straight across, a curved face is further away than at its closest.
constexpr double kSideBySide = 0.6;
constexpr double kSameWay = 0.97;    // cosine between edges that leave a vertex the same way
constexpr double kMatchedPack = 0.5; // least node spacing of what one takes over, in sizes
// A facet across the seam of two faces: how far it may leave them, in its longest side.
constexpr double kBridge = 0.06;
// Volume of the cells of a wedge that counts as flat, in the cube of their longest side.
constexpr double kFlatWedge = 0.02;
constexpr double kSeam = 0.985; // cosine of the bend below which an edge is only a seam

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
        build(n, box_of, [](std::size_t) { return 0.0; });
    }
    // The same for `lowest`, with the value of item i at no distance from it.
    template <class BoxOf, class ValueOf>
    void build(std::size_t n, const BoxOf& box_of, const ValueOf& value_of) {
        order_.resize(n);
        boxes_.resize(n);
        for (std::size_t i = 0; i < n; ++i) {
            order_[i] = static_cast<std::uint32_t>(i);
            boxes_[i] = box_of(i);
        }
        nodes_.clear();
        if (n > 0) {
            split(0, static_cast<std::uint32_t>(n), value_of);
        }
    }
    // The least value(item) at `p`, or `best` where none is lower. The value of an item grows
    // by at least `growth` times the distance of `p` from its box.
    template <class Value>
    [[nodiscard]] double lowest(const Vec& p, double growth, double best,
                                const Value& value) const {
        if (nodes_.empty()) {
            return best;
        }
        const auto bound = [&](std::uint32_t id) {
            return nodes_[id].least + growth * nodes_[id].box.exteriorDistance(p);
        };
        std::array<std::pair<double, std::uint32_t>, 96> stack{};
        std::size_t top = 0;
        stack[top++] = {bound(0), 0};
        while (top > 0) {
            const auto [low, id] = stack[--top];
            if (!(low < best)) {
                continue;
            }
            const Node& node = nodes_[id];
            if (node.right == 0) {
                for (std::uint32_t i = node.begin; i < node.end; ++i) {
                    best = std::min(best, value(order_[i]));
                }
                continue;
            }
            std::pair<double, std::uint32_t> first{bound(node.left), node.left};
            std::pair<double, std::uint32_t> second{bound(node.right), node.right};
            if (second.first < first.first) {
                std::swap(first, second);
            }
            stack[top++] = second;
            stack[top++] = first;
        }
        return best;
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
        double least = 0.0;
        std::uint32_t begin = 0, end = 0, left = 0, right = 0;
    };
    template <class ValueOf>
    std::uint32_t split(std::uint32_t begin, std::uint32_t end, const ValueOf& value_of) {
        const auto id = static_cast<std::uint32_t>(nodes_.size());
        nodes_.push_back({});
        Eigen::AlignedBox3d box, mids;
        double least = std::numeric_limits<double>::infinity();
        for (std::uint32_t i = begin; i < end; ++i) {
            least = std::min(least, value_of(order_[i]));
            box.extend(boxes_[order_[i]]);
            mids.extend(boxes_[order_[i]].center());
        }
        nodes_[id].box = box;
        nodes_[id].least = least;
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
            const std::uint32_t left = split(begin, half, value_of);
            const std::uint32_t right = split(half, end, value_of);
            nodes_[id].left = left;
            nodes_[id].right = right;
        }
        return id;
    }
    std::vector<std::uint32_t> order_;
    std::vector<Eigen::AlignedBox3d> boxes_;
    std::vector<Node> nodes_;
};

// Points that can be added one at a time and searched within a radius. Cells far smaller than
// the radius would take most of the time: a face with one tiny rim side has nodes a hundred
// times as far apart elsewhere. So there are grids with cells from `least` to `most`, each
// twice as large as the last, and a search takes the one that fits its radius.
class PointGrid {
  public:
    PointGrid(double least, double most) {
        levels_.push_back({least, {}});
        while (levels_.back().cell < most) {
            levels_.push_back({2.0 * levels_.back().cell, {}});
        }
    }
    void add(std::uint32_t id, const Vec& p) {
        for (Level& level : levels_) {
            level.cells[key(level.at(p))].push_back(id);
        }
    }
    // True when hit(id) is for one of the points within `radius`. It is asked for others
    // nearby too.
    template <class Hit>
    [[nodiscard]] bool any_near(const Vec& p, double radius, const Hit& hit) const {
        std::size_t k = 0;
        while (k + 1 < levels_.size() && levels_[k].cell < radius) {
            ++k;
        }
        const Level& level = levels_[k];
        const Eigen::Vector3i lo = level.at(p - Vec::Constant(radius));
        const Eigen::Vector3i hi = level.at(p + Vec::Constant(radius));
        for (int x = lo.x(); x <= hi.x(); ++x) {
            for (int y = lo.y(); y <= hi.y(); ++y) {
                for (int z = lo.z(); z <= hi.z(); ++z) {
                    const auto it = level.cells.find(key({x, y, z}));
                    if (it != level.cells.end() && std::ranges::any_of(it->second, hit)) {
                        return true;
                    }
                }
            }
        }
        return false;
    }

  private:
    struct Level {
        double cell;
        std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> cells;
        [[nodiscard]] Eigen::Vector3i at(const Vec& p) const {
            return (p / cell).array().floor().cast<int>();
        }
    };
    static std::uint64_t key(const Eigen::Vector3i& c) {
        const auto part = [](int v) {
            return static_cast<std::uint64_t>(static_cast<std::uint32_t>(v + (1 << 20)) &
                                              0x1fffffU);
        };
        return part(c.x()) << 42U | part(c.y()) << 21U | part(c.z());
    }
    std::vector<Level> levels_;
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
        const bool first = crossings(p, rays[0]) % 2 == 1;
        const bool second = crossings(p, rays[1]) % 2 == 1;
        return first == second ? first : crossings(p, rays[2]) % 2 == 1;
    }
    [[nodiscard]] double distance(const Vec& p, double limit) const {
        return tree_.lowest(p, 1.0, limit, [&](std::uint32_t t) {
            const auto& f = surface_.triangles[t];
            return tri_distance(p, surface_.vertices[f[0]], surface_.vertices[f[1]],
                                surface_.vertices[f[2]]);
        });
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
    /// A step of this height along a-b is left out, so the caller's size need not resolve it.
    /// Small elements there would have to climb it.
    void ease(const Vec& a, const Vec& b, double height) {
        eased_.push_back({a, b, kLedgeSides * height});
    }
    /// The height of a step near `p`, 0 where there is none.
    [[nodiscard]] double step_near(const Vec& p) const {
        double height = 0.0;
        eased_tree_.walk([&](const Eigen::AlignedBox3d& box) { return box.contains(p); },
                         [&](std::uint32_t i) {
                             const Step& step = eased_[i];
                             if (off_step(step, p) < step.size) {
                                 height = std::max(height, step.size / kLedgeSides);
                             }
                         });
        return height;
    }
    void ease_done() {
        eased_tree_.build(eased_.size(), [&](std::size_t i) {
            const Vec reach = Vec::Constant(eased_[i].size);
            return Eigen::AlignedBox3d(eased_[i].a.cwiseMin(eased_[i].b) - reach,
                                       eased_[i].a.cwiseMax(eased_[i].b) + reach);
        });
    }
    void rebuild() {
        tree_.build(
            places_.size(),
            [&](std::size_t i) { return Eigen::AlignedBox3d(places_[i].first); },
            [&](std::size_t i) { return places_[i].second; });
        least_ = h_;
        for (const auto& [p, size] : places_) {
            least_ = std::min(least_, size);
        }
    }
    [[nodiscard]] double operator()(const Vec& p) const {
        double best = user_ ? std::min(h_, user_(p)) : h_;
        eased_tree_.walk([&](const Eigen::AlignedBox3d& box) { return box.contains(p); },
                         [&](std::uint32_t i) {
                             const Step& step = eased_[i];
                             best =
                                 std::max(best, std::min(h_, step.size - off_step(step, p)));
                         });
        return tree_.lowest(p, kGrowth, best, [&](std::uint32_t i) {
            return places_[i].second + kGrowth * (places_[i].first - p).norm();
        });
    }
    [[nodiscard]] double least() const { return least_; }
    [[nodiscard]] std::size_t count() const { return places_.size(); }

  private:
    double h_;
    const SizeFieldFn& user_;
    std::vector<std::pair<Vec, double>> places_;
    BoxTree tree_;
    struct Step {
        Vec a, b;
        double size;
    };
    [[nodiscard]] static double off_step(const Step& step, const Vec& p) {
        const Vec d = step.b - step.a;
        const double t =
            std::clamp((p - step.a).dot(d) / std::max(d.squaredNorm(), 1e-300), 0.0, 1.0);
        return (p - step.a - t * d).norm();
    }
    std::vector<Step> eased_;
    BoxTree eased_tree_;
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
        n_cad_vertices_ = topo_.vertices.size();
        merged_.resize(topo_.vertices.size());
        std::iota(merged_.begin(), merged_.end(), 0U);
        edge_cad_.resize(topo_.edges.size());
        std::iota(edge_cad_.begin(), edge_cad_.end(), 0U);
        lift_.assign(topo_.edges.size(), 0.0);
        skew_.assign(topo_.faces.size(), 0.0);
        join_tiny_edges();
        join_doubled_vertices();
        join_doubled_edges();
        absorb_ledges();
        drop_merged_vertices();
        index_topology();
        sample_cusps();
        find_touching_faces();
        first_sizes();
        size_.rebuild();
        started_.emplace(size_);
        std::string open;
        std::size_t last_added = 0;
        int growing = 0, not_fewer = 0;
        std::size_t most_added = 0;
        double streak_least = 0.0; // the smallest size when the current run of growth began
        for (int whole_rounds = 0, edge_rounds = 0;
             whole_rounds < kMaxRounds && edge_rounds < kMaxEdgeRounds;) {
            ++out.rounds;
            size_.rebuild();
            if (size_.least() < 1e-3 * h_) {
                out.refused = "the size fell below a thousandth of the request at " + open;
                return out;
            }
            if (too_many(surface_nodes())) {
                out.refused = too_large();
                return out;
            }
            fill_progress_phase("conforming_layout", whole_rounds + 1, kMaxRounds);
            // The last layouts have to do with the sizes there are.
            enough_ = enough_ || whole_rounds + 2 >= kMaxRounds;
            const std::size_t before = size_.count();
            left_open_.clear();
            lay_edges(open);
            const bool edges_settled = size_.count() == before;
            ++(edges_settled ? whole_rounds : edge_rounds);
            if (edges_settled) {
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
                // touch along a line it narrows to nothing, and every round needs more
                // and smaller ones.
                growing = added > last_added ? growing + 1 : 0;
                if (growing <= 1) {
                    streak_least = size_.least();
                }
                last_added = added;
                if (edges_settled) {
                    most_added = std::max(most_added, added);
                    not_fewer += added > kFewPlaces && 10 * added >= 7 * most_added ? 1 : 0;
                }
                if ((growing > kMaxGrowing && size_.least() < 0.5 * streak_least) ||
                    not_fewer > kMaxNotFewer) {
                    enough_ = true;
                }
                continue;
            }
            fill_progress_phase("conforming_quality");
            improve();
            if (!(worst() > 0.0) && whole_rounds < kMaxRounds) {
                if (size_.count() == before) {
                    refine_flat(out, open);
                }
                if (size_.count() != before) {
                    continue; // where it stayed flat, or what made it undo the repair, is
                              // finer now
                }
            }
            finish(out);
            return out;
        }
        out.unsettled = true;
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
        for (auto& edge : topo_.edges) {
            if (edge.length < kHair * h_ && edge.v0 < merged_.size() &&
                edge.v1 < merged_.size() && edge.v0 != edge.v1) {
                const std::uint32_t a = root(edge.v0), b = root(edge.v1);
                merged_[std::max(a, b)] = std::min(a, b);
                edge.length = 0.0; // not an edge of the mesh any more
            }
        }
    }
    // The vertex that `v` became.
    [[nodiscard]] std::uint32_t root(std::uint32_t v) const {
        while (merged_[v] != v) {
            v = merged_[v];
        }
        return v;
    }

    // A damaged CAD file, or one with bodies that touch, can hold the same corner or the same
    // edge twice, one copy on top of the other. Nodes on both would be as close together at
    // any size, so the two become one.
    void join_doubled_vertices() {
        std::vector<std::uint32_t> along_x(topo_.vertices.size());
        std::iota(along_x.begin(), along_x.end(), 0U);
        const auto at = [&](std::uint32_t v) -> const Vec& {
            return topo_.vertices[v].position;
        };
        std::sort(along_x.begin(), along_x.end(),
                  [&](std::uint32_t a, std::uint32_t b) { return at(a).x() < at(b).x(); });
        const double near = 1e-5 * h_;
        for (std::size_t i = 0; i < along_x.size(); ++i) {
            for (std::size_t j = i + 1;
                 j < along_x.size() && at(along_x[j]).x() - at(along_x[i]).x() <= near; ++j) {
                if ((at(along_x[j]) - at(along_x[i])).norm() <= near) {
                    const std::uint32_t a = root(along_x[i]), b = root(along_x[j]);
                    merged_[std::max(a, b)] = std::min(a, b);
                }
            }
        }
    }
    void join_doubled_edges() {
        std::map<std::pair<std::uint32_t, std::uint32_t>, std::vector<std::uint32_t>> between;
        for (const auto& edge : topo_.edges) {
            if (held(edge)) {
                const std::uint32_t a = root(edge.v0), b = root(edge.v1);
                between[std::minmax(a, b)].push_back(edge.id);
            }
        }
        for (const auto& [ends, edges] : between) {
            for (std::size_t i = 1; i < edges.size(); ++i) {
                for (std::size_t j = 0; j < i; ++j) {
                    if (same_curve(topo_.edges[edges[j]], topo_.edges[edges[i]])) {
                        for (auto& face : topo_.faces) {
                            std::replace(face.edge_ids.begin(), face.edge_ids.end(), edges[i],
                                         edges[j]);
                        }
                        topo_.edges[edges[i]].length = 0.0;
                        break;
                    }
                }
            }
        }
    }
    [[nodiscard]] bool same_curve(const geom::CadEdge& a, const geom::CadEdge& b) const {
        const double near = 1e-5 * a.length;
        return a.length > 0.0 && std::abs(a.length - b.length) <= 1e-3 * a.length &&
               std::all_of(b.samples.begin(), b.samples.end(), [&](const Vec& p) {
                   const auto q = geom::project_point_on_edge(cad_, a.id, p);
                   return q && (q->point - p).norm() <= near;
               });
    }

    // Two bodies joined with a slightly different outline leave a step all along the seam: a
    // face microns wide and as long as the part. Elements that fit in it are microns small,
    // so no layout ever settles. Where the skin goes on in the same direction on both sides,
    // the step is left out: its two outlines become one. A narrow face between two sides that
    // point away from each other is the rim of a thin wall and stays.
    void absorb_ledges() {
        std::vector<int> flat_faces(merged_.size(), 0);
        std::vector<std::vector<std::uint32_t>> faces_at(topo_.edges.size());
        for (const auto& face : topo_.faces) {
            for (const auto e : face.edge_ids) {
                faces_at[e].push_back(face.id);
                if (face.kind == geom::CadSurfaceKind::kPlane) {
                    for (const auto v : {topo_.edges[e].v0, topo_.edges[e].v1}) {
                        if (v < flat_faces.size()) {
                            ++flat_faces[root(v)];
                        }
                    }
                }
            }
        }
        for (std::uint32_t f = 0; f < topo_.faces.size(); ++f) {
            bool cut = false;
            while (cut_tail(f, kHair * h_, faces_at)) {
                cut = true;
            }
            if (cut) {
                drop_if_gone(f, kHair * h_);
            }
        }
        for (std::uint32_t f = 0; f < topo_.faces.size(); ++f) {
            fill_progress_poll(f, topo_.faces.size());
            const double width = ledge_width(f, faces_at);
            if (width > 0.0) {
                absorb(f, width, faces_at, flat_faces);
            }
        }
        for (std::uint32_t f = 0; f < topo_.faces.size(); ++f) {
            const double height = ledge_width(f, faces_at, true);
            if (height > 0.0) {
                draw_ledge(f, height, faces_at);
            }
        }
        size_.ease_done();
    }
    // Where two edges of a step run into each other, the step is as low as nothing. Up to
    // where they are far enough apart they become one edge.
    bool trim_tail(std::uint32_t f, std::vector<std::vector<std::uint32_t>>& faces_at) {
        const auto edges = held_edges(f);
        return std::ranges::any_of(edges, [&](std::uint32_t a) {
            return std::ranges::any_of(edges, [&](std::uint32_t b) {
                return a != b && trim_tail(f, a, b, faces_at);
            });
        });
    }
    bool trim_tail(std::uint32_t f, std::uint32_t a, std::uint32_t b,
                   std::vector<std::vector<std::uint32_t>>& faces_at) {
        const double thin = kLowEnd * h_;
        const auto ends = [&](std::uint32_t e) {
            return std::array{root(topo_.edges[e].v0), root(topo_.edges[e].v1)};
        };
        const auto of_a = ends(a), of_b = ends(b);
        if (of_a[0] == of_a[1] || of_b[0] == of_b[1]) {
            return false;
        }
        for (const std::size_t i : {0U, 1U}) {
            const auto shared = std::ranges::find(of_b, of_a[i]);
            if (shared == of_b.end()) {
                continue;
            }
            const auto& edge = topo_.edges[a];
            const auto n = edge.samples.size();
            double length = 0.0;
            Vec at = i == 0 ? edge.samples.front() : edge.samples.back();
            for (std::size_t k = 1; k < n; ++k) {
                const Vec& next = edge.samples[i == 0 ? k : n - 1 - k];
                if (nearest_on(b, next).distance > thin) {
                    break;
                }
                length += (next - at).norm();
                at = next;
            }
            const OnEdge there = nearest_on(b, at);
            const bool b_from_start = shared == of_b.begin();
            const double b_length =
                b_from_start ? there.along : topo_.edges[b].length - there.along;
            if (length < 10.0 * thin || edge.length - length < 20.0 * thin ||
                b_length < 10.0 * thin || topo_.edges[b].length - b_length < 20.0 * thin) {
                continue;
            }
            const bool keep_a = further_out(at, there.point, b, f, faces_at) <= 0;
            const auto v = static_cast<std::uint32_t>(topo_.vertices.size());
            topo_.vertices.push_back({v, keep_a ? at : there.point});
            merged_.push_back(v);
            const auto cut = [&](std::uint32_t e, double along, bool from_start) {
                split(e, along, v, faces_at);
                return from_start ? e : static_cast<std::uint32_t>(topo_.edges.size() - 1);
            };
            const std::uint32_t tail_a =
                cut(a, i == 0 ? length : topo_.edges[a].length - length, i == 0);
            const std::uint32_t tail_b = cut(b, there.along, b_from_start);
            replace(keep_a ? tail_b : tail_a, keep_a ? tail_a : tail_b, f, thin, faces_at);
            return true;
        }
        return false;
    }
    // Makes the elements beside a step small enough to draw it.
    void draw_ledge(std::uint32_t f, double height,
                    std::vector<std::vector<std::uint32_t>>& faces_at) {
        for (const auto e : held_edges(f)) {
            auto& edge = topo_.edges[e];
            edge = finely(edge);
            const std::uint32_t v = root(edge.v0), w = root(edge.v1);
            if (v != w && edge.length < kLowEnd * h_) { // the step is this low at its end
                merged_[std::max(v, w)] = std::min(v, w);
                edge.length = 0.0;
            }
        }
        while (cut_tail(f, kLowEnd * h_, faces_at)) {
        }
        while (trim_tail(f, faces_at)) {
        }
        drawn_ledges_[f] = height;
        const auto edges = held_edges(f);
        for (const auto e : edges) {
            const auto& s = topo_.edges[e].samples;
            for (std::size_t i = 1; i < s.size(); ++i) {
                const double length = (s[i] - s[i - 1]).norm();
                for (double at = 0.0; at < length;) {
                    const Vec p = s[i - 1] + at / length * (s[i] - s[i - 1]);
                    double here = kInf;
                    for (const auto o : edges) {
                        here = o == e ? here : std::min(here, nearest_on(o, p).distance);
                    }
                    const double size =
                        std::min(h_, kDrawnSides * std::max(here, kLedge * h_));
                    size_.add(p, size);
                    at += 0.5 * size;
                }
            }
        }
        size_.rebuild();
    }
    // Two blocks that touch can have an edge on nearly the same line there, a rounding error
    // apart. The face between them then has a tail as thin as that: its outline runs out along
    // one edge and back along the other. The two become one edge as far as the shorter goes.
    bool cut_tail(std::uint32_t f, double thin,
                  std::vector<std::vector<std::uint32_t>>& faces_at) {
        std::map<std::uint32_t, std::vector<std::uint32_t>> edges_at;
        for (const auto e : held_edges(f)) {
            for (const auto v : {root(topo_.edges[e].v0), root(topo_.edges[e].v1)}) {
                edges_at[v].push_back(e);
            }
        }
        for (const auto& [v, edges] : edges_at) {
            for (const auto a : edges) {
                for (const auto b : edges) {
                    const auto &shorter = topo_.edges[a], &longer = topo_.edges[b];
                    if (a == b || shorter.length > longer.length ||
                        root(shorter.v0) == root(shorter.v1) ||
                        root(longer.v0) == root(longer.v1)) {
                        continue;
                    }
                    double width = 0.0;
                    for (const Vec& p : shorter.samples) {
                        width = std::max(width, nearest_on(b, p).distance);
                        if (width > thin) {
                            break;
                        }
                    }
                    if (width > thin || shorter.length < 9.0 * width) {
                        continue;
                    }
                    const bool from_start = root(longer.v0) == v;
                    const std::uint32_t end =
                        root(root(shorter.v0) == v ? shorter.v1 : shorter.v0);
                    const std::uint32_t far = root(from_start ? longer.v1 : longer.v0);
                    const OnEdge at = nearest_on(b, topo_.vertices[end].position);
                    const double rest = from_start ? longer.length - at.along : at.along;
                    std::uint32_t beside = b;
                    if (end != far && rest <= 3.0 * thin) {
                        merged_[std::max(end, far)] = std::min(end, far);
                    } else if (end != far) {
                        split(b, at.along, end, faces_at);
                        beside = from_start
                                     ? b
                                     : static_cast<std::uint32_t>(topo_.edges.size() - 1);
                    }
                    replace(beside, a, f, width, faces_at);
                    return true;
                }
            }
        }
        return false;
    }
    [[nodiscard]] std::vector<std::uint32_t> held_edges(std::uint32_t f) const {
        std::vector<std::uint32_t> edges;
        for (const auto e : topo_.faces[f].edge_ids) {
            if (held(topo_.edges[e])) {
                edges.push_back(e);
            }
        }
        std::sort(edges.begin(), edges.end());
        edges.erase(std::unique(edges.begin(), edges.end()), edges.end());
        return edges;
    }
    struct OnEdge {
        double distance = kInf, along = 0.0; // `along` is the length from the edge's start
        std::uint32_t edge = kNone;
        Vec point = Vec::Zero();
    };
    [[nodiscard]] OnEdge nearest_on(std::uint32_t e, const Vec& p) const {
        OnEdge best;
        best.edge = e;
        double passed = 0.0;
        const auto& s = topo_.edges[e].samples;
        for (std::size_t i = 1; i < s.size(); ++i) {
            const Vec d = s[i] - s[i - 1];
            const double length = d.norm();
            const double t =
                length > 0.0 ? std::clamp((p - s[i - 1]).dot(d) / (length * length), 0.0, 1.0)
                             : 0.0;
            const Vec q = s[i - 1] + t * d;
            if ((p - q).norm() < best.distance) {
                best.distance = (p - q).norm();
                best.along = passed + t * length;
                best.point = q;
            }
            passed += length;
        }
        return best;
    }
    [[nodiscard]] double ledge_limit(const geom::CadEdge& edge, std::size_t sample) const {
        const double k = sample < edge.kappa_samples.size() ? edge.kappa_samples[sample] : 0.0;
        return k > 0.0 ? std::min(kLedge * h_, kLedgeOnCurve * kMaxTurn / k) : kLedge * h_;
    }
    // The face on the other side of an edge of `f`.
    [[nodiscard]] static std::uint32_t
    beyond(std::uint32_t e, std::uint32_t f,
           const std::vector<std::vector<std::uint32_t>>& faces_at) {
        for (const auto g : faces_at[e]) {
            if (g != f) {
                return g;
            }
        }
        return kNone;
    }
    // Whether `to`, on edge `e` of the step `f`, lies further out of the part than `from`
    // across the step: 1 or -1, or 0 when they are level. The outline further out is the one
    // to keep. Along the inner one the skin would fold inwards, and cells that bridge the fold
    // lie in the part.
    [[nodiscard]] int
    further_out(const Vec& from, const Vec& to, std::uint32_t e, std::uint32_t f,
                const std::vector<std::vector<std::uint32_t>>& faces_at) const {
        const std::uint32_t g = beyond(e, f, faces_at);
        const auto side = g == kNone ? std::nullopt : geom::project_point_on_face(cad_, g, to);
        const double out = side ? side->normal.dot(to - from) : 0.0;
        return std::abs(out) <= 0.2 * (to - from).norm() ? 0 : out > 0.0 ? 1 : -1;
    }
    // Whether a corner of the part would go further than the highest step that is left out.
    // Where steps on two sides of a block meet, it goes along the diagonal.
    [[nodiscard]] bool moves_a_corner(std::uint32_t f, double width) const {
        const auto edges = held_edges(f);
        std::map<std::uint32_t, Vec> to; // where the corners of the step go
        for (const auto e : edges) {
            for (const auto corner : {topo_.edges[e].v0, topo_.edges[e].v1}) {
                OnEdge other;
                for (const auto o : edges) {
                    if (root(topo_.edges[o].v0) != root(corner) &&
                        root(topo_.edges[o].v1) != root(corner)) {
                        const OnEdge at = nearest_on(o, topo_.vertices[corner].position);
                        other = at.distance < other.distance ? at : other;
                    }
                }
                if (other.distance <= 1.5 * width) {
                    to.try_emplace(root(corner), other.point);
                }
            }
        }
        for (std::uint32_t v = 0; v < merged_.size() && !to.empty(); ++v) {
            const auto it = to.find(root(v));
            if (it != to.end() &&
                (topo_.vertices[v].position - it->second).norm() > 1.001 * kLedge * h_) {
                return true;
            }
        }
        return false;
    }
    // The width of face `f` when it is a step to leave out, or one to draw, else 0.
    [[nodiscard]] double ledge_width(std::uint32_t f,
                                     const std::vector<std::vector<std::uint32_t>>& faces_at,
                                     bool draw = false) const {
        const auto edges = held_edges(f);
        if (edges.size() < 2) {
            return 0.0;
        }
        double around = 0.0;
        for (const auto e : edges) {
            around += topo_.edges[e].length;
        }
        if (2.0 * topo_.faces[f].area > (draw ? kHighLedge : kLedge) * h_ * around) {
            return 0.0; // too wide on average, which settles nearly every face
        }
        struct Across {
            std::uint32_t edge = kNone;
            Vec from = Vec::Zero();
            OnEdge to;
        };
        std::vector<Across> looks; // the direction is looked at in a few places
        double width = 0.0, longest = 0.0;
        bool tiny = true;
        for (const auto e : edges) {
            const auto& s = topo_.edges[e].samples;
            longest = std::max(longest, topo_.edges[e].length);
            for (std::size_t i = 0; i < s.size(); ++i) {
                OnEdge other;
                for (const auto o : edges) {
                    if (o != e) {
                        const OnEdge at = nearest_on(o, s[i]);
                        other = at.distance < other.distance ? at : other;
                    }
                }
                const double limit = draw ? kHighLedge * h_ : ledge_limit(topo_.edges[e], i);
                if (other.distance > limit) {
                    return 0.0;
                }
                tiny = tiny && other.distance <= kTinyPatch * limit;
                width = std::max(width, other.distance);
                if ((4 * i) % s.size() < 4 && i != 0) {
                    looks.push_back({e, s[i], other});
                }
            }
        }
        if (!draw && moves_a_corner(f, width)) {
            return 0.0;
        }
        // A step is left out for its length: elements as small as it is high would run all
        // along it. A short one costs few, such as the rim of a post that breaks through a
        // wall, or it is a wall of its own, such as the side of a letter.
        if (longest < kLedgeLong * width && !tiny) {
            return 0.0;
        }
        // A step that goes on in the direction of one side only moves the sharp edge at its
        // other side a little.
        const auto goes_on = [&](std::uint32_t g, const Vec& p) {
            const auto step = geom::project_point_on_face(cad_, f, p);
            const auto side = geom::project_point_on_face(cad_, g, p);
            return step && side && step->normal.dot(side->normal) > kSeam;
        };
        for (const auto& [e, from, to] : looks) {
            if (topo_.edges[e].length < kLedgeSlender * width ||
                topo_.edges[to.edge].length < kLedgeSlender * width) {
                continue; // an end of the step
            }
            const std::uint32_t here = beyond(e, f, faces_at),
                                there = beyond(to.edge, f, faces_at);
            if (here == kNone || there == kNone) {
                return 0.0;
            }
            const auto a = geom::project_point_on_face(cad_, here, from);
            const auto b = geom::project_point_on_face(cad_, there, to.point);
            if (!a || !b ||
                (a->normal.dot(b->normal) < 0.7 && !goes_on(here, from) &&
                 !goes_on(there, to.point))) {
                return 0.0;
            }
        }
        return width;
    }
    void absorb(std::uint32_t f, double width,
                std::vector<std::vector<std::uint32_t>>& faces_at,
                const std::vector<int>& flat_faces) {
        // Every corner of the step meets a corner of the opposite outline, or divides an edge
        // there.
        std::vector<std::uint32_t> corners;
        for (const auto e : held_edges(f)) {
            corners.push_back(topo_.edges[e].v0);
            corners.push_back(topo_.edges[e].v1);
        }
        std::sort(corners.begin(), corners.end());
        corners.erase(std::unique(corners.begin(), corners.end()), corners.end());
        for (const auto corner : corners) {
            const std::uint32_t v = root(corner);
            OnEdge other;
            for (const auto e : held_edges(f)) {
                if (root(topo_.edges[e].v0) != v && root(topo_.edges[e].v1) != v) {
                    const OnEdge at = nearest_on(e, topo_.vertices[corner].position);
                    other = at.distance < other.distance ? at : other;
                }
            }
            if (other.distance > 1.5 * width) {
                continue;
            }
            const auto& edge = topo_.edges[other.edge];
            const double end = std::min(other.along, edge.length - other.along);
            const int out =
                further_out(topo_.vertices[v].position, other.point, other.edge, f, faces_at);
            if (end > 3.0 * width) {
                if (out > 0) {
                    topo_.vertices[v].position = other.point;
                }
                split(other.edge, other.along, v, faces_at);
                continue;
            }
            const std::uint32_t w = root(2.0 * other.along < edge.length ? edge.v0 : edge.v1);
            // Of two level corners, the one of more flat faces stays where it is.
            const bool keep_v = out != 0 ? out < 0
                                : flat_faces[v] != flat_faces[w]
                                    ? flat_faces[v] > flat_faces[w]
                                    : v < w;
            merged_[keep_v ? w : v] = keep_v ? v : w;
        }
        // The two outlines now run between the same corners. One of each pair stays.
        for (const auto e : held_edges(f)) {
            auto& edge = topo_.edges[e];
            if (root(edge.v0) == root(edge.v1) && edge.length <= 6.0 * width) {
                edge.length = 0.0;
            }
        }
        const auto flat = [&](std::uint32_t e) {
            int count = 0;
            for (const auto g : faces_at[e]) {
                count += g != f && topo_.faces[g].kind == geom::CadSurfaceKind::kPlane ? 1 : 0;
            }
            return count;
        };
        const auto edges = held_edges(f);
        for (std::size_t i = 0; i < edges.size(); ++i) {
            for (std::size_t j = i + 1; j < edges.size(); ++j) {
                auto &a = topo_.edges[edges[i]], &b = topo_.edges[edges[j]];
                if (a.length == 0.0 || b.length == 0.0 ||
                    std::minmax(root(a.v0), root(a.v1)) !=
                        std::minmax(root(b.v0), root(b.v1)) ||
                    nearest_on(b.id, a.samples[a.samples.size() / 2]).distance > 1.5 * width) {
                    continue;
                }
                const Vec& from = a.samples[a.samples.size() / 2];
                const int out =
                    further_out(from, nearest_on(b.id, from).point, b.id, f, faces_at);
                const bool keep_a = out != 0 ? out < 0 : flat(a.id) >= flat(b.id);
                replace(keep_a ? b.id : a.id, keep_a ? a.id : b.id, f, width, faces_at);
            }
        }
        drop_if_gone(f, width);
    }
    // A face without an edge left, `width` across, is not a face of the mesh any more.
    void drop_if_gone(std::uint32_t f, double width) {
        auto& face = topo_.faces[f];
        face.edge_ids = held_edges(f);
        if (face.edge_ids.empty()) {
            face.area = 0.0;
            face.samples.clear();
            face.kappa_samples.clear();
            left_out_.push_back({f, width, width / kLedge});
        }
    }
    // Edge `gone` is drawn along edge `kept` from now on, and face `f` lies between them no
    // more.
    void replace(std::uint32_t gone, std::uint32_t kept, std::uint32_t f, double width,
                 std::vector<std::vector<std::uint32_t>>& faces_at) {
        const double strip = width * topo_.edges[gone].length;
        const auto& path = topo_.edges[kept].samples;
        for (std::size_t i = 1; i < path.size(); ++i) {
            size_.ease(path[i - 1], path[i], width);
        }
        moved_volume_ += strip * h_;
        lift_[kept] = std::max(lift_[kept], lift_[gone] + width);
        for (const auto g : faces_at[gone]) {
            auto& ids = topo_.faces[g].edge_ids;
            std::replace(ids.begin(), ids.end(), gone, kept);
            faces_at[kept].push_back(g);
        }
        std::erase(topo_.faces[f].edge_ids, kept);
        std::erase(faces_at[kept], f);
        for (const auto g : faces_at[kept]) {
            skew_[g] += strip;
        }
        faces_at[gone].clear();
        topo_.edges[gone].length = 0.0;
    }
    // Divides an edge at a length from its start, at vertex `v`.
    void split(std::uint32_t e, double along, std::uint32_t v,
               std::vector<std::vector<std::uint32_t>>& faces_at) {
        geom::CadEdge first = topo_.edges[e], second = first;
        second.id = static_cast<std::uint32_t>(topo_.edges.size());
        double passed = 0.0;
        std::size_t cut = 1;
        for (; cut + 1 < first.samples.size(); ++cut) {
            const double length = (first.samples[cut] - first.samples[cut - 1]).norm();
            if (passed + length >= along) {
                break;
            }
            passed += length;
        }
        const auto at = static_cast<std::ptrdiff_t>(cut);
        const Vec p = topo_.vertices[v].position;
        first.samples.erase(first.samples.begin() + at, first.samples.end());
        first.samples.push_back(p);
        second.samples.erase(second.samples.begin(), second.samples.begin() + at);
        second.samples.insert(second.samples.begin(), p);
        if (first.kappa_samples.size() >= cut + 1) {
            const double k = first.kappa_samples[cut];
            first.kappa_samples.erase(first.kappa_samples.begin() + at,
                                      first.kappa_samples.end());
            first.kappa_samples.push_back(k);
            second.kappa_samples.erase(second.kappa_samples.begin(),
                                       second.kappa_samples.begin() + at);
            second.kappa_samples.insert(second.kappa_samples.begin(), k);
        }
        second.length = first.length - along;
        first.length = along;
        first.v1 = second.v0 = v;
        const auto faces = faces_at[e];
        for (const auto g : faces) {
            topo_.faces[g].edge_ids.push_back(second.id);
        }
        edge_cad_.push_back(edge_cad_[e]);
        lift_.push_back(lift_[e]);
        topo_.edges[e] = std::move(first);
        topo_.edges.push_back(std::move(second));
        faces_at.push_back(faces);
    }

    // Renumbers the vertices that are left.
    void drop_merged_vertices() {
        const auto& to = merged_;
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
        next_faces_.resize(topo_.faces.size());
        for (const auto& edge : topo_.edges) {
            const auto& faces = edge_faces_[edge.id];
            for (const auto f : faces) {
                for (const auto g : faces) {
                    if (g != f && held(edge)) {
                        next_faces_[f].push_back(g);
                    }
                }
            }
        }
        for (auto& faces : next_faces_) {
            std::ranges::sort(faces);
        }
        for (auto& faces : vertex_faces_) {
            std::sort(faces.begin(), faces.end());
            faces.erase(std::unique(faces.begin(), faces.end()), faces.end());
        }
    }
    // Where two edges of a face leave a corner the same way, the face is thin far along them.
    // Nodes that lie opposite each other there need more samples than the edges come with.
    void sample_cusps() {
        std::vector<char> thin(topo_.edges.size(), 0);
        for (std::uint32_t v = 0; v < vertex_edges_.size(); ++v) {
            const auto way = [&](std::uint32_t e) {
                return way_from(topo_.edges[e], topo_.edges[e].v0 == v);
            };
            for (const auto e : vertex_edges_[v]) {
                for (const auto o : vertex_edges_[v]) {
                    if (o < e && way(e).dot(way(o)) > 0.9 &&
                        std::ranges::any_of(edge_faces_[e], [&](std::uint32_t f) {
                            return std::ranges::binary_search(edge_faces_[o], f);
                        })) {
                        thin[e] = thin[o] = 1;
                    }
                }
            }
        }
        for (std::uint32_t e = 0; e < thin.size(); ++e) {
            if (thin[e] != 0) {
                topo_.edges[e] = finely(topo_.edges[e]);
            }
        }
    }
    // Every real edge is a chain of element sides. The seam of a closed surface is not one.
    static bool held(const geom::CadEdge& edge) {
        return edge.feature != geom::CadEdgeFeature::kSeam && edge.length > 0.0 &&
               edge.samples.size() >= 2;
    }
    [[nodiscard]] std::span<const std::uint32_t> faces_of(std::uint32_t i) const {
        const Point& p = points_[i];
        switch (p.kind) {
        case BoundarySupportKind::kCadVertex:
            return vertex_faces_[p.id];
        case BoundarySupportKind::kCadEdge:
            return edge_faces_[p.id];
        case BoundarySupportKind::kCadFace:
            return {&p.id, 1};
        case BoundarySupportKind::kUnknown:
            break;
        }
        return {};
    }
    template <std::size_t N>
    [[nodiscard]] std::uint32_t common_face(const std::array<std::uint32_t, N>& nodes) const {
        const auto first = faces_of(nodes[0]);
        std::vector<std::uint32_t> common(first.begin(), first.end());
        for (std::size_t i = 1; i < N && !common.empty(); ++i) {
            const auto other = faces_of(nodes[i]);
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

    // Faces that run into each other at no angle or a small one: a round bar that lies on a
    // wall, a lip that thins to nothing, a post that breaks through a wall. Near their common
    // edge the gap is a sliver of any element, so the nodes of one would lie in the balls of
    // the other's facets at every size. Such faces take over each other's nodes there. Those
    // of a lower number are laid first.
    void find_touching_faces() {
        touching_faces_.assign(topo_.faces.size(), {});
        for (const auto& edge : topo_.edges) {
            if (!held(edge)) {
                continue;
            }
            const std::size_t last = edge.samples.size() - 1;
            // Where they open towards an end of the edge, nodes that face each other there are
            // too far apart to help, and do harm next to those that do not.
            const auto narrow = [&](std::uint32_t f, std::uint32_t g) {
                const auto meet = [&](std::size_t i, double limit) {
                    const auto p = geom::project_point_on_face(cad_, f, edge.samples[i]),
                               q = geom::project_point_on_face(cad_, g, edge.samples[i]);
                    return p && q && !p->normal.isZero() && !q->normal.isZero() &&
                           p->normal.normalized().dot(q->normal.normalized()) < -limit;
                };
                if (meet(last / 2, kTangent)) {
                    return true;
                }
                for (std::size_t k = 1; k < 8; ++k) {
                    if (!meet(k * last / 8, kNarrow)) {
                        return false;
                    }
                }
                return true;
            };
            for (const auto f : edge_faces_[edge.id]) {
                for (const auto g : edge_faces_[edge.id]) {
                    if (f != g && narrow(f, g)) {
                        touching_faces_[f].push_back(g);
                    }
                }
            }
        }
        apart_.clear();
        const auto close = close_faces();
        for (const auto& [f, g] : close) {
            touching_faces_[f].push_back(g);
            touching_faces_[g].push_back(f);
            apart_.insert(pair_key(f, g));
        }
        layer_.assign(topo_.faces.size(), 0);
        for (std::uint32_t f = 0; f < topo_.faces.size(); ++f) {
            auto& others = touching_faces_[f];
            std::sort(others.begin(), others.end());
            others.erase(std::unique(others.begin(), others.end()), others.end());
            for (const auto g : others) {
                layer_[f] = g < f ? std::max(layer_[f], layer_[g] + 1) : layer_[f];
            }
        }
        // The rims of two such faces may run side by side where they end.
        facing_.assign(topo_.edges.size(), {});
        for (std::uint32_t f = 0; f < topo_.faces.size(); ++f) {
            for (const auto g : touching_faces_[f]) {
                for (const auto e : held_edges(f)) {
                    for (const auto o : held_edges(g)) {
                        const auto &a = topo_.edges[e], &b = topo_.edges[o];
                        if (o < e && a.v0 != b.v0 && a.v0 != b.v1 && a.v1 != b.v0 &&
                            a.v1 != b.v1) {
                            facing_[e].push_back(o);
                        }
                    }
                }
            }
        }
        side_by_side_.assign(topo_.edges.size(), {});
        const auto pair_up = [&](std::uint32_t e, std::uint32_t o) {
            if (const auto spots = side_by_side(e, o)) {
                side_by_side_[e].push_back({o, (*spots)[0], (*spots)[1]});
                side_by_side_[o].push_back({e, (*spots)[1], (*spots)[0]});
            }
        };
        for (const auto& [f, height] : drawn_ledges_) {
            const auto edges = held_edges(f);
            for (const auto e : edges) {
                for (const auto o : edges) {
                    if (o < e && std::min(topo_.edges[e].length, topo_.edges[o].length) >
                                     kLedgeSlender * height) {
                        pair_up(e, o);
                    }
                }
            }
        }
        for (const auto& [f, g] : close) {
            for (const auto e : held_edges(f)) {
                for (const auto o : held_edges(g)) {
                    if (e != o) {
                        pair_up(e, o);
                    }
                }
            }
        }
    }
    // Faces that come close to each other without a common edge: a bore just under a face, or
    // two bores side by side. One of the two is curved; two flat faces are as close all over.
    [[nodiscard]] std::vector<std::array<std::uint32_t, 2>> close_faces() const {
        const double most = kClose * h_;
        std::vector<Eigen::AlignedBox3d> boxes(topo_.faces.size());
        std::vector<std::vector<Vec>> spots(topo_.faces.size());
        std::vector<std::vector<std::uint32_t>> rims(topo_.faces.size());
        for (std::uint32_t f = 0; f < topo_.faces.size(); ++f) {
            spots[f] = topo_.faces[f].samples;
            rims[f] = held_edges(f);
            for (const auto e : rims[f]) {
                const auto& along = topo_.edges[e].samples;
                spots[f].insert(spots[f].end(), along.begin(), along.end());
            }
            for (const Vec& p : spots[f]) {
                boxes[f].extend(p);
            }
        }
        std::vector<std::array<std::uint32_t, 2>> close;
        for (std::uint32_t g = 0; g < topo_.faces.size(); ++g) {
            for (std::uint32_t f = 0; f < g; ++f) {
                if (boxes[f].isEmpty() || boxes[g].isEmpty() ||
                    boxes[f].exteriorDistance(boxes[g]) > most ||
                    (topo_.faces[f].kind == geom::CadSurfaceKind::kPlane &&
                     topo_.faces[g].kind == geom::CadSurfaceKind::kPlane) ||
                    std::ranges::any_of(rims[f], [&](std::uint32_t e) {
                        return std::ranges::count(rims[g], e) > 0;
                    })) {
                    continue;
                }
                double least = kInf;
                Vec at = Vec::Zero();
                for (const Vec& p : spots[f]) {
                    for (const Vec& q : spots[g]) {
                        if ((p - q).squaredNorm() < least) {
                            least = (p - q).squaredNorm();
                            at = p;
                        }
                    }
                }
                // From the closest two samples towards the closest spot. Across a gap that is
                // almost a parabola, whose lowest point three gaps give.
                struct Gap {
                    geom::ProjectResult here, there;
                    double width = 0.0;
                };
                const auto gap_at = [&](const Vec& p) -> std::optional<Gap> {
                    const auto there = geom::project_point_on_face(cad_, g, p);
                    const auto here = there
                                          ? geom::project_point_on_face(cad_, f, there->point)
                                          : std::nullopt;
                    if (!here) {
                        return std::nullopt;
                    }
                    return Gap{*here, *there, (here->point - there->point).norm()};
                };
                auto gap = gap_at(at);
                for (int pass = 0; pass < 8 && gap; ++pass) {
                    const Vec way = gap->here.point - at;
                    if (way.norm() < 1e-6 * most) {
                        break;
                    }
                    const Vec step = 0.2 * most * way.normalized();
                    const auto next = gap_at(at + step), last = gap_at(at + 2.0 * step);
                    const double bend =
                        next && last ? gap->width - 2.0 * next->width + last->width : 0.0;
                    at = gap->here.point;
                    if (bend > 0.0) {
                        const double steps =
                            0.5 * (3.0 * gap->width - 4.0 * next->width + last->width) / bend;
                        at += std::clamp(steps, 0.0, 20.0) * step;
                    }
                    gap = gap_at(at);
                }
                // Where they touch, a node beside another one would be on top of it.
                if (gap && gap->width > 1e-6 * h_ && gap->width < most &&
                    gap->here.normal.normalized().dot(gap->there.normal.normalized()) <
                        -kFacing) {
                    close.push_back({f, g});
                }
            }
        }
        return close;
    }
    // The closest spots of two edges that run the same way there, a small gap apart.
    [[nodiscard]] std::optional<std::array<Vec, 2>> side_by_side(std::uint32_t e,
                                                                 std::uint32_t o) const {
        const auto& s = topo_.edges[e].samples;
        double least = kInf;
        std::size_t at = 0;
        for (std::size_t i = 1; i < s.size(); ++i) {
            const OnEdge here = nearest_on(o, s[i]), before = nearest_on(o, s[i - 1]);
            const double gap = std::min(here.distance, before.distance);
            if (gap < std::min(least, kClose * h_) &&
                std::abs((here.point - before.point)
                             .normalized()
                             .dot((s[i] - s[i - 1]).normalized())) > 0.9) {
                least = gap;
                at = here.distance < before.distance ? i : i - 1;
            }
        }
        if (least == kInf) {
            return std::nullopt;
        }
        // Between the samples beside that one, by golden section.
        const auto spots = [&](double d) -> std::optional<std::array<Vec, 2>> {
            const auto i = static_cast<std::size_t>(d);
            const Vec p = i + 1 < s.size()
                              ? Vec(s[i] + (d - static_cast<double>(i)) * (s[i + 1] - s[i]))
                              : s[i];
            const auto a = geom::project_point_on_edge(cad_, edge_cad_[e], p);
            const auto b =
                a ? geom::project_point_on_edge(cad_, edge_cad_[o], a->point) : std::nullopt;
            return b ? std::optional(std::array<Vec, 2>{a->point, b->point}) : std::nullopt;
        };
        const auto gap = [&](double d) {
            const auto both = spots(d);
            return both ? ((*both)[0] - (*both)[1]).norm() : kInf;
        };
        double lo = at > 0 ? static_cast<double>(at) - 1.0 : 0.0;
        double hi = static_cast<double>(std::min(at + 1, s.size() - 1));
        constexpr double kGolden = 0.6180339887498949;
        for (int pass = 0; pass < 32; ++pass) {
            const double a = hi - kGolden * (hi - lo), b = lo + kGolden * (hi - lo);
            (gap(a) < gap(b) ? hi : lo) = gap(a) < gap(b) ? b : a;
        }
        return spots(0.5 * (lo + hi));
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
                    s = std::min(s,
                                 std::max(kMaxTurn / edge.kappa_samples[i], kLeastSide * h_));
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
                    size_.add(face.samples[i], std::max(kMaxTurn / k, kLeastSide * h_));
                }
            }
        }
    }

    // Calls work(i) for every i, on several threads. The work writes only to its own item, so
    // the result does not depend on their number. What it throws is thrown here.
    template <class Work> static void in_parallel(std::size_t n, int chunk, const Work& work) {
        std::exception_ptr failed;
        std::atomic<bool> stop{false};
#pragma omp parallel for schedule(dynamic, chunk)
        for (std::ptrdiff_t i = 0; i < static_cast<std::ptrdiff_t>(n); ++i) {
            if (stop) {
                continue;
            }
            try {
                work(static_cast<std::size_t>(i));
            } catch (...) {
#pragma omp critical(conforming_fill_failed)
                failed = std::current_exception();
                stop = true;
            }
        }
        if (failed) {
            std::rethrow_exception(failed);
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
        chains_.assign(topo_.edges.size(), {});
        for (const auto& edge : topo_.edges) {
            if (held(edge)) {
                chain(edge, first[edge.v0], first[edge.v1]);
            }
        }
        check_edges(open);
    }
    // The way an edge leaves one of its vertices.
    [[nodiscard]] static Vec way_from(const geom::CadEdge& edge, bool start) {
        const auto& s = edge.samples;
        return (start ? s[1] - s[0] : s[s.size() - 2] - s.back()).normalized();
    }
    // The nodes of an edge laid before that leaves this end of `edge` the same way, outward
    // from there. What lies between two such edges is a sliver of any element, so this one
    // takes nodes beside them.
    [[nodiscard]] std::vector<std::uint32_t> beside(const geom::CadEdge& edge,
                                                    bool start) const {
        const std::uint32_t v = start ? edge.v0 : edge.v1;
        const Vec way = way_from(edge, start);
        for (const auto e : vertex_edges_[v]) {
            const auto& other = topo_.edges[e];
            auto nodes = e < edge.id ? chains_[e] : std::vector<std::uint32_t>{};
            if (nodes.size() < 3 || other.v0 == other.v1) {
                continue;
            }
            if (way_from(other, other.v0 == v).dot(way) > kSameWay) {
                if (other.v0 != v) {
                    std::reverse(nodes.begin(), nodes.end());
                }
                return {nodes.begin() + 1, nodes.end() - 1};
            }
        }
        const Vec& at = points_[v].p;
        for (const auto e : facing_[edge.id]) {
            const auto& other = topo_.edges[e];
            auto nodes = chains_[e];
            if (nodes.size() < 3 || other.v0 == other.v1) {
                continue;
            }
            const bool ahead =
                (points_[other.v0].p - at).norm() < (points_[other.v1].p - at).norm();
            if (!ahead) {
                std::reverse(nodes.begin(), nodes.end());
            }
            if ((points_[nodes.front()].p - at).norm() < kMatched * size_(at) &&
                way_from(other, ahead).dot(way) > kSameWay) {
                return {nodes.begin() + 1, nodes.end() - 1};
            }
        }
        return {};
    }
    // Two edges leave this vertex less than about 65 degrees apart.
    [[nodiscard]] bool narrow(std::uint32_t v) const {
        std::vector<Vec> ways;
        for (const auto e : vertex_edges_[v]) {
            if (topo_.edges[e].v0 == v) {
                ways.push_back(way_from(topo_.edges[e], true));
            }
            if (topo_.edges[e].v1 == v) {
                ways.push_back(way_from(topo_.edges[e], false));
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
    struct Beside {
        std::uint32_t edge;
        Vec here, there; // the closest spots, on this edge and on the other
    };
    // Goes outwards along an edge that is laid, from the node next to the closest spot, and
    // marks a place opposite each node. A side between two nodes of one edge exists when no
    // node of the other lies in its ball: seen from a node, the one opposite has to be at a
    // right angle or more to the one before that. So it goes where both angles are the same.
    template <class Where, class Nearest, class Clear>
    void copy_nodes(const std::vector<std::uint32_t>& laid, const Beside& beside, bool closed,
                    double total, const Where& where, const Nearest& nearest,
                    const Clear& clear, std::vector<double>& marks) const {
        if (laid.size() < 2) {
            return; // laid later, beside this one
        }
        const auto n = static_cast<std::ptrdiff_t>(laid.size()) - 1; // sides
        const bool ring = laid.front() == laid.back();
        const auto node = [&](std::ptrdiff_t i) -> const Vec& {
            return points_[laid[static_cast<std::size_t>(ring ? (i % n + n) % n : i)]].p;
        };
        std::ptrdiff_t middle = 0;
        for (std::ptrdiff_t i = 1; i <= n; ++i) {
            if ((node(i) - beside.there).norm() < (node(middle) - beside.there).norm()) {
                middle = i;
            }
        }
        // A node that is there already, or a new one; none too close to an end.
        const auto settle = [&](double d, double size) -> std::optional<double> {
            for (const double m : marks) {
                if (std::abs(m - d) < 0.3 * size) {
                    return m;
                }
            }
            for (const double e : {0.0, total}) {
                if (std::abs(e - d) < 0.3 * size) {
                    return e;
                }
            }
            if (!clear(d, 0.5 * size, 0.3 * size)) {
                return std::nullopt;
            }
            marks.push_back(d);
            return d;
        };
        const auto [least, foot] = nearest(node(middle));
        const double size = size_(node(middle));
        const auto start = least < kSideBySide * size ? settle(foot, size) : std::nullopt;
        if (!start) {
            return;
        }
        for (const std::ptrdiff_t way : {1, -1}) {
            Vec p_before = node(middle), q_before = where(*start);
            for (std::ptrdiff_t k = 1; k < n || (!ring && k == n); ++k) {
                const std::ptrdiff_t i = middle + way * k;
                if (!ring && (i < 0 || i > n)) {
                    break;
                }
                const Vec p = node(i);
                const auto [gap, d] = nearest(p);
                const double s = size_(p), reach = 0.5 * (p - p_before).norm();
                if (gap > kSideBySide * s) {
                    break;
                }
                const auto at = [&](double u) {
                    return closed ? u - total * std::floor(u / total)
                                  : std::clamp(u, 0.0, total);
                };
                const double out = (where(at(d + 0.1 * reach)) - where(at(d - 0.1 * reach)))
                                               .dot(p - p_before) > 0.0
                                       ? 1.0
                                       : -1.0;
                double near = -reach, far = reach;
                for (int halving = 0; halving < 20; ++halving) {
                    const double mid = 0.5 * (near + far);
                    const Vec q = where(at(d + out * mid));
                    const double here = (q_before - p).normalized().dot(q - p),
                                 there = (p_before - q).normalized().dot(p - q);
                    (here > there ? near : far) = mid;
                }
                const auto settled = settle(at(d + out * near), s);
                if (!settled) {
                    break;
                }
                p_before = p;
                q_before = where(*settled);
            }
        }
    }
    // The samples of an edge with more between them. Along the sides between the few there are
    // of a circle, a spot can be half a degree off.
    [[nodiscard]] geom::CadEdge finely(const geom::CadEdge& edge) const {
        constexpr int kParts = 16;
        geom::CadEdge fine = edge;
        const bool bends = edge.kappa_samples.size() == edge.samples.size();
        fine.samples.resize(1);
        fine.kappa_samples.resize(bends ? 1 : 0);
        for (std::size_t i = 1; i < edge.samples.size(); ++i) {
            const Vec &a = edge.samples[i - 1], &b = edge.samples[i];
            for (int k = 1; k <= kParts; ++k) {
                const Vec p = a + k * (b - a) / kParts;
                const auto q = k < kParts
                                   ? geom::project_point_on_edge(cad_, edge_cad_[edge.id], p)
                                   : std::nullopt;
                fine.samples.push_back(q ? q->point : p);
                if (bends) {
                    fine.kappa_samples.push_back(
                        edge.kappa_samples[2 * k < kParts ? i - 1 : i]);
                }
            }
        }
        fine.length = 0.0;
        for (std::size_t i = 1; i < fine.samples.size(); ++i) {
            fine.length += (fine.samples[i] - fine.samples[i - 1]).norm();
        }
        return fine;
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
        double from = first, to = total - last;
        const auto nearest = [&](const Vec& p) {
            double gap = kInf, d = 0.0;
            for (std::size_t k = 1; k < s.size(); ++k) {
                const Vec side = s[k] - s[k - 1];
                const double u =
                    std::clamp((p - s[k - 1]).dot(side) / side.squaredNorm(), 0.0, 1.0);
                const double off = (p - s[k - 1] - u * side).norm();
                if (off < gap) {
                    gap = off;
                    d = at[k - 1] + u * side.norm();
                }
            }
            return std::pair(gap, d);
        };
        for (const bool start : {true, false}) {
            for (const auto i : closed ? std::vector<std::uint32_t>{} : beside(edge, start)) {
                const auto [gap, d] = nearest(points_[i].p);
                const double size = size_(points_[i].p);
                double& end = start ? from : to;
                if (gap > kMatched * size || (start ? to - d : d - from) < 0.5 * size) {
                    break;
                }
                if (start ? d > end + 0.3 * size : d < end - 0.3 * size) {
                    if (end > 0.0 && end < total) {
                        stops.push_back(end);
                    }
                    end = d;
                }
            }
        }
        // Nodes beside those of an edge that comes close in the middle of this one. First the
        // nodes that stay where they are, the ends of all such edges, and the closest spots.
        std::vector<double> marks;
        const double begin = closed ? 0.0 : from, end = closed ? total : to;
        const auto clear = [&](double d, double ends, double others) {
            return d - begin > ends && end - d > ends &&
                   std::ranges::none_of(marks,
                                        [&](double m) { return std::abs(m - d) < others; });
        };
        for (const auto& other : side_by_side_[edge.id]) {
            for (const auto v : {topo_.edges[other.edge].v0, topo_.edges[other.edge].v1}) {
                const auto [gap, d] = nearest(points_[v].p);
                const double size = size_(points_[v].p);
                if (gap < kSideBySide * size && clear(d, 0.5 * size, 0.3 * size)) {
                    marks.push_back(d);
                }
            }
        }
        for (const auto& other : side_by_side_[edge.id]) {
            const double d = nearest(other.here).second, size = size_(other.here);
            if (clear(d, 0.5 * size, 0.5 * size)) {
                marks.push_back(d);
            }
        }
        for (const auto& other : side_by_side_[edge.id]) {
            copy_nodes(chains_[other.edge], other, closed, total, where, nearest, clear,
                       marks);
        }
        if (closed && !marks.empty()) {
            from = 0.0;
            to = total;
        }
        if (from > 0.0 && to < total && std::abs(to - from) <= 0.02 * total &&
            total > 1.3 * size_(where(0.5 * total))) {
            stops.push_back(0.5 * (from + to));
        } else if (to - from > 0.02 * total) {
            if (from > 0.0) {
                stops.push_back(from);
            }
            if (to < total) {
                stops.push_back(to);
            }
            std::sort(marks.begin(), marks.end());
            stops.insert(stops.end(), marks.begin(), marks.end());
            marks.insert(marks.begin(), from);
            marks.push_back(to);
            // Nodes at equal steps of length over size.
            constexpr int kSteps = 256;
            for (std::size_t m = 1; m < marks.size(); ++m) {
                std::vector<double> sum(kSteps + 1, 0.0);
                const double start = marks[m - 1], step = (marks[m] - start) / kSteps;
                for (int i = 0; i < kSteps; ++i) {
                    sum[static_cast<std::size_t>(i) + 1] =
                        sum[static_cast<std::size_t>(i)] +
                        step / size_(where(start + (i + 0.5) * step));
                }
                // Nodes copied from the other edge keep its steps.
                const bool between = m > 1 && m + 1 < marks.size();
                const int parts =
                    std::max(closed && marks.size() == 2 ? 5 : 1,
                             static_cast<int>(std::ceil(sum.back() - (between ? 0.6 : 0.3))));
                for (int k = 1, i = 0; k < parts; ++k) {
                    const double want = sum.back() * k / parts;
                    while (sum[static_cast<std::size_t>(i) + 1] < want) {
                        ++i;
                    }
                    const double lo = sum[static_cast<std::size_t>(i)];
                    const double hi = sum[static_cast<std::size_t>(i) + 1];
                    stops.push_back(start + step * (i + (want - lo) / (hi - lo)));
                }
            }
        }
        std::sort(stops.begin(), stops.end());
        std::uint32_t before = edge.v0;
        chains_[edge.id].push_back(before);
        for (std::size_t k = 1; k < stops.size(); ++k) {
            std::uint32_t next = edge.v1;
            if (k + 1 < stops.size()) {
                Vec p = where(stops[k]);
                if (const auto exact =
                        geom::project_point_on_edge(cad_, edge_cad_[edge.id], p)) {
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
            chains_[edge.id].push_back(next);
            before = next;
        }
    }
    // Asks for smaller elements at `p`, beside a side of this length. False where that would
    // go on without an end: the place is then left open.
    bool lower(const Vec& p, double length) {
        const double size = kShrink * std::min(length, size_(p));
        if (enough_ || size < std::max(kLeaveOpen * (*started_)(p), kLeastSide * h_)) {
            left_open_.push_back({p, length});
            open_area_ += length * length;
            return false;
        }
        size_.add(p, size);
        return true;
    }
    // A segment is an element side when some ball through its two ends has no other node
    // inside. The centre of such a ball lies in the plane halfway between them, and every
    // other node rules out one side of a line there.
    [[nodiscard]] bool has_empty_ball(const BoxTree& tree, const Segment& s, const Vec& mid,
                                      double r) const {
        const Vec along = (points_[s.b].p - points_[s.a].p) / (2.0 * r);
        const Vec u = along.unitOrthogonal(), v = along.cross(u);
        struct Line {
            Eigen::Vector2d way; // the centre x keeps way . x <= most
            double most;
        };
        std::vector<Line> lines;
        tree.walk(
            [&](const Eigen::AlignedBox3d& box) {
                return box.exteriorDistance(mid) < 2.5 * r;
            },
            [&](std::uint32_t i) {
                const Vec d = points_[i].p - mid;
                if (i == s.a || i == s.b || d.norm() >= 2.5 * r) {
                    return;
                }
                const Eigen::Vector2d way(d.dot(u), d.dot(v));
                const double most = 0.5 * (d.squaredNorm() - 0.98 * r * r);
                lines.push_back({way / r, most / (r * r)});
            });
        const auto holds = [&](const Eigen::Vector2d& x) {
            return x.norm() <= 1.0 && std::ranges::all_of(lines, [&](const Line& l) {
                       return l.way.dot(x) <= l.most + 1e-9;
                   });
        };
        // The nearest possible centre lies on one of the lines or where two of them meet.
        for (std::size_t i = 0; i < lines.size(); ++i) {
            const Line& a = lines[i];
            if (a.way.squaredNorm() < 1e-12) {
                continue;
            }
            if (a.most < 0.0 && holds(a.way * a.most / a.way.squaredNorm())) {
                return true;
            }
            for (std::size_t j = 0; j < i; ++j) {
                const Line& b = lines[j];
                const double cross = a.way.x() * b.way.y() - a.way.y() * b.way.x();
                if (std::abs(cross) > 1e-9 &&
                    holds({(a.most * b.way.y() - b.most * a.way.y()) / cross,
                           (a.way.x() * b.most - b.way.x() * a.most) / cross})) {
                    return true;
                }
            }
        }
        return false;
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
            if (hit && !has_empty_ball(tree, s, mid, r) && lower(mid, 2.0 * r)) {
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
        std::vector<std::vector<Point>> laid(topo_.faces.size());
        const int last = layer_.empty() ? 0 : *std::max_element(layer_.begin(), layer_.end());
        for (int layer = 0; layer <= last; ++layer) {
            in_parallel(topo_.faces.size(), 1, [&](std::size_t f) {
                if (layer_[f] != layer) {
                    return;
                }
                fill_progress_poll();
                std::vector<Point> opposite;
                for (const auto g : touching_faces_[f]) {
                    for (const auto i : rim[g]) {
                        opposite.push_back(points_[i]);
                    }
                    if (g < f) {
                        opposite.insert(opposite.end(), laid[g].begin(), laid[g].end());
                    }
                }
                laid[f] =
                    lay_face(topo_.faces[f], rim[f], rim_segments[f], opposite, seg_tree);
            });
        }
        for (const auto& some : laid) {
            points_.insert(points_.end(), some.begin(), some.end());
        }
        n_surface_ = points_.size();
    }
    // The nodes inside one face. Until all faces are done they are numbered on from the
    // edges'.
    [[nodiscard]] std::vector<Point> lay_face(const geom::CadFace& face,
                                              const std::vector<std::uint32_t>& rim,
                                              const std::vector<std::uint32_t>& rim_segments,
                                              const std::vector<Point>& opposite,
                                              const BoxTree& seg_tree) {
        std::vector<Point> laid;
        const auto node = [&](std::uint32_t i) -> const Point& {
            return i < points_.size() ? points_[i] : laid[i - points_.size()];
        };
        flatten(face, rim_segments);
        double cell = h_;
        for (const auto i : rim) {
            cell = std::min(cell, points_[i].size);
        }
        PointGrid grid(std::max(cell, 0.05 * h_), h_);
        std::deque<std::pair<std::uint32_t, Vec>> front; // node and the way it was reached
        for (const auto i : rim) {
            grid.add(i, points_[i].p);
        }
        // Whether a face laid before this one lies so close that only its nodes belong here.
        const auto shared = [&](const Vec& p, double s) {
            return std::ranges::any_of(touching_faces_[face.id], [&](std::uint32_t g) {
                const auto q = g < face.id ? on_face(g, p) : std::nullopt;
                const bool apart = apart_.contains(pair_key(face.id, g));
                return q && q->distance < (apart ? kSideBySide : kMatched) * s;
            });
        };
        const auto place = [&](const Vec& guess, const Vec& way, double pack = kPack) {
            const auto q = on_face(face.id, guess);
            if (!q) {
                return;
            }
            const double s = size_(q->point);
            if (q->distance > 0.6 * s || (pack == kPack && shared(q->point, s))) {
                return;
            }
            if (grid.any_near(q->point, pack * s, [&](std::uint32_t i) {
                    return (node(i).p - q->point).norm() <
                           pack * kTie * std::min(s, std::max(node(i).size, 0.7 * s));
                })) {
                return;
            }
            // A node opposite the end of a rim's segment lies on the ball of that segment.
            const double clear = pack == kPack ? kEncroach * kTie : kBesideRim;
            bool free = true;
            seg_tree.walk(
                [&](const Eigen::AlignedBox3d& box) { return free && box.contains(q->point); },
                [&](std::uint32_t i) {
                    const Vec& a = points_[segments_[i].a].p;
                    const Vec& b = points_[segments_[i].b].p;
                    free = free &&
                           (q->point - 0.5 * (a + b)).norm() >= 0.5 * clear * (a - b).norm();
                });
            if (!free) {
                return;
            }
            const auto id = static_cast<std::uint32_t>(points_.size() + laid.size());
            laid.push_back({q->point, s, BoundarySupportKind::kCadFace, face.id});
            grid.add(id, q->point);
            front.emplace_back(id, way);
        };
        for (const Point& other : opposite) {
            const auto q = on_face(face.id, other.p);
            if (q && q->distance < kMatched * other.size) {
                place(q->point, Vec::Zero(), kMatchedPack);
            }
        }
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
                const Vec p = node(id).p;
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
                const double s = node(id).size;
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
        return laid;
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
                c.side > 1.5 * 1.1 * std::min(s, size_.least())) {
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
    // A tetrahedron with its nodes in one plane. On the surface it adds nothing, and its
    // centre lies on neither side: faces of the part that share a plane have such cells across
    // both.
    [[nodiscard]] bool no_height(const Tet& t) const {
        const Vec a = points_[t[1]].p - points_[t[0]].p, b = points_[t[2]].p - points_[t[0]].p,
                  c = points_[t[3]].p - points_[t[0]].p;
        const double longest = std::max({a.norm(), b.norm(), c.norm()});
        return std::abs(a.cross(b).dot(c)) < 1e-9 * longest * longest * longest;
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
        seg_tree_.build(segments_.size(), [&](std::size_t i) {
            Eigen::AlignedBox3d box(points_[segments_[i].a].p);
            return box.extend(points_[segments_[i].b].p);
        });
        touching_.clear();
        for (const Segment& s : segments_) {
            if (edge_faces_[s.edge].size() > 2) {
                touching_.insert(pair_key(s.a, s.b));
            }
        }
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
            const auto key = [](const Side& s) {
                return std::pair(static_cast<std::uint64_t>(s.nodes[0]) << 32U | s.nodes[1],
                                 static_cast<std::uint64_t>(s.nodes[2]) << 32U | s.cell);
            };
            return key(a) < key(b);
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
        known_.clear();
        for (const Side& side : sides) {
            if (known_.empty() || known_.back().first != side.nodes) {
                known_.push_back({side.nodes, {}});
            }
        }
        in_parallel(known_.size(), 64,
                    [&](std::size_t i) { known_[i].second = find_under(known_[i].first); });
        for (std::size_t i = 0, k = 0; i < sides.size(); ++k) {
            const bool shared = i + 1 < sides.size() && sides[i + 1].nodes == sides[i].nodes;
            const std::uint32_t other = shared ? sides[i + 1].cell : outer;
            if (known_[k].second.face == kNone) {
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
            // Beside a step that was left out, the CAD model is off by its height.
            const double lift = std::max({size_.step_near(mid), lift_at(t[0]), lift_at(t[1]),
                                          lift_at(t[2]), lift_at(t[3])});
            const double far =
                lift + 0.05 * std::max({(a - b).norm(), (a - c).norm(), (a - d).norm(),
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
        std::vector<char> taken(all_.size(), 0);
        std::unordered_set<std::uint64_t> drawn; // of the sides that can be part of an edge
        const auto on_edge = [&](std::uint32_t n) {
            return points_[n].kind == BoundarySupportKind::kCadVertex ||
                   points_[n].kind == BoundarySupportKind::kCadEdge;
        };
        const auto take = [&](std::uint32_t i) {
            const Tet& t = all_[i];
            taken[i] = 1;
            for (std::size_t a = 0; a < 4; ++a) {
                for (std::size_t b = a + 1; b < 4 && on_edge(t[a]); ++b) {
                    if (on_edge(t[b])) {
                        drawn.insert(pair_key(t[a], t[b]));
                    }
                }
            }
        };
        for (std::uint32_t i = 0; i < all_.size(); ++i) {
            const std::uint32_t r = root(i);
            const bool leak = firm_in[r] != 0 && firm_out[r] != 0;
            const Tet& t = all_[i];
            if (!leak) {
                if (firm_in[r] != 0) {
                    take(i);
                }
            } else if (common_face(t) != kNone) {
                if (!on_flat(t) && centred_inside(t)) {
                    take(i);
                }
            } else if (firm[i] != 0
                           ? in[i] != 0
                           : !no_height(t) &&
                                 inside_(0.25 * (points_[t[0]].p + points_[t[1]].p +
                                                 points_[t[2]].p + points_[t[3]].p))) {
                take(i);
            }
        }
        // A region with no cell clear of the surface is a flat pocket between two drawings of
        // the same face. The part does without it, unless an edge of the part runs through it.
        // In a thin part that is every region, so those that enclose something come first, and
        // of these the ones that lie in the part: under a low step is a pocket of the part and
        // over it one of air, and the edge between them shows as long as only one is taken.
        struct Pocket {
            double inside = 0.0, volume = 0.0;
            std::vector<std::uint32_t> cells;
        };
        for (const bool flat : {false, true}) {
            std::unordered_set<std::uint64_t> lost;
            for (const Segment& s : segments_) {
                if (!drawn.contains(pair_key(s.a, s.b))) {
                    lost.insert(pair_key(s.a, s.b));
                }
            }
            if (lost.empty()) {
                break;
            }
            const auto has_lost = [&](const Tet& t) {
                for (std::size_t a = 0; a < 4; ++a) {
                    for (std::size_t b = a + 1; b < 4; ++b) {
                        const auto side = pair_key(t[a], t[b]);
                        if (lost.contains(side) && !drawn.contains(side)) {
                            return true;
                        }
                    }
                }
                return false;
            };
            std::map<std::uint32_t, Pocket> needed;
            for (std::uint32_t i = 0; i < all_.size(); ++i) {
                if (thin(root(i)) && on_flat(all_[i]) == flat && has_lost(all_[i])) {
                    needed.try_emplace(root(i));
                }
            }
            for (std::uint32_t i = 0; i < all_.size() && !needed.empty(); ++i) {
                const auto it = needed.find(root(i));
                if (it == needed.end()) {
                    continue;
                }
                const Vec &a = points_[all_[i][0]].p, &b = points_[all_[i][1]].p,
                          &c = points_[all_[i][2]].p, &d = points_[all_[i][3]].p;
                const double volume = std::abs((b - a).cross(c - a).dot(d - a));
                it->second.cells.push_back(i);
                it->second.volume += volume;
                it->second.inside += inside_(0.25 * (a + b + c + d)) ? volume : 0.0;
            }
            for (const bool in_part : {true, false}) {
                for (const auto& [r, pocket] : needed) {
                    if ((pocket.inside > 0.5 * pocket.volume) == in_part &&
                        (in_part || std::ranges::any_of(pocket.cells, [&](std::uint32_t i) {
                             return on_flat(all_[i]) == flat && has_lost(all_[i]);
                         }))) {
                        std::ranges::for_each(pocket.cells, take);
                    }
                }
            }
        }
        // The two cells at every facet, in the order of `known_`.
        std::vector<std::array<std::uint32_t, 2>> pairs;
        pairs.reserve(known_.size());
        for (std::size_t i = 0; i < sides.size();) {
            const bool shared = i + 1 < sides.size() && sides[i + 1].nodes == sides[i].nodes;
            pairs.push_back({sides[i].cell, shared ? sides[i + 1].cell : outer});
            i += shared ? 2 : 1;
        }
        unpinch(pairs, taken);
        tets_.clear();
        for (std::uint32_t i = 0; i < all_.size(); ++i) {
            if (taken[i] != 0) {
                tets_.push_back(all_[i]);
            }
        }
    }
    // Where four outside facets meet on one line, the skin touches itself. Between nearly
    // tangent faces that is one flat wedge of cells, on the wrong side by rounding: it changes
    // sides when everything it then shows lies on the part's faces.
    void unpinch(const std::vector<std::array<std::uint32_t, 2>>& pairs,
                 std::vector<char>& taken) const {
        const auto state = [&](std::uint32_t c) {
            return c < taken.size() ? taken[c] : char{0};
        };
        for (int pass = 0; pass < 8; ++pass) {
            std::unordered_map<std::uint64_t, int> count;
            for (std::size_t k = 0; k < pairs.size(); ++k) {
                if (state(pairs[k][0]) != state(pairs[k][1])) {
                    const auto& f = known_[k].first;
                    ++count[pair_key(f[0], f[1])];
                    ++count[pair_key(f[1], f[2])];
                    ++count[pair_key(f[0], f[2])];
                }
            }
            // The facets around each such line, in a fixed order.
            std::map<std::uint64_t, std::vector<std::size_t>> around;
            for (const auto& [key, skins] : count) {
                if (skins > 2 && !touching_.contains(key)) {
                    around.try_emplace(key);
                }
            }
            if (around.empty()) {
                break;
            }
            for (std::size_t k = 0; k < pairs.size(); ++k) {
                const auto& f = known_[k].first;
                for (const auto key :
                     {pair_key(f[0], f[1]), pair_key(f[1], f[2]), pair_key(f[0], f[2])}) {
                    if (const auto it = around.find(key); it != around.end()) {
                        it->second.push_back(k);
                    }
                }
            }
            bool changed = false;
            for (const auto& [key, facets] : around) {
                changed = flip_wedge(facets, pairs, taken) || changed;
            }
            if (!changed) {
                break;
            }
        }
    }
    bool flip_wedge(const std::vector<std::size_t>& facets,
                    const std::vector<std::array<std::uint32_t, 2>>& pairs,
                    std::vector<char>& taken) const {
        // Cells on the same side that share a facet at the line form a wedge.
        std::map<std::uint32_t, std::uint32_t> to;
        for (const auto k : facets) {
            for (const auto c : pairs[k]) {
                to.emplace(c, c);
            }
        }
        const auto root = [&](std::uint32_t c) {
            while (to.at(c) != c) {
                c = to.at(c);
            }
            return c;
        };
        const auto state = [&](std::uint32_t c) {
            return c < taken.size() ? taken[c] : char{0};
        };
        for (const auto k : facets) {
            if (state(pairs[k][0]) == state(pairs[k][1])) {
                to[root(pairs[k][0])] = root(pairs[k][1]);
            }
        }
        std::map<std::uint32_t, std::vector<std::uint32_t>> wedges;
        for (const auto& [c, parent] : to) {
            wedges[root(c)].push_back(c);
        }
        if (wedges.size() < 4) {
            return false; // another line's repair settled this one
        }
        std::vector<std::pair<double, std::uint32_t>> order;
        for (const auto& [id, cells] : wedges) {
            double volume = 0.0, longest = 0.0;
            for (const auto c : cells) {
                if (c >= taken.size()) {
                    volume = kInf; // open to the outside
                    break;
                }
                const Tet& t = all_[c];
                volume += std::abs(signed_volume(points_[t[0]].p, points_[t[1]].p,
                                                 points_[t[2]].p, points_[t[3]].p));
                for (std::size_t a = 0; a < 4; ++a) {
                    for (std::size_t b = a + 1; b < 4; ++b) {
                        longest =
                            std::max(longest, (points_[t[a]].p - points_[t[b]].p).norm());
                    }
                }
            }
            if (volume < kFlatWedge * longest * longest * longest) {
                order.emplace_back(volume, id);
            }
        }
        std::sort(order.begin(), order.end());
        for (const auto& [volume, id] : order) {
            const auto& cells = wedges.at(id);
            bool fits = true;
            for (const auto c : cells) {
                const Tet& t = all_[c];
                for (std::size_t k = 0; k < 4 && fits; ++k) {
                    std::array<std::uint32_t, 3> f{t[(k + 1) % 4], t[(k + 2) % 4],
                                                   t[(k + 3) % 4]};
                    std::sort(f.begin(), f.end());
                    const auto at = static_cast<std::size_t>(
                        std::lower_bound(known_.begin(), known_.end(), f,
                                         [](const auto& entry, const auto& nodes) {
                                             return entry.first < nodes;
                                         }) -
                        known_.begin());
                    const std::uint32_t other =
                        pairs[at][0] == c ? pairs[at][1] : pairs[at][0];
                    const bool same =
                        std::find(cells.begin(), cells.end(), other) != cells.end();
                    fits = same || state(other) != state(c) || known_[at].second.face != kNone;
                }
            }
            if (fits) {
                for (const auto c : cells) {
                    taken[c] = taken[c] != 0 ? char{0} : char{1};
                }
                return true;
            }
        }
        return false;
    }
    // Four nodes of one curved face: the cell is part of the solid when the ball through them
    // is centred in it. Its own centre cannot tell, because the long flat cells between the
    // chords and the bulge of the face have theirs next to the surface.
    [[nodiscard]] bool centred_inside(const Tet& t) const {
        const Vec a = points_[t[0]].p;
        const Vec u = points_[t[1]].p - a, v = points_[t[2]].p - a, w = points_[t[3]].p - a;
        const double det = 2.0 * u.dot(v.cross(w));
        if (std::abs(det) <= 1e-6 * u.norm() * v.norm() * w.norm()) {
            return false; // four nodes in one plane: rounding alone would place the centre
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
    struct Under {
        std::uint32_t face = kNone;
        bool bridged = false; // the facet lies on that face and on the next one
    };
    [[nodiscard]] Under under(std::array<std::uint32_t, 3> f) const {
        std::sort(f.begin(), f.end());
        const auto known = std::lower_bound(
            known_.begin(), known_.end(), f,
            [](const auto& entry, const auto& key) { return entry.first < key; });
        return known != known_.end() && known->first == f ? known->second : find_under(f);
    }
    [[nodiscard]] std::uint32_t face_under(const std::array<std::uint32_t, 3>& f) const {
        return under(f).face;
    }
    [[nodiscard]] Under find_under(const std::array<std::uint32_t, 3>& f) const {
        const auto first = faces_of(f[0]);
        std::vector<std::uint32_t> common(first.begin(), first.end());
        for (std::size_t i = 1; i < 3 && !common.empty(); ++i) {
            const auto other = faces_of(f[i]);
            std::erase_if(common, [&](std::uint32_t c) {
                return !std::binary_search(other.begin(), other.end(), c);
            });
        }
        // Across a corner between two edges of the same two faces, a facet has its nodes on
        // both. It lies exactly in a flat face, and only near a curved one.
        std::stable_partition(common.begin(), common.end(),
                              [&](std::uint32_t c) { return !flats_[c].normal.isZero(); });
        for (const auto face : common) {
            if (lies_on(face, f)) {
                return {face, false};
            }
        }
        return {bridge(f), true};
    }
    // The face under a facet that runs from one face to the next one beside it. Where faces
    // meet almost without a bend, the drawn seam and the facets can cross by less than the
    // CAD model's own gaps, and no layout undoes that. Such a facet is as good a piece of
    // skin as any when its middle and its sides stay close to the faces it joins.
    [[nodiscard]] std::uint32_t bridge(const std::array<std::uint32_t, 3>& f) const {
        const Vec &a = points_[f[0]].p, &b = points_[f[1]].p, &c = points_[f[2]].p;
        const double longest = std::max({(a - b).norm(), (b - c).norm(), (c - a).norm()});
        if (longest >
            5.0 * std::max({points_[f[0]].size, points_[f[1]].size, points_[f[2]].size})) {
            return kNone;
        }
        std::array<std::span<const std::uint32_t>, 3> on;
        for (std::size_t i = 0; i < 3; ++i) {
            on[i] = faces_of(f[i]);
            if (on[i].empty()) {
                return kNone;
            }
        }
        const auto beside = [&](std::size_t i, std::size_t j) {
            return std::any_of(on[i].begin(), on[i].end(), [&](std::uint32_t g) {
                return std::any_of(on[j].begin(), on[j].end(), [&](std::uint32_t o) {
                    return g == o || std::ranges::binary_search(next_faces_[g], o);
                });
            });
        };
        if (static_cast<int>(beside(0, 1)) + static_cast<int>(beside(1, 2)) +
                static_cast<int>(beside(2, 0)) <
            2) {
            return kNone;
        }
        std::vector<std::uint32_t> faces;
        for (const auto& some : on) {
            faces.insert(faces.end(), some.begin(), some.end());
        }
        std::sort(faces.begin(), faces.end());
        faces.erase(std::unique(faces.begin(), faces.end()), faces.end());
        double reach = kBridge * longest;
        for (const auto g : faces) { // a facet across a step would hide it
            if (const auto it = drawn_ledges_.find(g); it != drawn_ledges_.end()) {
                reach = std::min(reach, 0.25 * it->second);
            }
        }
        // The face at `p`, with a normal unless `p` is only near an edge.
        const auto skin = [&](const Vec& p) {
            std::pair<std::uint32_t, Vec> best{kNone, Vec::Zero()};
            double least = reach;
            for (const auto g : faces) {
                const auto q = on_face(g, p);
                if (q && q->distance <= least) {
                    least = q->distance;
                    best = {g, q->normal};
                }
            }
            if (best.first == kNone) {
                const Vec wide = Vec::Constant(reach);
                const Eigen::AlignedBox3d around(p - wide, p + wide);
                seg_tree_.walk(
                    [&](const Eigen::AlignedBox3d& box) { return box.intersects(around); },
                    [&](std::uint32_t i) {
                        const Vec &u = points_[segments_[i].a].p,
                                  &v = points_[segments_[i].b].p;
                        const double t =
                            std::clamp((p - u).dot(v - u) / (v - u).squaredNorm(), 0.0, 1.0);
                        const double off = (p - u - t * (v - u)).norm();
                        if (off <= least) {
                            for (const auto g : edge_faces_[segments_[i].edge]) {
                                if (std::binary_search(faces.begin(), faces.end(), g)) {
                                    least = off;
                                    best.first = g;
                                    break;
                                }
                            }
                        }
                    });
            }
            return best;
        };
        for (const auto& [u, v] : {std::pair(a, b), std::pair(b, c), std::pair(c, a)}) {
            if (skin(0.5 * (u + v)).first == kNone) {
                return kNone;
            }
        }
        const auto [face, normal] = skin((a + b + c) / 3.0);
        const Vec across = (b - a).cross(c - a);
        if (face == kNone || (across.norm() > 0.15 * longest * longest &&
                              std::abs(normal.dot(across.normalized())) < 0.8)) {
            return kNone;
        }
        // Over a bend it would cut the edge there: a face of every corner has to go on in the
        // direction of the face in the middle.
        const Vec mid = (a + b + c) / 3.0;
        const auto direction = [&](std::uint32_t g) -> Vec {
            const auto q = geom::foot_on_face(cad_, g, mid, false);
            return q && !q->normal.isZero() ? Vec(q->normal.normalized()) : Vec(Vec::Zero());
        };
        const Vec ahead = direction(face);
        for (const auto& some : on) {
            if (std::none_of(some.begin(), some.end(), [&](std::uint32_t g) {
                    return g == face || direction(g).dot(ahead) > kSeam;
                })) {
                return kNone;
            }
        }
        return face;
    }
    [[nodiscard]] bool lies_on(std::uint32_t face,
                               const std::array<std::uint32_t, 3>& f) const {
        const Vec &a = points_[f[0]].p, &b = points_[f[1]].p, &c = points_[f[2]].p;
        const Vec mid = (a + b + c) / 3.0;
        if (!flats_[face].normal.isZero()) {
            return on_face(face, mid).has_value();
        }
        const double longest = std::max({(a - b).norm(), (b - c).norm(), (c - a).norm()});
        const double lift = std::max({lift_at(f[0]), lift_at(f[1]), lift_at(f[2])});
        const auto q = geom::foot_on_face(cad_, face, mid, lift == 0.0);
        if (!q || q->distance > kFacetBulge * longest + lift ||
            std::abs(q->normal.normalized().dot((b - a).cross(c - a).normalized())) < 0.5) {
            return false;
        }
        // The middle of a side along a rim can lie just outside the outline.
        for (const auto& [u, v] : {std::pair(a, b), std::pair(b, c), std::pair(c, a)}) {
            const auto side = geom::foot_on_face(cad_, face, 0.5 * (u + v), false);
            if (!side || side->distance > kSideBulge * (u - v).norm() + lift) {
                return false;
            }
        }
        return true;
    }
    // Whether two faces meet at a segment with next to no bend. The skin may cross such a line
    // anywhere, a part has no corner there.
    [[nodiscard]] bool seam(const Segment& s) {
        const auto& faces = edge_faces_[s.edge];
        const Vec mid = 0.5 * (points_[s.a].p + points_[s.b].p);
        std::vector<Vec> normals;
        for (const auto g : faces) {
            const auto q = geom::project_point_on_face(cad_, g, mid);
            if (!q || q->normal.isZero()) {
                return false;
            }
            normals.push_back(q->normal.normalized());
        }
        return normals.size() == 2 && normals[0].dot(normals[1]) > kSeam;
    }
    // Whether a segment runs beside a sliver of a face that is thinner than a step: where two
    // edges of a face run into each other, the face is as narrow for its length at any size,
    // and no layout draws both. The skin goes on past it in the same direction.
    [[nodiscard]] bool tip(const Segment& s) {
        const Vec mid = 0.5 * (points_[s.a].p + points_[s.b].p);
        const double length = (points_[s.a].p - points_[s.b].p).norm();
        for (const auto f : edge_faces_[s.edge]) {
            OnEdge other;
            for (const auto e : held_edges(f)) {
                if (e != s.edge) {
                    const OnEdge at = nearest_on(e, mid);
                    other = at.distance < other.distance ? at : other;
                }
            }
            if (other.distance > std::min(kThinEnd * h_, kSideBulge * length)) {
                continue;
            }
            const std::uint32_t here = beyond(s.edge, f, edge_faces_),
                                there = beyond(other.edge, f, edge_faces_);
            if (here == kNone || there == kNone) {
                continue;
            }
            const auto a = geom::project_point_on_face(cad_, here, mid);
            const auto b = geom::project_point_on_face(cad_, there, other.point);
            if (a && b && a->normal.dot(b->normal) >= 0.7) {
                for (const auto g : {f, here, there}) {
                    spared_[g] += 2.0 * length * other.distance;
                }
                return true;
            }
        }
        return false;
    }
    // The height of the step that was left out at a node, 0 nearly everywhere.
    [[nodiscard]] double lift_at(std::uint32_t n) const {
        const auto& p = points_[n];
        double lift = 0.0;
        if (p.kind == BoundarySupportKind::kCadEdge) {
            lift = lift_[p.id];
        } else if (p.kind == BoundarySupportKind::kCadVertex) {
            for (const auto e : vertex_edges_[p.id]) {
                lift = std::max(lift, lift_[e]);
            }
        }
        return lift;
    }
    static std::string place(const char* what, const Vec& p) {
        return std::format("{} near ({:.5g}, {:.5g}, {:.5g}) m", what, p.x(), p.y(), p.z());
    }
    // Lowers the size wherever an edge is missing or a boundary facet leaves its face.
    void check(std::string& open) {
        spared_ = skew_;
        open_area_ = 0.0;
        std::unordered_map<std::uint64_t, int> sides;
        collect_facets();
        for (const auto& f : facets_) {
            for (int k = 0; k < 3; ++k) {
                ++sides[pair_key(f[static_cast<std::size_t>(k)],
                                 f[static_cast<std::size_t>((k + 1) % 3)])];
            }
        }
        const auto shrink = [&](const Vec& p, double length, const char* what) {
            if (lower(p, length)) {
                open = place(what, p);
            }
        };
        for (const auto& s : segments_) {
            if (!sides.contains(pair_key(s.a, s.b)) && !seam(s) && !tip(s)) {
                shrink(0.5 * (points_[s.a].p + points_[s.b].p),
                       (points_[s.a].p - points_[s.b].p).norm(), "edge");
            }
        }
        for (const auto& f : facets_) {
            for (std::size_t k = 0; k < 3; ++k) {
                // Four facets on one line: the skin touches itself there.
                const std::uint32_t u = f[k], v = f[(k + 1) % 3];
                if (u < v && sides.at(pair_key(u, v)) > 2 &&
                    !touching_.contains(pair_key(u, v))) {
                    shrink(0.5 * (points_[u].p + points_[v].p),
                           (points_[u].p - points_[v].p).norm(), "pinch");
                }
            }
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
        // A place that is left open asks for no smaller size, so what a step broke shows in
        // the area of those places.
        const double most_open = open_area_ + kOpened * h_ * h_;
        for (int pass = 0; pass < 4; ++pass) {
            const auto saved = keep_points();
            const std::size_t places = size_.count();
            const double before = worst();
            smooth();
            tetrahedralize();
            std::string open;
            check(open);
            if (size_.count() != places || open_area_ > most_open ||
                (pass > 1 && worst() < before)) {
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
        if (size_.count() != places || open_area_ > most_open) {
            points_ = saved.first;
            tets_ = saved.second;
            collect_facets();
        }
    }
    // The area between the edges of a face and the segments along them. Of a face no wider
    // than an edge bulges, that is a good part.
    [[nodiscard]] double cut_off(std::uint32_t f) const {
        double area = 0.0;
        for (const Segment& s : segments_) {
            if (std::ranges::count(edge_faces_[s.edge], f) > 0) {
                const Vec &a = points_[s.a].p, &b = points_[s.b].p;
                area += (b - a).norm() * nearest_on(s.edge, 0.5 * (a + b)).distance;
            }
        }
        return area;
    }
    // The mesh as a whole against the part: the area of every face and the volume. On a flat
    // face the facets fill the polygon of its edge nodes exactly. On a curved one the
    // difference is what the bulge of the facets explains.
    [[nodiscard]] std::string whole() {
        std::vector<double> area(topo_.faces.size(), 0.0), spare = spared_;
        double bulge = 0.0;
        for (const auto& f : facets_) {
            const auto [face, bridged] = under(f);
            const Vec &a = points_[f[0]].p, &b = points_[f[1]].p, &c = points_[f[2]].p;
            const double facet = 0.5 * (b - a).cross(c - a).norm();
            if (face == kNone) {
                if (left_open_.empty()) {
                    return "a facet left its face";
                }
                continue; // `check` knows the place
            }
            area[face] += facet;
            if (bridged) { // it counts for one face and lies on others too
                for (const auto n : f) {
                    for (const auto g : faces_of(n)) {
                        spare[g] += facet;
                    }
                }
            }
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
            slack += spare[face.id];
            if (!left_open_.empty()) {
                slack += kOpenArea * want;
            }
            if (std::abs(area[face.id] - want) > slack && flat.normal.isZero()) {
                slack += cut_off(face.id);
            }
            if (std::abs(area[face.id] - want) > slack) {
                if (!left_open_.empty()) {
                    return place("two faces close in on each other over a large part of them",
                                 left_open_.front().first);
                }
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
            std::abs(volume - part.brep_volume) >
                1.5 * bulge + moved_volume_ +
                    (left_open_.empty() ? 1e-3 : kOpenVolume) * part.brep_volume) {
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
            out.refined_places += lower(mid, longest) ? 1U : 0U;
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
        known_.clear(); // nodes move from here on
        stuck_.assign(points_.size(), -1.0);
        for (int pass = 0; pass < 24; ++pass) {
            index_stars();
            // One after the other: in a sum the compiler picks which goes first, and with it
            // the mesh.
            std::size_t changed = exchange();
            changed += move_nodes();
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
            bool done = shave(i) || peel(i);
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
            if (!done && quality(t) < kNearlyFlat) {
                done = divide(t, 0, 1, 2, 3) || divide(t, 0, 2, 1, 3) ||
                       divide(t, 0, 3, 1, 2) || cut_at_middle(t);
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
    // Four nodes in one plane that all have to stay: a new node goes where the two diagonals
    // cross, and everything around either diagonal is drawn from there.
    bool divide(const Tet& t, std::size_t a, std::size_t b, std::size_t c, std::size_t d) {
        const Vec &pa = points_[t[a]].p, &pb = points_[t[b]].p, &pc = points_[t[c]].p,
                  &pd = points_[t[d]].p;
        const Vec u = pb - pa, v = pd - pc, w = pa - pc;
        const double uu = u.squaredNorm(), uv = u.dot(v), vv = v.squaredNorm();
        const double det = uu * vv - uv * uv;
        if (!(det > 1e-6 * uu * vv)) {
            return false;
        }
        const double x = (uv * v.dot(w) - vv * u.dot(w)) / det;
        const double y = (uu * v.dot(w) - uv * u.dot(w)) / det;
        if (std::min(x, y) < 0.05 || std::max(x, y) > 0.95) {
            return false; // they cross outside the four nodes
        }
        std::vector<std::uint32_t> old;
        double before = 0.0;
        for (const auto& [from, to] : {std::pair(t[a], t[b]), std::pair(t[c], t[d])}) {
            for (const auto i : star_[from]) {
                const Tet& s = tets_[i];
                if (std::find(s.begin(), s.end(), to) != s.end() &&
                    std::find(old.begin(), old.end(), i) == old.end()) {
                    old.push_back(i);
                    before += cost(s);
                }
            }
        }
        std::map<std::array<std::uint32_t, 3>, int> count;
        const auto facet = [](const Tet& s, std::size_t k) {
            std::array<std::uint32_t, 3> f{s[(k + 1) % 4], s[(k + 2) % 4], s[(k + 3) % 4]};
            std::sort(f.begin(), f.end());
            return f;
        };
        for (const auto i : old) {
            for (std::size_t k = 0; k < 4; ++k) {
                ++count[facet(tets_[i], k)];
            }
        }
        const auto fresh_node = static_cast<std::uint32_t>(points_.size());
        points_.push_back({0.5 * (pa + x * u + pc + y * v), 0.5 * std::sqrt(std::min(uu, vv)),
                           BoundarySupportKind::kUnknown, 0});
        std::vector<Tet> fresh;
        double after = 0.0;
        for (const auto i : old) {
            for (std::size_t k = 0; k < 4; ++k) {
                if (count.at(facet(tets_[i], k)) == 1) {
                    Tet s = tets_[i];
                    s[k] = fresh_node;
                    after += cost(s);
                    fresh.push_back(s);
                }
            }
        }
        if (after >= 0.99 * before) {
            points_.pop_back();
            return false;
        }
        star_.emplace_back();
        stuck_.push_back(-1.0);
        replace(old, fresh);
        return true;
    }
    // Three nodes of a flat tetrahedron in one line, as on a sharp edge: whatever spans from
    // the first to the last is cut at the middle one, and the flat cell is gone.
    bool cut_at_middle(const Tet& t) {
        for (std::size_t k = 0; k < 64; ++k) {
            const std::uint32_t a = t[k / 16], b = t[k / 4 % 4], c = t[k % 4];
            if (a >= c || b == a || b == c) {
                continue;
            }
            const Vec along = points_[c].p - points_[a].p, off = points_[b].p - points_[a].p;
            const double at = off.dot(along) / along.squaredNorm();
            if (at < 0.02 || at > 0.98 || (off - at * along).norm() > 1e-6 * along.norm() ||
                held_sides_.contains(pair_key(a, c))) {
                continue;
            }
            std::vector<std::uint32_t> old;
            std::vector<Tet> fresh;
            double before = 0.0, after = 0.0;
            for (const auto i : star_[a]) {
                const Tet& s = tets_[i];
                if (std::find(s.begin(), s.end(), c) == s.end()) {
                    continue;
                }
                old.push_back(i);
                before += cost(s);
                if (std::find(s.begin(), s.end(), b) == s.end()) {
                    for (const auto end : {a, c}) {
                        fresh.push_back(s);
                        *std::find(fresh.back().begin(), fresh.back().end(), end) = b;
                        after += cost(fresh.back());
                    }
                }
            }
            if (after < 0.99 * before) {
                replace(old, fresh);
                return true;
            }
        }
        return false;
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
    // The outside facets around a node are still on a face of the part, and no side of them
    // bulges more than one as long as an element. In a wall as thin as nothing every cell is
    // flat, and the nodes of a bore under it would slide away from there until the facets cut
    // through the bore.
    [[nodiscard]] bool skin_holds(std::uint32_t n) {
        const auto stretched = [&](std::uint32_t m) {
            const double size = std::max(points_[n].size, points_[m].size);
            if (m == n || (points_[m].p - points_[n].p).norm() <= size) {
                return false;
            }
            const auto q = geom::foot_on_face(cad_, points_[n].id,
                                              0.5 * (points_[n].p + points_[m].p), false);
            return q && q->distance > kSideBulge * size;
        };
        for (const auto j : star_[n]) {
            const Tet& t = tets_[j];
            for (std::size_t k = 0; k < 4; ++k) {
                const std::array<std::uint32_t, 3> f{t[(k + 1) % 4], t[(k + 2) % 4],
                                                     t[(k + 3) % 4]};
                if (t[k] != n && !shared(f[0], f[1], f[2]) &&
                    (face_under(f) == kNone || std::ranges::any_of(f, stretched))) {
                    return false;
                }
            }
        }
        return true;
    }
    // Takes off a flat tetrahedron that shows two facets, or all four. The two facets under it
    // draw the same quadrangle with the other diagonal; they must lie on the face as well.
    bool shave(std::uint32_t i) {
        const Tet t = tets_[i];
        if (quality(t) > 0.5 * kPoor ||
            (quality(t) > kNearlyFlat && common_face(t) == kNone)) {
            return false;
        }
        std::array<std::uint32_t, 4> bare{}, rest{}; // opposite an outside facet, or not
        std::size_t n = 0, m = 0;
        for (std::size_t k = 0; k < 4; ++k) {
            (shared(t[(k + 1) % 4], t[(k + 2) % 4], t[(k + 3) % 4]) ? rest[m++] : bare[n++]) =
                t[k];
        }
        if (n == 4 && quality(t) < kNearlyFlat) {
            replace({i}, {}); // a loose cell with nothing in it
            return true;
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
    // Takes off a stack of flat tetrahedra on one face. Taken off one by one, each would leave
    // a facet of the next one sticking out.
    bool peel(std::uint32_t first) {
        std::vector<std::uint32_t> stack{first};
        const auto in_stack = [&](std::uint32_t i) {
            return std::find(stack.begin(), stack.end(), i) != stack.end();
        };
        const auto has = [&](std::uint32_t i, std::uint32_t n) {
            return std::find(tets_[i].begin(), tets_[i].end(), n) != tets_[i].end();
        };
        std::vector<std::array<std::uint32_t, 3>> bared;
        for (std::size_t at = 0; at < stack.size(); ++at) {
            const Tet t = tets_[stack[at]];
            if (quality(t) >= kNearlyFlat || stack.size() > 32) {
                return false;
            }
            for (std::size_t k = 0; k < 4; ++k) {
                const std::array<std::uint32_t, 3> f{t[(k + 1) % 4], t[(k + 2) % 4],
                                                     t[(k + 3) % 4]};
                for (const auto j : star_[f[0]]) {
                    if (in_stack(j) || !has(j, f[1]) || !has(j, f[2])) {
                        continue;
                    }
                    if (quality(tets_[j]) < kNearlyFlat) {
                        stack.push_back(j);
                    } else if (face_under(f) == kNone) {
                        return false;
                    } else {
                        bared.push_back(f);
                    }
                }
            }
        }
        // The skin without the stack: two facets at every side, or no more than before where
        // it touches itself, and no edge of the part lost.
        const auto facets_at = [&](std::uint32_t u, std::uint32_t v, bool all) {
            std::map<std::uint32_t, int> uses;
            for (const auto j : star_[u]) {
                if ((all || !in_stack(j)) && has(j, v)) {
                    for (const auto w : tets_[j]) {
                        uses[w] += w != u && w != v ? 1 : 0;
                    }
                }
            }
            return std::count_if(uses.begin(), uses.end(),
                                 [](const auto& use) { return use.second == 1; });
        };
        for (const auto& f : bared) {
            for (std::size_t k = 0; k < 3; ++k) {
                const std::uint32_t u = f[k], v = f[(k + 1) % 3];
                if (facets_at(u, v, false) >
                    std::max<std::ptrdiff_t>(2, facets_at(u, v, true))) {
                    return false;
                }
            }
        }
        for (const auto i : stack) {
            for (std::size_t a = 0; a < 4; ++a) {
                for (std::size_t b = a + 1; b < 4; ++b) {
                    const std::uint32_t u = tets_[i][a], v = tets_[i][b];
                    if (held_sides_.contains(pair_key(u, v)) && facets_at(u, v, false) == 0) {
                        return false;
                    }
                }
            }
        }
        replace(stack, {});
        return true;
    }
    // Moves single nodes of poor tetrahedra to the best of a fixed set of trial places.
    // Vertex and edge nodes stay; face nodes stay on their face.
    std::size_t move_nodes() {
        // Costs only add up, so a place is given up once it reaches `enough`.
        const auto star_cost = [&](std::uint32_t n, double enough = kInf) {
            double sum = 0.0;
            for (const auto t : star_[n]) {
                sum += cost(tets_[t]);
                if (sum >= enough) {
                    break;
                }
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
                // A node of a curved face tries its places in the plane that touches the face
                // there, and only the best one is brought back onto the face.
                const bool curved = sliding && flats_[point.id].normal.isZero();
                Vec up = Vec::Zero();
                for (double step = 0.3 * point.size; step > 0.02 * point.size; step *= 0.5) {
                    const Vec from = point.p;
                    Vec to = from;
                    if (curved && up.isZero()) {
                        const auto q = geom::foot_on_face(cad_, point.id, from, false);
                        if (!q || q->normal.isZero()) {
                            break;
                        }
                        up = q->normal.normalized();
                    }
                    const Vec east = curved ? up.unitOrthogonal() : Vec::Zero();
                    const Vec north = up.cross(east);
                    const double before = best;
                    for (std::size_t w = 0; w < (curved ? 8 : ways.size()); ++w) {
                        const double angle = 0.25 * std::numbers::pi * static_cast<double>(w);
                        const Vec way = curved
                                            ? std::cos(angle) * east + std::sin(angle) * north
                                            : ways[w];
                        Vec p = from + step * way;
                        if (sliding && !curved) {
                            // The cells around it stay right way out, so it cannot cross the
                            // outline, and the outline need not be looked at.
                            const Flat& flat = flats_[point.id];
                            p -= (p - flat.origin).dot(flat.normal) * flat.normal;
                        }
                        point.p = p;
                        const double q = star_cost(n, 0.999 * best);
                        if (q < 0.999 * best) {
                            best = q;
                            to = p;
                        }
                    }
                    if (curved && to != from) {
                        const auto q = geom::foot_on_face(cad_, point.id, to, false);
                        point.p = q ? q->point : from;
                        best = star_cost(n);
                        to = q && best < 0.999 * before ? q->point : from;
                    }
                    point.p = to;
                    if (to == from) {
                        best = before;
                    } else if (sliding && !skin_holds(n)) {
                        point.p = from;
                        break;
                    }
                    if (to != from) {
                        ++moved;
                        up.setZero(); // the face may have turned there
                    }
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
                    auto kind = points_[n].kind;
                    std::uint32_t id = points_[n].id;
                    if (kind == BoundarySupportKind::kCadVertex &&
                        vertex_id_[id] >= n_cad_vertices_) {
                        kind = BoundarySupportKind::kCadEdge; // where two edges part
                        id = edge_cad_[vertex_edges_[id].front()];
                    } else if (kind == BoundarySupportKind::kCadVertex) {
                        id = vertex_id_[id];
                    } else if (kind == BoundarySupportKind::kCadEdge) {
                        id = edge_cad_[id];
                    }
                    out.owners.push_back({kind, id});
                }
                n = to[n];
            }
        }
        out.q_min = worst();
        out.left_out = left_out_;
        out.h_min = size_.least();
        if (out.tets.empty()) {
            out.refused = "no tetrahedron lies inside the part";
            return;
        }
        if (!(out.q_min > 0.0)) {
            out.refused = "a flat tetrahedron could not be repaired";
            out.unsettled = true; // another size places the nodes there differently
            return;
        }
        out.refused = whole();
        if (!out.refused.empty()) {
            return;
        }
        separate(out);
        part_at_lines(out);
        for (const auto& [p, reach] : left_open_) {
            if (std::none_of(out.left_open.begin(), out.left_open.end(), [&](const auto& q) {
                    return (q - p).norm() < std::max(h_, 2.0 * reach);
                })) {
                out.left_open.push_back(p);
            }
        }
        out.ok = true;
    }
    // Where the part touches itself along a line or in a point, every side gets nodes of its
    // own. A line has no width to carry a load, and the skin is closed that way, as the part's
    // is. Two cells stay joined at a node when a way leads from one to the other through
    // facets at that node.
    static void separate(ConformingFillOutput& out) {
        std::vector<std::uint32_t> to(4 * out.tets.size());
        std::iota(to.begin(), to.end(), 0U);
        const auto root = [&](std::uint32_t i) {
            while (to[i] != i) {
                to[i] = to[to[i]];
                i = to[i];
            }
            return i;
        };
        std::vector<std::pair<std::array<std::uint32_t, 3>, std::array<std::uint32_t, 3>>> all;
        all.reserve(to.size()); // the nodes of a facet, and its corners in the cell
        for (std::uint32_t i = 0; i < out.tets.size(); ++i) {
            for (std::uint32_t k = 0; k < 4; ++k) {
                std::array<std::uint32_t, 3> at{4 * i + (k + 1) % 4, 4 * i + (k + 2) % 4,
                                                4 * i + (k + 3) % 4};
                std::sort(at.begin(), at.end(), [&](std::uint32_t x, std::uint32_t y) {
                    return out.tets[i][x % 4] < out.tets[i][y % 4];
                });
                all.push_back(
                    {{out.tets[i][at[0] % 4], out.tets[i][at[1] % 4], out.tets[i][at[2] % 4]},
                     at});
            }
        }
        std::sort(all.begin(), all.end());
        for (std::size_t i = 1; i < all.size(); ++i) {
            if (all[i].first == all[i - 1].first) {
                for (std::size_t k = 0; k < 3; ++k) {
                    to[root(all[i].second[k])] = root(all[i - 1].second[k]);
                }
            }
        }
        std::vector<std::uint32_t> first(out.nodes.size(),
                                         kNone); // the side that keeps a node
        std::map<std::uint32_t, std::uint32_t> fresh;
        for (std::uint32_t c = 0; c < to.size(); ++c) {
            std::uint32_t& n = out.tets[c / 4][c % 4];
            const std::uint32_t side = root(c);
            if (first[n] == kNone || first[n] == side) {
                first[n] = side;
                continue;
            }
            const auto [at, added] =
                fresh.emplace(side, static_cast<std::uint32_t>(out.nodes.size()));
            if (added) {
                const Vec p = out.nodes[n];
                const BoundarySupport owner = out.owners[n];
                out.nodes.push_back(p);
                out.owners.push_back(owner);
            }
            n = at->second;
        }
    }
    // An element side that still has more than two outside facets: the skin touches itself
    // there, and the cells on either side of the touch are joined again at its ends. Each of
    // those groups gets a node of its own in the middle of the side, so the skin is closed.
    static void part_at_lines(ConformingFillOutput& out) {
        std::map<std::array<std::uint32_t, 3>, int> facets;
        const auto facet = [](const Tet& t, std::size_t k) {
            std::array<std::uint32_t, 3> f{t[(k + 1) % 4], t[(k + 2) % 4], t[(k + 3) % 4]};
            std::sort(f.begin(), f.end());
            return f;
        };
        for (const Tet& t : out.tets) {
            for (std::size_t k = 0; k < 4; ++k) {
                ++facets[facet(t, k)];
            }
        }
        std::map<std::pair<std::uint32_t, std::uint32_t>, int> sides;
        for (const auto& [f, count] : facets) {
            if (count == 1) {
                ++sides[{f[0], f[1]}];
                ++sides[{f[1], f[2]}];
                ++sides[{f[0], f[2]}];
            }
        }
        for (const auto& [side, count] : sides) {
            if (count <= 2) {
                continue;
            }
            const auto [u, v] = side;
            const auto has = [](const Tet& t, std::uint32_t n) {
                return std::find(t.begin(), t.end(), n) != t.end();
            };
            std::vector<std::size_t> around;
            for (std::size_t i = 0; i < out.tets.size(); ++i) {
                if (has(out.tets[i], u) && has(out.tets[i], v)) {
                    around.push_back(i);
                }
            }
            // Two cells at the side belong together when they share a facet there: a third
            // node beside its two ends.
            std::map<std::uint32_t, std::vector<std::size_t>> by_third;
            for (const auto i : around) {
                for (const auto n : out.tets[i]) {
                    if (n != u && n != v) {
                        by_third[n].push_back(i);
                    }
                }
            }
            std::map<std::size_t, std::uint32_t> middle;
            for (const auto start : around) {
                if (middle.contains(start)) {
                    continue;
                }
                const auto node = static_cast<std::uint32_t>(out.nodes.size());
                const Vec at = 0.5 * (out.nodes[u] + out.nodes[v]);
                out.nodes.push_back(at);
                out.owners.push_back({});
                middle.emplace(start, node);
                for (std::vector<std::size_t> todo{start}; !todo.empty();) {
                    const Tet t = out.tets[todo.back()];
                    todo.pop_back();
                    for (const auto n : t) {
                        if (n == u || n == v) {
                            continue;
                        }
                        for (const auto i : by_third.at(n)) {
                            if (middle.emplace(i, node).second) {
                                todo.push_back(i);
                            }
                        }
                    }
                }
            }
            for (const auto i : around) {
                Tet half = out.tets[i];
                *std::find(half.begin(), half.end(), u) = middle.at(i);
                *std::find(out.tets[i].begin(), out.tets[i].end(), v) = middle.at(i);
                out.tets.push_back(half);
            }
        }
    }

    const geom::CadModel& cad_;
    geom::CadTopology topo_;
    std::size_t n_cad_vertices_ = 0; // the vertices after these are where edges were divided
    std::vector<std::uint32_t> vertex_id_; // the CAD id of each vertex that is left
    std::vector<std::uint32_t> merged_;    // where each CAD vertex went, itself when it stayed
    std::vector<std::uint32_t> edge_cad_; // the CAD id of each edge; a divided one has several
    std::vector<LeftOutStep> left_out_;
    std::vector<std::vector<std::uint32_t>> touching_faces_; // of a face, at no angle
    std::unordered_set<std::uint64_t> apart_; // the pairs of these without a common edge
    std::vector<std::vector<std::uint32_t>> facing_; // edges of a touching face, for each edge
    std::vector<std::vector<std::uint32_t>>
        next_faces_;                                 // the faces that share an edge with it
    std::map<std::uint32_t, double> drawn_ledges_;   // the height of each step that is drawn
    std::vector<std::vector<Beside>> side_by_side_;  // edges close to it in its middle
    std::vector<std::vector<std::uint32_t>> chains_; // the nodes along each edge
    std::vector<int> layer_;                         // the turn in which a face is laid
    std::vector<double> lift_;   // how far each edge may lie off a face beside it
    std::vector<double> skew_;   // area each face may gain or lose by that
    std::vector<double> spared_; // `skew_` and what the current mesh adds to it
    double moved_volume_ = 0.0;  // and the part as a whole
    // What `under` found for the facets of the current tetrahedra, sorted by nodes.
    std::vector<std::pair<std::array<std::uint32_t, 3>, Under>> known_;
    BoxTree seg_tree_; // the segments of the current layout
    InsideTest inside_;
    SizeField size_;
    std::optional<SizeField> started_;              // the sizes before the first layout
    double open_area_ = 0.0;                        // of the places the last `check` left open
    bool enough_ = false;                           // no place gets smaller elements any more
    std::vector<std::pair<Vec, double>> left_open_; // places that stay open, and how large
    double h_;
    std::size_t max_tets_;
    Eigen::AlignedBox3d box_;
    std::vector<std::vector<std::uint32_t>> edge_faces_, vertex_faces_, vertex_edges_;
    std::vector<Flat> flats_; // one per face; a zero normal means the face is not flat
    std::vector<Point> points_;
    std::vector<Segment> segments_;
    std::unordered_set<std::uint64_t> held_sides_;
    std::unordered_set<std::uint64_t> touching_; // segments where the part touches itself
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
