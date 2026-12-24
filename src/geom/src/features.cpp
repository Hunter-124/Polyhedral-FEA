// SPDX-License-Identifier: BSD-3-Clause
#include "geom/features.hpp"

#include "geom/cell_search.hpp"
#include "tri_normal.hpp"

#include <Eigen/Geometry>

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <span>
#include <utility>
#include <vector>

namespace polymesh::geom {

FeatureIndex::FeatureIndex(const TriSurface& surface, std::span<const SharpEdge> edges) {
    segments_.reserve(edges.size());
    for (const auto& e : edges) {
        if (e.v0 < surface.vertices.size() && e.v1 < surface.vertices.size()) {
            segments_.emplace_back(surface.vertices[e.v0], surface.vertices[e.v1]);
        }
    }
    if (segments_.size() < 32) {
        return;
    }
    Eigen::Vector3d bmin = segments_.front().first;
    Eigen::Vector3d bmax = bmin;
    for (const auto& [a, b] : segments_) {
        bmin = bmin.cwiseMin(a).cwiseMin(b);
        bmax = bmax.cwiseMax(a).cwiseMax(b);
    }
    const Eigen::Vector3d extent = (bmax - bmin).cwiseMax(Eigen::Vector3d::Constant(1e-12));
    const double pad = 1e-6 * extent.norm() + 1e-12;
    bmin.array() -= pad;
    bmax.array() += pad;
    n_ = std::clamp(static_cast<int>(std::cbrt(static_cast<double>(segments_.size() / 4))), 4,
                    64);
    origin_ = bmin;
    cell_ = ((bmax - bmin) / n_).cwiseMax(Eigen::Vector3d::Constant(1e-30));
    bins_.resize(static_cast<std::size_t>(n_ * n_ * n_));
    const auto cell_at = [&](const Eigen::Vector3d& p) {
        return Eigen::Vector3i((p - origin_)
                                   .cwiseQuotient(cell_)
                                   .array()
                                   .floor()
                                   .cwiseMax(0.0)
                                   .cwiseMin(n_ - 1.0)
                                   .cast<int>());
    };
    for (std::size_t s = 0; s < segments_.size(); ++s) {
        const auto& [a, b] = segments_[s];
        const Eigen::Vector3i lo = cell_at(a.cwiseMin(b)), hi = cell_at(a.cwiseMax(b));
        for (int k = lo[2]; k <= hi[2]; ++k) {
            for (int j = lo[1]; j <= hi[1]; ++j) {
                for (int i = lo[0]; i <= hi[0]; ++i) {
                    bins_[static_cast<std::size_t>((k * n_ + j) * n_ + i)].push_back(s);
                }
            }
        }
    }
}

void FeatureIndex::consider(std::size_t segment, const Eigen::Vector3d& p,
                            ClosestOnFeature& best) const {
    const auto& [a, b] = segments_[segment];
    const Eigen::Vector3d ab = b - a;
    const double denom = ab.squaredNorm();
    Eigen::Vector3d q = a;
    if (denom > 0.0) {
        const double t = std::clamp((p - a).dot(ab) / denom, 0.0, 1.0);
        q = a + t * ab;
    }
    const double d = (p - q).norm();
    if (d < best.distance) {
        best.distance = d;
        best.point = q;
    }
}

ClosestOnFeature FeatureIndex::closest(const Eigen::Vector3d& p) const {
    ClosestOnFeature best;
    if (bins_.empty()) {
        for (std::size_t s = 0; s < segments_.size(); ++s) {
            consider(s, p, best);
        }
        return best;
    }
    const Eigen::Vector3d local = (p - origin_).cwiseQuotient(cell_);
    const Eigen::Vector3i n = Eigen::Vector3i::Constant(n_);
    const Eigen::Vector3i last = n - Eigen::Vector3i::Ones();
    const Eigen::Vector3i centre =
        local.array().floor().cwiseMax(0.0).cwiseMin(n_ - 1.0).cast<int>();
    for (int r = 0; r < n_; ++r) {
        const Eigen::Vector3i lo = (centre.array() - r).cwiseMax(0);
        const Eigen::Vector3i hi = (centre.array() + r).matrix().cwiseMin(last);
        for (int k = lo[2]; k <= hi[2]; ++k) {
            for (int j = lo[1]; j <= hi[1]; ++j) {
                for (int i = lo[0]; i <= hi[0]; ++i) {
                    // Only the shell at radius r: the cells inside it are done.
                    if (std::max({std::abs(i - centre[0]), std::abs(j - centre[1]),
                                  std::abs(k - centre[2])}) != r) {
                        continue;
                    }
                    for (const std::size_t s :
                         bins_[static_cast<std::size_t>((k * n_ + j) * n_ + i)]) {
                        consider(s, p, best);
                    }
                }
            }
        }
        if (best.distance <= distance_outside(p, origin_, cell_, n, lo, hi)) {
            break;
        }
    }
    return best;
}

std::vector<SharpEdge> detect_sharp_edges(const TriSurface& surface, double sharp_angle_deg) {
    surface.validate();
    using EdgeKey = std::pair<std::uint32_t, std::uint32_t>;
    std::map<EdgeKey, std::vector<std::size_t>> edge_tris;
    for (std::size_t t = 0; t < surface.triangles.size(); ++t) {
        const auto& tri = surface.triangles[t];
        for (int e = 0; e < 3; ++e) {
            auto a = tri[static_cast<std::size_t>(e)];
            auto b = tri[static_cast<std::size_t>((e + 1) % 3)];
            if (a > b) {
                std::swap(a, b);
            }
            edge_tris[{a, b}].push_back(t);
        }
    }

    const double cos_thresh = std::cos(sharp_angle_deg * 3.14159265358979323846 / 180.0);
    std::vector<SharpEdge> out;
    for (const auto& [key, tris] : edge_tris) {
        if (tris.size() == 1) {
            out.push_back(SharpEdge{key.first, key.second, 0.0});
            continue;
        }
        if (tris.size() != 2) {
            continue; // non-manifold: not reported
        }
        const Eigen::Vector3d n0 = detail::tri_normal(surface, tris[0]);
        const Eigen::Vector3d n1 = detail::tri_normal(surface, tris[1]);
        const double c = std::clamp(n0.dot(n1), -1.0, 1.0);
        // Flat ⇒ cos≈1. Sharp crease ⇒ cos smaller.
        if (c < cos_thresh) {
            out.push_back(SharpEdge{key.first, key.second, std::acos(c)});
        }
    }
    return out;
}

} // namespace polymesh::geom
