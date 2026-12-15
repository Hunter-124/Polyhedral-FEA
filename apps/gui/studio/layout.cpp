// SPDX-License-Identifier: BSD-3-Clause
#include "artwork.hpp"
#include "workspace.hpp"

#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QLabel>
#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QScrollArea>
#include <QShortcut>
#include <QSplitter>
#include <QStackedWidget>
#include <QVBoxLayout>

namespace polymesh::gui::studio {
namespace {

QLabel* label(const QString& text, const char* style = "muted") {
    auto* item = new QLabel(text);
    item->setTextFormat(Qt::PlainText);
    item->setObjectName(style);
    return item;
}

QPushButton* button(const QString& text, const char* style = "") {
    auto* item = new QPushButton(text);
    item->setCursor(Qt::PointingHandCursor);
    item->setObjectName(style);
    return item;
}

QDoubleSpinBox* number(double min, double max, int digits, double value) {
    auto* item = new QDoubleSpinBox;
    item->setDecimals(digits);
    item->setRange(min, max);
    item->setValue(value);
    item->setKeyboardTracking(false);
    item->setButtonSymbols(QAbstractSpinBox::NoButtons);
    item->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    return item;
}

QVBoxLayout* section(QVBoxLayout* rail, const QString& index, const QString& title) {
    auto* frame = new QFrame;
    frame->setObjectName("section");
    rail->addWidget(frame);
    auto* layout = new QVBoxLayout(frame);
    layout->setContentsMargins(20, 16, 20, 18);
    layout->setSpacing(10);
    auto* header = new QHBoxLayout;
    header->addWidget(label(index, "overline"));
    header->addWidget(label(title, "sectionTitle"), 1);
    layout->addLayout(header);
    return layout;
}

} // namespace

Workspace::Workspace() {
    setObjectName("studio");
    setWindowTitle("PolyMesh Studio");
    resize(1320, 860);
    setMinimumSize(840, 560);
    setAcceptDrops(true);
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);
    auto* header = new QFrame;
    header->setObjectName("header");
    auto* top = new QHBoxLayout(header);
    top->setContentsMargins(20, 13, 20, 13);
    top->setSpacing(12);
    QPixmap mark(96, 96);
    mark.fill(Qt::transparent);
    QPainter painter(&mark);
    draw_ring(painter, mark.rect(), false);
    painter.end();
    setWindowIcon(QIcon(mark));
    mark.setDevicePixelRatio(3);
    auto* logo = new QLabel;
    logo->setPixmap(mark);
    top->addWidget(logo);
    top->addWidget(label("PolyMesh", "brand"));
    top->addWidget(label("STUDIO", "overline"));
    top->addSpacing(18);
    file_ = label("Linear static analysis");
    file_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    top->addWidget(file_, 1);
    open_ = button("Open model");
    open_->setShortcut(QKeySequence::Open);
    open_->setToolTip("Open geometry (Ctrl+O)");
    connect(open_, &QPushButton::clicked, this, &Workspace::choose);
    mesh_ = button("Preview mesh");
    connect(mesh_, &QPushButton::clicked, this, [this] { run(true); });
    export_ = button("Export VTU");
    connect(export_, &QPushButton::clicked, this, &Workspace::save);
    navigate_ = button("Edit simulation", "navigation");
    connect(navigate_, &QPushButton::clicked, this, [this] {
        fields_->setCurrentIndex(view_->mode == DisplayMode::kSetup ? last_field_ : 0);
    });
    solve_ = button("Run solve", "primary");
    solve_->setShortcut(QKeySequence("Ctrl+Return"));
    connect(solve_, &QPushButton::clicked, this, [this] { run(false); });
    cancel_ = button("Cancel");
    connect(cancel_, &QPushButton::clicked, this, [this] {
        job_.request_cancel();
        cancel_->setEnabled(false);
    });
    for (auto* action : {open_, mesh_, export_, navigate_, solve_, cancel_}) {
        top->addWidget(action);
    }
    root->addWidget(header);

