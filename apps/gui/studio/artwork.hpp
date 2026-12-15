// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include "colormap.hpp"

#include <QPainter>
#include <QWidget>

#include <cmath>
#include <numbers>

namespace polymesh::gui::studio {

// Draw the same faceted ring at icon and illustration sizes, in logical pixels.
inline void draw_ring(QPainter& p, const QRectF& area, bool detail) {
    p.save();
    p.setRenderHint(QPainter::Antialiasing);
    p.translate(area.center());
    const qreal scale = std::min(area.width(), area.height()) / 184;
    p.scale(scale, scale);
    const auto point = [](int i, double radius, double height) {
        const double angle = (i + 0.5) * std::numbers::pi / 3.0;
        return QPointF(radius * std::cos(angle), radius * std::sin(angle) * 0.63 + height);
    };
    const auto face = [&](QPointF a, QPointF b, QPointF c, QPointF d, QColor fill) {
        p.setPen(Qt::NoPen);
        p.setBrush(fill);
        p.drawPolygon(QPolygonF{a, b, c, d});
        if (detail) {
            p.setPen(QPen(QColor(40, 27, 22, 145), 0.9));
            p.setBrush(Qt::NoBrush);
            p.drawPolygon(QPolygonF{a, b, c, d});
            const QPointF mid = (a + b + c + d) * 0.25;
            for (const QPointF& corner : {a, b, c, d}) {
                p.drawLine(corner, mid);
            }
            p.setBrush(QColor("#ffe1bb"));
            p.drawEllipse(mid, 1.6, 1.6);
        }
    };
    for (int i = 0; i < 6; ++i) {
        const int j = i + 1;
        if (i == 0 || i == 1) {
            face(point(i, 102, -24), point(j, 102, -24), point(j, 102, 24), point(i, 102, 24),
                 i == 0 ? "#fa841b" : "#bd4c11");
        } else if (i == 3 || i == 4) {
            face(point(i, 45, -24), point(j, 45, -24), point(j, 45, 24), point(i, 45, 24),
                 i == 3 ? "#833416" : "#c55c1d");
        }
    }
    for (int i = 0; i < 6; ++i) {
        face(point(i, 102, -24), point(i + 1, 102, -24), point(i + 1, 45, -24),
             point(i, 45, -24), i % 2 ? "#ffaf54" : "#ff982f");
    }
    p.restore();
}

class Welcome final : public QWidget {
    void paintEvent(QPaintEvent*) override {
        QPainter p(this);
        const auto center = rect().center();
        QRadialGradient bg(center, width() * 0.64);
        bg.setColorAt(0, QColor("#222c3b"));
        bg.setColorAt(1, QColor("#10141b"));
        p.fillRect(rect(), bg);
        p.setPen(QColor(171, 195, 225, 34));
        for (int x = center.x() % 24; x < width(); x += 24) {
            for (int y = center.y() % 24; y < height(); y += 24) {
                p.drawPoint(x, y);
            }
        }
        draw_ring(p, QRectF(center.x() - 90, center.y() - 194, 180, 180), true);
    }
};

class Legend final : public QWidget {
    void paintEvent(QPaintEvent*) override {
        QPainter p(this);
        QLinearGradient ramp(0, 0, width(), 0);
        for (int i = 0; i <= 64; ++i) {
            const auto c = fea_colormap(static_cast<float>(i) / 64.0f);
            ramp.setColorAt(i / 64.0, QColor::fromRgbF(c[0], c[1], c[2]));
        }
        p.fillRect(rect(), ramp);
    }
};

} // namespace polymesh::gui::studio
