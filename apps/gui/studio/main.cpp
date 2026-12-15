// SPDX-License-Identifier: BSD-3-Clause
#include "workspace.hpp"

#include <QApplication>
#include <QFile>
#include <QFontDatabase>
#include <QSurfaceFormat>

int main(int argc, char** argv) {
    QSurfaceFormat format;
    format.setVersion(3, 3);
    format.setProfile(QSurfaceFormat::CoreProfile);
    QSurfaceFormat::setDefaultFormat(format);
    QApplication app(argc, argv);
    app.setStyle("Fusion");
    QFontDatabase::addApplicationFont(":/assets/fonts/Rubik-Regular.ttf");
    QFontDatabase::addApplicationFont(":/assets/fonts/Rubik-Medium.ttf");
    app.setFont(QFont("Rubik"));
    QFile style(":/apps/gui/studio/studio.qss");
    if (style.open(QIODevice::ReadOnly)) {
        app.setStyleSheet(QString::fromUtf8(style.readAll()));
    }
    polymesh::gui::studio::Workspace workspace;
    workspace.show();
    if (app.arguments().size() > 1) {
        workspace.open(app.arguments().at(1));
    }
    return app.exec();
}
