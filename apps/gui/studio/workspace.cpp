// SPDX-License-Identifier: BSD-3-Clause
#include "workspace.hpp"
#include "fea/vtu.hpp"

#include <QCloseEvent>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFileDialog>
#include <QLabel>
#include <QMessageBox>
#include <QMimeData>
#include <QProgressBar>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QStackedWidget>
#include <QTemporaryDir>

#include <algorithm>

namespace polymesh::gui::studio {

void Workspace::choose() {
    const auto filter = "Geometry (*.step *.stp *.brep *.brp)";
    open(QFileDialog::getOpenFileName(this, "Open model in metres", {}, filter));
}

void Workspace::example() {
    QTemporaryDir dir;
    const auto path = dir.filePath("plate+hole.step");
    if (!dir.isValid() || !QFile::copy(":/bench/geometries/public/plate+hole.step", path)) {
        QMessageBox::warning(this, "Example unavailable",
                             "Could not prepare the example file.");
        return;
    }
    open(path, true);
}

void Workspace::open(const QString& path, bool demo) {
    if (path.isEmpty() || timer_.isActive()) {
        return;
    }
    try {
        view_->model = Model::load(path.toStdString());
    } catch (const std::exception& e) {
        QMessageBox::warning(this, "Could not open model", QString::fromUtf8(e.what()));
        return;
    }
    const auto& model = *view_->model;
    auto& setup = view_->setup;
    setup.fixtures.clear();
    setup.loads.clear();
    size_->setValue(0);
    if (demo) {
        // The exact CAD bounds include a kernel tolerance. Use a small
        // relative band around each end of this bundled part.
        const double band = (model.bbox_max.x() - model.bbox_min.x()) * 1e-4;
        size_->setValue(0.006);
        for (std::size_t t = 0; t < model.surface.triangles.size(); ++t) {
            bool left = true;
            bool right = true;
            for (auto v : model.surface.triangles[t]) {
                const auto x = model.surface.vertices[v].x();
                left &= x <= model.bbox_min.x() + band;
                right &= x >= model.bbox_max.x() - band;
            }
            const int face = model.triangle_region[t];
            if (left) {
                setup.fixtures.insert(face);
            } else if (right) {
                setup.loads[face].force = {0, 0, -1000};
            }
        }
    }
    file_->setText(QFileInfo(path).fileName());
    file_->setToolTip(demo ? "Example plate" : path);
    info_->setText(QString("%1 faces    /    %2 triangles")
                       .arg(model.region_count)
                       .arg(model.surface.triangles.size()));
    faces_->clear();
    faces_->addItem("Select a face");
    for (int i = 0; i < model.region_count; ++i) {
        const auto suffix = setup.fixtures.contains(i) ? "   /   Fixed"
                            : setup.loads.contains(i)  ? "   /   Force"
                                                       : "";
        faces_->addItem(QString("Face %1%2").arg(i).arg(suffix));
    }
    pages_->setCurrentIndex(1);
    hint_->setText("Drag to orbit    /    Shift + drag to pan    /    Scroll to zoom");
    view_->select(-1);
    invalidate();
    view_->refresh(true);
    sidebar_->verticalScrollBar()->setValue(0);
    status_->setText(demo ? "Fixed at min X. Applied -1000 N along Z at max X."
                          : "Select a face to assign a fixed support or a force.");
}

void Workspace::select_face(int face) {
    view_->select(face);
    faces_->setCurrentIndex(face + 1);
    const auto& loads = view_->setup.loads;
    if (const auto it = loads.find(face); it != loads.end()) {
        for (int i = 0; i < 3; ++i) {
            QSignalBlocker block(force_[i]);
            force_[i]->setValue(it->second.force[i]);
        }
    }
    sync();
}

void Workspace::assign(Assignment type) {
    const int face = view_->selected;
    if (face < 0) {
        return;
    }
    const Eigen::Vector3d force(force_[0]->value(), force_[1]->value(), force_[2]->value());
    if (type == Assignment::Force && force.isZero()) {
        status_->setText("Enter a nonzero force before applying it.");
        return;
    }
    auto& setup = view_->setup;
    setup.fixtures.erase(face);
    setup.loads.erase(face);
    if (type == Assignment::Fix) {
        setup.fixtures.insert(face);
    } else if (type == Assignment::Force) {
        setup.loads[face].force = force;
    }
    const auto suffix = type == Assignment::Fix     ? "   /   Fixed"
                        : type == Assignment::Force ? "   /   Force"
                                                    : "";
    faces_->setItemText(face + 1, QString("Face %1%2").arg(face).arg(suffix));
    view_->select(-1);
    faces_->setCurrentIndex(0);
    invalidate();
    view_->refresh();
}

void Workspace::invalidate() {
    view_->mesh.reset();
    view_->result.reset();
    deformation_->setValue(0);
    {
        QSignalBlocker block(fields_);
        fields_->clear();
        fields_->addItem("Geometry", static_cast<int>(DisplayMode::kSetup));
    }
    show_field();
    if (view_->model) {
        status_->setToolTip({});
        status_->setText(solve_->isEnabled()
                             ? "Ready to solve."
                             : "Assign a support and a load on different faces.");
    }
}

void Workspace::sync() {
    const bool loaded = view_->model.has_value();
    const bool busy = timer_.isActive();
    const auto& setup = view_->setup;
    const int face = view_->selected;
    open_->setEnabled(!busy);
    rail_->setEnabled(!busy);
    cancel_->setVisible(busy);
    cancel_->setEnabled(!job_.cancel_requested());
    progress_->setVisible(busy);
    const bool geometry = view_->mode == DisplayMode::kSetup;
    const bool reviewing = view_->result.has_value() && !geometry;
    const bool has_output = view_->result || view_->mesh;
    mesh_->setVisible(loaded && !busy && !has_output);
    export_->setVisible(reviewing && !busy);
    navigate_->setVisible(has_output && !busy);
    navigate_->setText(geometry ? (view_->result ? "Back to results" : "Back to mesh")
                                : "Edit simulation");
    navigate_->setToolTip(geometry
                              ? "Return without running again"
                              : "Edit material, supports, loads, mesh and solver settings");
    solve_->setVisible(loaded && !busy && !reviewing);
    const auto load = setup.loads.find(face);
    const bool pending =
        geometry && load != setup.loads.end() &&
        load->second.force !=
            Eigen::Vector3d(force_[0]->value(), force_[1]->value(), force_[2]->value());
    const bool ready = !setup.fixtures.empty() && !setup.loads.empty() && !pending;
    solve_->setEnabled(ready);
    solve_->setToolTip(pending ? "Choose Apply force to save the edited load."
                       : ready
                           ? "Run linear static analysis (Ctrl+Enter)"
                           : "Assign at least one support and one load on different faces.");
    fix_->setEnabled(face >= 0 && !setup.fixtures.contains(face));
    apply_->setEnabled(face >= 0 && (load == setup.loads.end() || pending));
    clear_->setEnabled(setup.fixtures.contains(face) || setup.loads.contains(face));
    counts_->setText(pending ? "Choose Apply force to save the edited load."
                             : QString("%1 fixed    /    %2 loaded")
                                   .arg(setup.fixtures.size())
                                   .arg(setup.loads.size()));
    conditions_->setEnabled(geometry);
    conditions_->setToolTip(geometry ? ""
                                     : "Choose Edit simulation to change supports and loads.");
    results_->setVisible(reviewing);
    inputs_->setVisible(!reviewing);
}

void Workspace::show_field() {
    view_->mode = static_cast<DisplayMode>(fields_->currentData().toInt());
    if (view_->mode != DisplayMode::kSetup) {
        last_field_ = fields_->currentIndex();
    }
    if (view_->result) {
        const auto& r = *view_->result;
        stats_->setText(QString("Peak stress    %1 MPa\nMax displacement    %2 mm")
                            .arg(r.max_von_mises / 1e6, 0, 'g', 5)
                            .arg(r.max_displacement * 1e3, 0, 'g', 5));
        const bool stress = view_->mode == DisplayMode::kResultsVonMises;
        const bool displacement = view_->mode == DisplayMode::kResultsDisplacement;
        const auto unit = stress ? " MPa" : displacement ? " mm" : "";
        const auto factor = stress ? 1e-6 : displacement ? 1e3 : 1.0;
        const bool degraded = r.solver_note.find("TARGET NOT MET") != std::string::npos;
        details_->setText(
            QString("%1\n%2 elements    /    %3 nodes\n%4 fixed    /    %5 loaded\n\n%6")
                .arg(materials_->currentText())
                .arg(r.volume_mesh.elements.size())
                .arg(r.volume_mesh.nodes.size())
                .arg(view_->setup.fixtures.size())
                .arg(view_->setup.loads.size())
                .arg(degraded
                         ? "CG missed its target. Check Solver details before using results."
                         : "Shape scale affects the display only."));
        scale_->setText(QString("%1    0 to %2%3")
                            .arg(fields_->currentText())
                            .arg(view_->maximum() * factor, 0, 'g', 5)
                            .arg(unit));
    }
    sync();
    if (view_->result || view_->mesh) {
        sidebar_->verticalScrollBar()->setValue(0);
        if (view_->mode == DisplayMode::kSetup) {
            status_->setText("Editing simulation. Changes clear the current output.");
        } else {
            status_->setText("Click a support or load marker to edit it.");
        }
    }
    view_->update();
}

void Workspace::auto_deformation() {
    if (!view_->result || !view_->model) {
        return;
    }
    // Match the desktop Study view: aim for a visible 4% of the part diagonal.
    const double peak = view_->result->max_displacement;
    const double diagonal = (view_->model->bbox_max - view_->model->bbox_min).norm();
    deformation_->setValue(peak > 1e-30 ? std::clamp(0.04 * diagonal / peak, 1.0, 1e9) : 1.0);
}

void Workspace::run(bool mesh_only) {
    if (timer_.isActive() || !view_->model) {
        return;
    }
    invalidate();
    auto& setup = view_->setup;
    setup.youngs_modulus = young_->value() * 1e9;
    setup.poissons_ratio = poisson_->value();
    setup.mesh_size = size_->value();
    setup.mesher = static_cast<pipeline::VolumeMesher>(meshers_->currentData().toInt());
    setup.solve_method = static_cast<fea::SolveMethod>(methods_->currentData().toInt());
    setup.adapt_passes = passes_->value();
    if (mesh_only) {
        job_.start_mesh(*view_->model, setup);
    } else {
        job_.start(*view_->model, setup);
    }
    timer_.start(100);
    progress_->setValue(0);
    sync();
    poll();
}

void Workspace::poll() {
    using State = SolveJob::State;
    const auto state = job_.state();
    const auto message = QString::fromStdString(job_.status_text());
    status_->setText(message);
    status_->setToolTip(message);
    if (state == State::kMeshing || state == State::kSolving) {
        progress_->setValue(qRound(100 * job_.progress().phase_frac));
        return;
    }
    timer_.stop();
    if (state == State::kMeshDone) {
        view_->mesh = job_.take_mesh();
        fields_->addItem("Mesh", static_cast<int>(DisplayMode::kMeshPreview));
    } else if (state == State::kDone) {
        view_->result = job_.take_result();
        auto_deformation();
        fields_->addItem("von Mises stress", static_cast<int>(DisplayMode::kResultsVonMises));
        fields_->addItem("Displacement", static_cast<int>(DisplayMode::kResultsDisplacement));
        if (!view_->result->nodal_eta.empty()) {
            fields_->addItem("ZZ error", static_cast<int>(DisplayMode::kResultsError));
        }
        status_->setToolTip(QString::fromStdString(view_->result->solver_note));
    } else {
        job_.clear_failure();
        sync();
        if (state == State::kFailed) {
            QMessageBox::warning(this, "Study failed", message);
        }
        return;
    }
    view_->refresh();
    fields_->setCurrentIndex(1);
}

void Workspace::save() {
    if (!view_->result) {
        return;
    }
    const auto path = QFileDialog::getSaveFileName(this, "Export results", "result.vtu",
                                                   "VTK unstructured grid (*.vtu)");
    if (path.isEmpty()) {
        return;
    }
    const auto& r = *view_->result;
    try {
        std::vector<fea::VtuPointData> points{{"von_Mises", r.von_mises, {}},
                                              {"displacement", {}, r.displacement}};
        if (!r.nodal_eta.empty()) {
            points.push_back({"ZZ_eta", r.nodal_eta, {}});
        }
        fea::write_vtu(std::filesystem::path(path.toStdU16String()), r.volume_mesh, points,
                       {{"quality", fea::tet4_cell_quality(r.volume_mesh)}});
        status_->setText("Saved " + path);
    } catch (const std::exception& e) {
        QMessageBox::warning(this, "Export failed", QString::fromUtf8(e.what()));
    }
}

void Workspace::dragEnterEvent(QDragEnterEvent* e) {
    if (!timer_.isActive() && e->mimeData()->urls().size() == 1 &&
        e->mimeData()->urls().first().isLocalFile()) {
        e->acceptProposedAction();
    }
}

void Workspace::dropEvent(QDropEvent* e) { open(e->mimeData()->urls().first().toLocalFile()); }

void Workspace::closeEvent(QCloseEvent* e) {
    if (timer_.isActive()) {
        job_.request_cancel();
    }
    e->accept();
}

} // namespace polymesh::gui::studio
