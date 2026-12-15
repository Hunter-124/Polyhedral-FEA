// SPDX-License-Identifier: BSD-3-Clause
#include "canvas.hpp"
#include "mesh/surface_project.hpp"

#include <Eigen/Geometry>
#include <QOpenGLPaintDevice>
#include <QPainter>

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>

namespace polymesh::gui::studio {
namespace {

const QColor ink(17, 23, 33);
const QColor green(99, 236, 166);
const QColor red(255, 112, 93);

QString force_text(const Eigen::Vector3d& force) {
    QString direction;
    for (int i = 0; i < 3; ++i) {
        if (force[i] != 0) {
            direction += force[i] < 0 ? "−" : "+";
            direction += "XYZ"[i];
        }
    }
    return QString("%1 N  %2").arg(force.norm(), 0, 'g', 5).arg(direction);
}

void draw_support(QPainter& p, QPointF anchor) {
    p.save();
    p.translate(anchor);
    p.setBrush(ink);
    p.setPen(QPen(green, 2));
    p.drawPolygon(QPolygonF{{0, 0}, {-10, 14}, {10, 14}});
    p.drawLine(-14, 14, 14, 14);
    for (int x = -9; x <= 12; x += 7) {
        p.drawLine(x, 15, x - 4, 20);
    }
    p.drawEllipse(QPointF(), 4, 4);
    p.restore();
}

QLineF draw_load(QPainter& p, QPointF anchor, const Eigen::Vector3f& eye_force) {
    QLineF symbol(anchor, anchor);
    p.save();
    p.translate(anchor);
    p.setPen(QPen(red, 2.5));
    p.setBrush(ink);
    // A load normal to the screen points toward (dot) or away (cross).
    const double length = eye_force.head<2>().norm();
    if (length < 0.05) {
        p.drawEllipse(QPointF(), 10, 10);
        if (eye_force.z() > 0) {
            p.setBrush(red);
            p.drawEllipse(QPointF(), 2, 2);
        } else {
            p.drawLine(-4, -4, 4, 4);
            p.drawLine(-4, 4, 4, -4);
        }
    } else {
        const QPointF d(eye_force.x() / length, -eye_force.y() / length);
        const QPointF n(-d.y(), d.x());
        const QPointF end = d * 65;
        symbol.setP2(anchor + end);
        const QPointF base = end - d * 16;
        p.setPen(QPen(ink, 7));
        p.drawLine(QPointF(), base);
        p.setPen(QPen(red, 4));
        p.drawLine(QPointF(), base);
        p.setPen(QPen(ink, 1.5));
        p.setBrush(red);
        p.drawPolygon(QPolygonF{end, base + n * 8, base - n * 8});
        p.setBrush(ink);
        p.setPen(QPen(red, 2.5));
        p.drawEllipse(QPointF(), 5, 5);
    }
    p.restore();
    return symbol;
}

} // namespace

void Canvas::cache_markers() {
    markers_.clear();
    marker_hits_.clear();
    if (!model || (setup.fixtures.empty() && setup.loads.empty())) {
        return;
    }

    struct Face {
        Eigen::Vector3d sum = Eigen::Vector3d::Zero();
        double weight = 0;
        std::vector<std::size_t> triangles;
    };
    std::map<int, Face> faces;
    const auto& surface = model->surface;
    for (std::size_t t = 0; t < surface.triangles.size(); ++t) {
        const int id = model->triangle_region[t];
        if (!setup.fixtures.contains(id) && !setup.loads.contains(id)) {
            continue;
        }
        const auto [i, j, k] = surface.triangles[t];
        const auto& a = surface.vertices[i];
        const auto& b = surface.vertices[j];
        const auto& c = surface.vertices[k];
        const double weight = (b - a).cross(c - a).norm();
        if (weight > 0) {
            auto& face = faces[id];
            face.sum += weight * (a + b + c) / 3;
            face.weight += weight;
            face.triangles.push_back(t);
        }
    }

    // Project the area centroid back to this face, including on parts with holes.
    geom::TriSurface triangle;
    triangle.vertices.resize(3);
    triangle.triangles.push_back({0, 1, 2});
    for (const auto& [id, face] : faces) {
        const Eigen::Vector3d center = face.sum / face.weight;
        Marker marker{id, center, std::nullopt};
        double nearest = std::numeric_limits<double>::infinity();
        for (auto t : face.triangles) {
            for (std::size_t i = 0; i < 3; ++i) {
                triangle.vertices[i] = surface.vertices[surface.triangles[t][i]];
            }
            const auto hit = polymesh::mesh::closest_on_surface(triangle, center);
            if (hit.distance < nearest) {
                nearest = hit.distance;
                marker.position = hit.point;
            }
        }
        // Follow an actual node of this boundary on the deformed result.
        if (result && result->boundary_region_nodes.contains(id)) {
            nearest = std::numeric_limits<double>::infinity();
            const auto& nodes = result->volume_mesh.nodes;
            for (auto node : result->boundary_region_nodes.at(id)) {
                if (node < nodes.size()) {
                    const double d = (nodes[node] - marker.position).squaredNorm();
                    if (d < nearest) {
                        nearest = d;
                        marker.node = node;
                    }
                }
            }
        }
        markers_.push_back(marker);
    }
}

int Canvas::marker_at(QPointF point) const {
    if (show_conditions) {
        for (auto it = marker_hits_.rbegin(); it != marker_hits_.rend(); ++it) {
            const auto& line = it->symbol;
            const QPointF d = line.p2() - line.p1();
            const double t = QPointF::dotProduct(point - line.p1(), d) /
                             std::max(1.0, QPointF::dotProduct(d, d));
            if (it->label.contains(point) ||
                QLineF(point, line.pointAt(std::clamp(t, 0.0, 1.0))).length() <= 11) {
                return it->face;
            }
        }
    }
    return -1;
}

void Canvas::draw_annotations() {
    marker_hits_.clear();
    const bool solved =
        result && mode != DisplayMode::kSetup && mode != DisplayMode::kMeshPreview;
    if (!model || width() <= 0 || height() <= 0 ||
        (!solved && (!show_conditions || markers_.empty()))) {
        return;
    }
    QOpenGLPaintDevice surface(size() * devicePixelRatioF());
    surface.setDevicePixelRatio(devicePixelRatioF());
    QPainter painter(&surface);
    painter.setRenderHint(QPainter::Antialiasing);
    auto type = font();
    type.setPixelSize(13);
    type.setWeight(QFont::Medium);
    painter.setFont(type);
    auto badge = [&](QRectF box, const QString& text, QColor color) {
        painter.setPen(QPen(color.darker(200), 1));
        painter.setBrush(ink);
        painter.drawRoundedRect(box, 6, 6);
        painter.setPen(color);
        painter.drawText(box, Qt::AlignCenter, text);
    };
    auto label_width = [&](const QString& text) {
        return painter.fontMetrics().horizontalAdvance(text) + 24.0;
    };
    if (solved) {
        const auto title = deformation > 0
                               ? QString("Deformation  %1×").arg(deformation, 0, 'g', 7)
                               : QString("Undeformed");
        badge({16, 16, label_width(title), 30}, title, QColor(235, 240, 250));
    }
    if (!show_conditions) {
        return;
    }
    const Eigen::Matrix4f eye = view_.camera.view();
    const Eigen::Matrix4f transform =
        view_.camera.projection(static_cast<float>(width()) / static_cast<float>(height())) *
        eye;
    for (const auto& marker : markers_) {
        Eigen::Vector3d point = marker.position;
        if (solved && marker.node) {
            const auto node = *marker.node;
            point = result->volume_mesh.nodes[node] +
                    deformation *
                        result->displacement.segment<3>(3 * static_cast<Eigen::Index>(node));
        }
        const Eigen::Vector4f clip = transform * point.cast<float>().homogeneous();
        if (clip.w() <= 0 || clip.head<3>().cwiseAbs().maxCoeff() > clip.w()) {
            continue;
        }
        const QPointF anchor((1.0 + clip.x() / clip.w()) * width() / 2,
                             (1.0 - clip.y() / clip.w()) * height() / 2);
        const auto load = setup.loads.find(marker.face);
        const bool fixed = load == setup.loads.end();
        const auto color = fixed ? green : red;
        const auto title = QString("%1   ·   Face %2")
                               .arg(fixed ? QString("Fixed") : force_text(load->second.force))
                               .arg(marker.face);
        const double w = label_width(title);
        const double x = anchor.x() < width() / 2 ? anchor.x() - w - 30 : anchor.x() + 30;
        const double top = solved ? 56 : 10;
        const double bottom = std::max(top, height() - 40.0);
        QRectF box(std::clamp(x, 10.0, std::max(10.0, width() - w - 10)), 0, w, 30);
        // Try alternate rows when adjacent faces project to the same spot.
        for (int i = 0; i <= height() / 34 + 2; ++i) {
            const double y = anchor.y() + (i % 2 ? 38 : -68) + (i % 2 ? 34 : -34) * (i / 2);
            box.moveTop(std::clamp(y, top, bottom));
            if (std::none_of(marker_hits_.begin(), marker_hits_.end(), [&](const auto& hit) {
                    return hit.label.intersects(box.adjusted(-4, -4, 4, 4));
                })) {
                break;
            }
        }
        painter.setPen(QPen(ink, 3));
        painter.drawLine(anchor, box.center());
        painter.setPen(QPen(color, 1.5));
        painter.drawLine(anchor, box.center());
        QLineF symbol(anchor, anchor + QPointF(0, 14));
        if (fixed) {
            draw_support(painter, anchor);
        } else {
            symbol = draw_load(painter, anchor,
                               eye.block<3, 3>(0, 0) *
                                   load->second.force.normalized().cast<float>());
        }
        badge(box, title, color);
        marker_hits_.push_back({box, symbol, marker.face});
    }
}

} // namespace polymesh::gui::studio
