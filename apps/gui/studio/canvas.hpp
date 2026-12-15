// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include "viewport.hpp"

#include <QLineF>
#include <QOpenGLWidget>

#include <functional>
#include <vector>

namespace polymesh::gui::studio {

// GL uploads are deferred until paintGL, when the correct context is current.
// Only the UI thread owns this state. SolveJob works on its own snapshots.
class Canvas final : public QOpenGLWidget {
  public:
    std::optional<Model> model;
    SimSetup setup;
    std::optional<SolveResult> result;
    std::optional<VolumeMeshOutput> mesh;
    DisplayMode mode = DisplayMode::kSetup;
    int selected = -1;
    bool wireframe = false;
    bool show_conditions = true;
    float deformation = 0.0f;
    std::function<void(int)> on_pick;

    void refresh(bool new_model = false);
    void select(int face);
    void fit();
    void orient(float yaw, float pitch);
    double maximum() const;

  private:
    void initializeGL() override;
    void paintGL() override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void wheelEvent(QWheelEvent* event) override;
    void cache_markers();
    void draw_annotations();

    struct Marker {
        int face;
        Eigen::Vector3d position;
        std::optional<std::uint32_t> node;
    };
    std::vector<Marker> markers_;
    struct MarkerHit {
        QRectF label;
        QLineF symbol;
        int face;
    };
    std::vector<MarkerHit> marker_hits_;
    int marker_at(QPointF point) const;

    Viewport view_;
    QPointF last_;
    bool dragged_ = false;
    bool upload_model_ = false;
    bool upload_output_ = false;
    bool update_colors_ = false;
};

} // namespace polymesh::gui::studio
