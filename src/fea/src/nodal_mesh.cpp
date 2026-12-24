// SPDX-License-Identifier: BSD-3-Clause
#include "fea/nodal_mesh.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <format>
#include <numeric>
#include <utility>
#include <vector>

namespace polymesh::fea {

std::size_t NodalMesh::drop_loose_tets() {
    constexpr std::size_t kSmallestPart = 8;
    struct Face {
        std::array<std::uint32_t, 3> nodes;
        std::size_t element;
    };
    std::vector<Face> faces;
    faces.reserve(4 * elements.size());
    for (std::size_t e = 0; e < elements.size(); ++e) {
        if (elements[e].type != ElementType::kTet4 &&
            elements[e].type != ElementType::kTet10) {
            return 0;
        }
        const auto& n = elements[e].nodes;
        for (std::size_t skip = 0; skip < 4; ++skip) {
            Face face{{}, e};
            for (std::size_t i = 0, k = 0; i < 4; ++i) {
                if (i != skip) {
                    face.nodes[k++] = n[i];
                }
            }
            std::sort(face.nodes.begin(), face.nodes.end());
            faces.push_back(face);
        }
    }
    std::sort(faces.begin(), faces.end(),
              [](const Face& a, const Face& b) { return a.nodes < b.nodes; });
    std::vector<std::size_t> parent(elements.size());
    std::iota(parent.begin(), parent.end(), std::size_t{0});
    const auto root = [&](std::size_t e) {
        while (parent[e] != e) {
            e = parent[e] = parent[parent[e]];
        }
        return e;
    };
    for (std::size_t f = 1; f < faces.size(); ++f) {
        if (faces[f].nodes == faces[f - 1].nodes) {
            parent[root(faces[f].element)] = root(faces[f - 1].element);
        }
    }
    std::vector<std::size_t> size(elements.size(), 0);
    for (std::size_t e = 0; e < elements.size(); ++e) {
        ++size[root(e)];
    }
    if (std::none_of(size.begin(), size.end(),
                     [](std::size_t n) { return n >= kSmallestPart; })) {
        return 0; // a tiny mesh is all there is
    }
    std::size_t write = 0;
    for (std::size_t e = 0; e < elements.size(); ++e) {
        if (size[root(e)] >= kSmallestPart) {
            if (write != e) {
                elements[write] = std::move(elements[e]);
            }
            ++write;
        }
    }
    const std::size_t dropped = elements.size() - write;
    elements.resize(write);
    return dropped;
}

std::size_t NodalMesh::compact_unused_nodes() {
    if (nodes.empty()) {
        return 0;
    }
    std::vector<char> used(nodes.size(), 0);
    for (const auto& el : elements) {
        for (const auto ni : el.nodes) {
            if (ni < used.size()) {
                used[ni] = 1;
            }
        }
    }
    std::vector<std::uint32_t> remap(nodes.size(), std::uint32_t(-1));
    std::vector<Eigen::Vector3d> compact;
    compact.reserve(nodes.size());
    for (std::size_t i = 0; i < nodes.size(); ++i) {
        if (!used[i]) {
            continue;
        }
        remap[i] = static_cast<std::uint32_t>(compact.size());
        compact.push_back(nodes[i]);
    }
    const std::size_t removed = nodes.size() - compact.size();
    if (removed == 0) {
        return 0;
    }
    for (auto& el : elements) {
        for (auto& ni : el.nodes) {
            ni = remap[ni];
        }
    }
    nodes = std::move(compact);
    return removed;
}

void NodalMesh::check_validity() const {
    const auto n = static_cast<std::uint32_t>(nodes.size());
    for (std::size_t e = 0; e < elements.size(); ++e) {
        const auto& element = elements[e];
        if (element.type == ElementType::kPolyVem) {
            if (element.nodes.size() < 4) {
                throw FeaError(std::format("poly VEM element {} has fewer than 4 nodes", e));
            }
            if (element.faces.size() < 4) {
                throw FeaError(std::format("poly VEM element {} has fewer than 4 faces", e));
            }
        } else {
            const auto expected = static_cast<std::size_t>(element_num_nodes(element.type));
            if (element.nodes.size() != expected) {
                throw FeaError(std::format("element {} has {} nodes, expected {}", e,
                                           element.nodes.size(), expected));
            }
        }
        for (const auto node : element.nodes) {
            if (node >= n) {
                throw FeaError(
                    std::format("element {} references out-of-range node {}", e, node));
            }
        }
        for (const auto& face : element.faces) {
            for (const auto li : face) {
                if (li >= element.nodes.size()) {
                    throw FeaError(std::format(
                        "element {} face references local index {} out of range", e, li));
                }
            }
        }
    }
}

} // namespace polymesh::fea
