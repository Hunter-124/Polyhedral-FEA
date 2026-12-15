// SPDX-License-Identifier: BSD-3-Clause
#include "canvas.hpp"

#include <QMouseEvent>
#include <QOpenGLExtraFunctions>
#include <QWheelEvent>

#include <algorithm>

#if defined(_WIN32)
// GLAD's C entry point. Keep its GL macro definitions out of Qt's GL headers.
extern "C" int gladLoadGL(void);
#endif

namespace polymesh::gui::studio {

void Canvas::initializeGL() {
#if defined(_WIN32)
    if (!gladLoadGL()) {
        qFatal("Unable to load OpenGL 3.3");
    }
#endif
    view_.init();
    // Fit explicitly. An implicit refit during the first result draw would
    // project the annotations with a different camera than the field.
    view_.set_camera_locked(true);
    setMouseTracking(true);
    refresh(true);
}

void Canvas::refresh(bool new_model) {
    cache_markers();
    upload_model_ |= new_model;
    upload_output_ = true;
    update_colors_ = true;
    update();
}

void Canvas::select(int face) {
    selected = face;
    update_colors_ = true;
    update();
}

void Canvas::fit() {
    if (!model || height() <= 0) {
        return;
    }
    Eigen::Vector3d low = model->bbox_min;
    Eigen::Vector3d high = model->bbox_max;
    if (result && mode != DisplayMode::kSetup && deformation > 0.0f) {
        const auto& nodes = result->volume_mesh.nodes;
        for (std::size_t i = 0; i < nodes.size(); ++i) {
            const auto base = 3 * static_cast<Eigen::Index>(i);
            const Eigen::Vector3d p =
                nodes[i] + deformation * result->displacement.segment<3>(base);
            low = low.cwiseMin(p);
            high = high.cwiseMax(p);
        }
    }
    view_.camera.fit_oriented(low, high, 0.76f,
                              static_cast<float>(width()) / static_cast<float>(height()));
    update();
}

void Canvas::orient(float yaw, float pitch) {
    view_.camera.set_orbit(yaw, pitch);
    fit();
}

double Canvas::maximum() const {
    if (result) {
        if (mode == DisplayMode::kResultsVonMises) {
            return result->max_von_mises;
        }
        if (mode == DisplayMode::kResultsDisplacement) {
            return result->max_displacement;
        }
        if (mode == DisplayMode::kResultsError) {
            return result->max_nodal_eta;
        }
    }
    return 1.0;
}

void Canvas::paintGL() {
    if (upload_model_ && model) {
        view_.set_model(*model);
        orient(0.85f, 0.55f);
        upload_model_ = false;
    }
    if (update_colors_ && model) {
        view_.update_overlays(*model, setup, selected, -1);
        update_colors_ = false;
    }
    if (upload_output_) {
        if (mesh) {
            view_.set_mesh(*mesh);
        }
        if (result) {
            view_.set_result(*result);
            fit();
        }
        upload_output_ = false;
    }
    const int w = qRound(width() * devicePixelRatioF());
    const int h = qRound(height() * devicePixelRatioF());
    view_.render(w, h, mode, deformation, static_cast<float>(std::max(maximum(), 1e-30)),
                 wireframe, false);
    auto* gl = context()->extraFunctions();
    gl->glBindFramebuffer(GL_READ_FRAMEBUFFER, view_.framebuffer());
    gl->glBindFramebuffer(GL_DRAW_FRAMEBUFFER, defaultFramebufferObject());
    gl->glBlitFramebuffer(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    gl->glBindFramebuffer(GL_FRAMEBUFFER, defaultFramebufferObject());
    gl->glDisable(GL_DEPTH_TEST);
    draw_annotations();
}

void Canvas::mousePressEvent(QMouseEvent* e) {
    last_ = e->position();
    dragged_ = false;
}

void Canvas::mouseMoveEvent(QMouseEvent* e) {
    if (!e->buttons()) {
        setCursor(marker_at(e->position()) >= 0 ? Qt::PointingHandCursor : Qt::ArrowCursor);
        return;
    }
    const QPointF d = e->position() - last_;
    if (!dragged_ && d.manhattanLength() < 4) {
        return;
    }
    dragged_ = true;
    last_ = e->position();
    const float dx = static_cast<float>(d.x());
    const float dy = static_cast<float>(d.y());
    if (e->buttons().testFlag(Qt::MiddleButton) ||
        e->modifiers().testFlag(Qt::ShiftModifier)) {
        view_.camera.pan(dx, dy, static_cast<float>(height()));
    } else {
        view_.camera.orbit(dx, dy);
    }
    update();
}

void Canvas::mouseReleaseEvent(QMouseEvent* e) {
    if (!dragged_ && model && e->button() == Qt::LeftButton) {
        if (const int face = marker_at(e->position()); face >= 0) {
            on_pick(face);
            return;
        }
        if (mode != DisplayMode::kSetup) {
            return;
        }
        const auto w = static_cast<float>(width());
        const auto h = static_cast<float>(height());
        on_pick(view_
                    .pick_region(*model, static_cast<float>(e->position().x()) / w,
                                 static_cast<float>(e->position().y()) / h, w / h)
                    .value_or(-1));
    }
}

void Canvas::wheelEvent(QWheelEvent* e) {
    view_.camera.dolly(static_cast<float>(e->angleDelta().y()) / 120.0f);
    update();
}

} // namespace polymesh::gui::studio
