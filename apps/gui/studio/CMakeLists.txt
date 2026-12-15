# SPDX-License-Identifier: BSD-3-Clause
if(NOT POLYMESH_WITH_OCC)
    message(FATAL_ERROR "PolyMesh Studio needs POLYMESH_WITH_OCC for CAD import")
endif()
find_package(Qt6 6.5 REQUIRED COMPONENTS Widgets OpenGLWidgets)

qt_add_executable(polymesh-studio
    main.cpp
    layout.cpp
    workspace.cpp
    canvas.cpp
    annotations.cpp
    ../viewport.cpp
    ../theme.cpp
)
set_target_properties(polymesh-studio PROPERTIES WIN32_EXECUTABLE TRUE)
target_include_directories(polymesh-studio PRIVATE .. ${POLYMESH_GUI_GL_COMPAT_INCLUDE})
target_compile_definitions(polymesh-studio PRIVATE QT_NO_KEYWORDS)
target_link_libraries(polymesh-studio PRIVATE
    Qt6::Widgets Qt6::OpenGLWidgets
    polymesh::pipeline imgui_lib ${POLYMESH_GUI_GL_LIBS}
    polymesh_warnings polymesh_perf
)
qt_add_resources(polymesh-studio studio_assets
    PREFIX "/"
    BASE "${PROJECT_SOURCE_DIR}"
    FILES
        "${PROJECT_SOURCE_DIR}/bench/geometries/public/plate+hole.step"
        "${PROJECT_SOURCE_DIR}/assets/fonts/Rubik-Regular.ttf"
        "${PROJECT_SOURCE_DIR}/assets/fonts/Rubik-Medium.ttf"
        "${PROJECT_SOURCE_DIR}/apps/gui/studio/studio.qss"
)
install(TARGETS polymesh-studio RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