    pages_ = new QStackedWidget;
    pages_->addWidget(welcome());
    auto* split = new QSplitter;
    split->setChildrenCollapsible(false);
    split->setHandleWidth(2);
    sidebar_ = new QScrollArea;
    sidebar_->setWidgetResizable(true);
    sidebar_->setMinimumWidth(340);
    sidebar_->setMaximumWidth(520);
    sidebar_->setWidget(rail_ = inspector());
    split->addWidget(sidebar_);
    auto* scene = new QWidget;
    auto* center = new QVBoxLayout(scene);
    center->setContentsMargins(0, 0, 0, 0);
    center->setSpacing(0);
    center->addWidget(tools());
    center->addWidget(view_, 1);
    split->addWidget(scene);
    split->setSizes({365, 955});
    split->setStretchFactor(1, 1);
    pages_->addWidget(split);
    root->addWidget(pages_, 1);

    progress_ = new QProgressBar;
    progress_->setTextVisible(false);
    progress_->setFixedHeight(4);
    root->addWidget(progress_);
    auto* footer = new QFrame;
    footer->setObjectName("footer");
    auto* bottom = new QHBoxLayout(footer);
    bottom->setContentsMargins(20, 9, 20, 9);
    status_ = label("Ready", "small");
    status_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    bottom->addWidget(status_, 1);
    hint_ = label("Ctrl+O   Open model", "small");
    bottom->addWidget(hint_);
    root->addWidget(footer);
    view_->on_pick = [this](int face) {
        if (timer_.isActive()) {
            return;
        }
        fields_->setCurrentIndex(0);
        select_face(face);
        if (face >= 0) {
            sidebar_->ensureWidgetVisible(conditions_, 0, 12);
        }
    };
    connect(&timer_, &QTimer::timeout, this, &Workspace::poll);
    sync();
}

QWidget* Workspace::welcome() {
    auto* page = new Welcome;
    auto* stack = new QVBoxLayout(page);
    stack->setSpacing(14);
    stack->addStretch();
    stack->addSpacing(190);
    stack->addWidget(label("Start a study", "headline"), 0, Qt::AlignCenter);
    const auto formats = "Drop a STEP or BRep file here. Dimensions are in metres.";
    stack->addWidget(label(formats), 0, Qt::AlignCenter);
    stack->addSpacing(8);
    auto* actions = new QHBoxLayout;
    auto* browse = button("Choose a file", "primary");
    auto* demo = button("Try a loaded plate");
    for (auto* action : {browse, demo}) {
        action->setMinimumHeight(28);
    }
    connect(browse, &QPushButton::clicked, this, &Workspace::choose);
    connect(demo, &QPushButton::clicked, this, &Workspace::example);
    actions->addStretch();
    actions->addWidget(browse);
    actions->addWidget(demo);
    actions->addStretch();
    stack->addLayout(actions);
    stack->addStretch();
    return page;
}

QWidget* Workspace::tools() {
    auto* bar = new QFrame;
    bar->setObjectName("tools");
    auto* row = new QHBoxLayout(bar);
    row->setContentsMargins(10, 9, 10, 9);
    row->setSpacing(5);
    fields_ = new QComboBox;
    fields_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    fields_->setMinimumWidth(160);
    fields_->setMaximumWidth(205);
    fields_->setAccessibleName("Displayed field");
    connect(fields_, &QComboBox::currentIndexChanged, this, &Workspace::show_field);
    row->addWidget(fields_, 3);
    row->addStretch(1);
    auto* markers = button("Markers");
    markers->setToolTip(
        "Show fixed supports and applied loads. Click a label to edit its face.");
    markers->setCheckable(true);
    markers->setChecked(true);
    connect(markers, &QPushButton::toggled, this, [this](bool checked) {
        view_->show_conditions = checked;
        view_->update();
    });
    row->addWidget(markers);
    auto* wire = button("Edges");
    wire->setToolTip("Show mesh edges");
    wire->setCheckable(true);
    connect(wire, &QPushButton::toggled, this, [this](bool checked) {
        view_->wireframe = checked;
        view_->update();
    });
    row->addWidget(wire);
    auto* angle = new QComboBox;
    angle->addItems({"Isometric", "Front", "Side", "Top"});
    connect(angle, &QComboBox::activated, this, [this](int index) {
        constexpr float angles[][2] = {{0.85f, 0.55f}, {0, 0}, {1.5708f, 0}, {0, 1.55f}};
        view_->orient(angles[index][0], angles[index][1]);
    });
    row->addWidget(angle);
    auto* fit = button("Fit");
    fit->setShortcut(QKeySequence("F"));
    fit->setToolTip("Fit geometry to the viewport (F)");
    connect(fit, &QPushButton::clicked, view_, &Canvas::fit);
    row->addWidget(fit);
    return bar;
}

