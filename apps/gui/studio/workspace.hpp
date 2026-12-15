// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include "canvas.hpp"

#include <QTimer>

class QComboBox;
class QDoubleSpinBox;
class QLabel;
class QPushButton;
class QProgressBar;
class QSpinBox;
class QStackedWidget;
class QScrollArea;

namespace polymesh::gui::studio {

class Workspace final : public QWidget {
  public:
    Workspace();
    void open(const QString& path, bool example = false);

  private:
    void dragEnterEvent(QDragEnterEvent* event) override;
    void dropEvent(QDropEvent* event) override;
    void closeEvent(QCloseEvent* event) override;
    QWidget* welcome();
    QWidget* inspector();
    QWidget* tools();
    void choose();
    void example();
    void save();
    void run(bool mesh_only);
    void poll();
    void invalidate();
    void sync();
    void show_field();
    void auto_deformation();
    void select_face(int face);
    enum class Assignment { Clear, Fix, Force };
    void assign(Assignment type);

    Canvas* view_ = new Canvas;
    QStackedWidget* pages_;
    QScrollArea* sidebar_;
    QWidget* rail_;
    QWidget* inputs_;
    QWidget* conditions_;
    QWidget* results_;
    QLabel* file_;
    QLabel* info_;
    QLabel* status_;
    QLabel* counts_;
    QLabel* stats_;
    QLabel* scale_;
    QLabel* details_;
    QLabel* hint_;
    QPushButton* open_;
    QPushButton* navigate_;
    int last_field_ = 1;
    QPushButton* solve_;
    QPushButton* mesh_;
    QPushButton* export_;
    QPushButton* cancel_;
    QPushButton* fix_;
    QPushButton* apply_;
    QPushButton* clear_;
    QProgressBar* progress_;
    QComboBox* faces_;
    QComboBox* fields_;
    QComboBox* materials_;
    QComboBox* meshers_;
    QComboBox* methods_;
    QDoubleSpinBox* young_;
    QDoubleSpinBox* poisson_;
    QDoubleSpinBox* size_;
    QDoubleSpinBox* force_[3];
    QDoubleSpinBox* deformation_;
    QSpinBox* passes_;
    SolveJob job_;
    QTimer timer_;
};

} // namespace polymesh::gui::studio