QWidget* Workspace::inspector() {
    auto* panel = new QWidget;
    panel->setObjectName("rail");
    auto* layout = new QVBoxLayout(panel);
    layout->setSpacing(0);
    layout->setSizeConstraint(QLayout::SetMinAndMaxSize);
    layout->setContentsMargins(0, 0, 0, 0);
    info_ = label("", "small");
    info_->setContentsMargins(20, 15, 20, 15);
    layout->addWidget(info_);

    auto* results = section(layout, "FEA", "Results");
    results_ = results->parentWidget();
    stats_ = label("", "summary");
    stats_->setWordWrap(true);
    results->addWidget(stats_);
    auto* legend = new Legend;
    legend->setFixedHeight(7);
    results->addWidget(legend);
    scale_ = label("", "small");
    results->addWidget(scale_);
    auto* def = new QFormLayout;
    deformation_ = number(0, 1e9, 1, 0);
    deformation_->setSuffix(" ×");
    deformation_->setSpecialValueText("Undeformed");
    def->addRow("Deformation scale", deformation_);
    deformation_->setToolTip(
        "Visual multiplier only. Stress, displacement and VTU data stay physical.");
    results->addLayout(def);
    connect(deformation_, &QDoubleSpinBox::valueChanged, this, [this](double value) {
        view_->deformation = static_cast<float>(value);
        view_->update();
    });
    auto* modes = new QHBoxLayout;
    auto* automatic = button("Auto");
    automatic->setToolTip("Scale peak displacement to 4% of the part diagonal, at least 1×.");
    connect(automatic, &QPushButton::clicked, this, &Workspace::auto_deformation);
    auto* physical = button("True 1×");
    connect(physical, &QPushButton::clicked, this, [this] { deformation_->setValue(1); });
    auto* original = button("Original");
    original->setToolTip("Show the field on the undeformed shape.");
    connect(original, &QPushButton::clicked, this, [this] { deformation_->setValue(0); });
    for (auto* action : {automatic, physical, original}) {
        modes->addWidget(action);
    }
    results->addLayout(modes);

    auto* notes = button("Solver details");
    connect(notes, &QPushButton::clicked, this, [this] {
        if (view_->result) {
            QMessageBox::information(this, "Solver details",
                                     QString::fromStdString(view_->result->solver_note));
        }
    });
    results->addWidget(notes);
    details_ = label("", "small");
    details_->setWordWrap(true);
    results->addWidget(details_);
    inputs_ = new QWidget;
    layout->addWidget(inputs_);
    auto* inputs = new QVBoxLayout(inputs_);
    inputs->setContentsMargins(0, 0, 0, 0);
    inputs->setSpacing(0);
    auto* material = section(inputs, "01", "Material");
    materials_ = new QComboBox;
    materials_->addItems(
        {"Structural steel", "Aluminium 6061", "Titanium Ti-6Al-4V", "Custom"});
    material->addWidget(materials_);
    auto* properties = new QFormLayout;
    young_ = number(0.000001, 1e6, 6, 200);
    poisson_ = number(-0.9999, 0.4999, 4, 0.30);
    properties->addRow("Young's modulus (GPa)", young_);
    properties->addRow("Poisson's ratio", poisson_);
    material->addLayout(properties);
    connect(materials_, &QComboBox::activated, this, [this](int i) {
        if (i < 3) {
            constexpr double values[][2] = {{200, 0.30}, {69, 0.33}, {116, 0.34}};
            young_->setValue(values[i][0]);
            poisson_->setValue(values[i][1]);
            materials_->setCurrentIndex(i);
        }
    });
    for (auto* field : {young_, poisson_}) {
        connect(field, &QDoubleSpinBox::valueChanged, this, [this] {
            materials_->setCurrentIndex(3);
            invalidate();
        });
    }

    auto* bc = section(inputs, "02", "Supports & loads");
    conditions_ = bc->parentWidget();
    bc->addWidget(label("Pick a face or click a marker to edit it.", "small"));
    faces_ = new QComboBox;
    faces_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    bc->addWidget(faces_);
    connect(faces_, &QComboBox::activated, this, [this](int i) { select_face(i - 1); });
    bc->addWidget(label("Total force (N)", "small"));
    auto* axes = new QHBoxLayout;
    for (int i = 0; i < 3; ++i) {
        force_[i] = number(-1e12, 1e12, 3, i == 2 ? -1000 : 0);
        force_[i]->setAccessibleName(QString("Force %1 in newtons").arg("XYZ"[i]));
        connect(force_[i], &QDoubleSpinBox::valueChanged, this, &Workspace::sync);
        auto* column = new QVBoxLayout;
        column->addWidget(label(QString("XYZ"[i]), "small"));
        column->addWidget(force_[i]);
        axes->addLayout(column);
    }
    bc->addLayout(axes);
    auto* actions = new QHBoxLayout;
    actions->addWidget(fix_ = button("Fix face"));
    actions->addWidget(apply_ = button("Apply force"));
    actions->addWidget(clear_ = button("Clear"));
    connect(fix_, &QPushButton::clicked, this, [this] { assign(Assignment::Fix); });
    connect(apply_, &QPushButton::clicked, this, [this] { assign(Assignment::Force); });
    connect(clear_, &QPushButton::clicked, this, [this] { assign(Assignment::Clear); });
    bc->addLayout(actions);
    counts_ = label("", "small");
    counts_->setWordWrap(true);
    bc->addWidget(counts_);

    auto* settings = section(inputs, "03", "Mesh & solver");
    auto* form = new QFormLayout;
    meshers_ = new QComboBox;
    using Mesher = pipeline::VolumeMesher;
    meshers_->addItem("Graded tetrahedra", static_cast<int>(Mesher::kGradedTet));
    meshers_->addItem("Tetrahedra", static_cast<int>(Mesher::kTetFill));
    meshers_->addItem("Hexahedra", static_cast<int>(Mesher::kHexFill));
    meshers_->addItem("Hybrid", static_cast<int>(Mesher::kHybrid));
    meshers_->addItem("Hybrid VEM", static_cast<int>(Mesher::kHybridVem));
    methods_ = new QComboBox;
    methods_->addItem("Automatic", static_cast<int>(fea::SolveMethod::kAuto));
    methods_->addItem("Direct", static_cast<int>(fea::SolveMethod::kDirect));
    methods_->addItem("Conjugate gradient", static_cast<int>(fea::SolveMethod::kCG));
    size_ = number(0, 1e6, 7, 0);
    size_->setSpecialValueText("Automatic");
    size_->setToolTip("Target element size in metres. Enter 0 for automatic sizing.");
    passes_ = new QSpinBox;
    passes_->setRange(0, 10);
    form->addRow("Elements", meshers_);
    form->addRow("Size (m)", size_);
    form->addRow("Solver", methods_);
    form->addRow("Refine passes", passes_);
    settings->addLayout(form);
    for (auto* field : {meshers_, methods_}) {
        connect(field, &QComboBox::currentIndexChanged, this, &Workspace::invalidate);
    }
    connect(size_, &QDoubleSpinBox::valueChanged, this, &Workspace::invalidate);
    connect(passes_, &QSpinBox::valueChanged, this, &Workspace::invalidate);
    layout->addStretch();
    return panel;
}

} // namespace polymesh::gui::studio
