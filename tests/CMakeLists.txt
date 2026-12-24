# SPDX-License-Identifier: BSD-3-Clause
add_executable(polymesh_tests
    test_tri_surface.cpp
    test_surface_project.cpp
    test_stl.cpp
    test_step.cpp
    test_cad_model.cpp
    test_cad_topology.cpp
    test_poly_mesh.cpp
    test_material.cpp
    test_sizing_field.cpp
    test_graded_sizing.cpp
    test_metric_field.cpp
    test_spectral_sizing.cpp
    test_reference_case.cpp
    test_backend.cpp
    test_spmv.cpp
    test_quadrature.cpp
    test_shape.cpp
    test_hierarchical.cpp
    test_hp_assembly.cpp
    test_tier0.cpp
    test_cantilever.cpp
    test_iterative_solve.cpp
    test_resource_budget.cpp
    test_solve_cost.cpp
    test_mms_convergence.cpp
    test_lame_cylinder.cpp
    test_kirsch_plate.cpp
    test_kirsch_c5_graded.cpp
    test_goodier_cavity.cpp
    test_l_domain.cpp
    test_msh.cpp
    test_gui_pipeline.cpp
    test_solve_job_lifecycle.cpp
    test_product_mesh_tier1.cpp
    test_tet_fill.cpp
    test_local_refine.cpp
    test_features.cpp
    test_case_features.cpp
    test_indicators.cpp
    test_zz.cpp
    test_stress_gradient.cpp
    test_vtu.cpp
    test_vem.cpp
    test_fe_vem_assembly.cpp
    test_poly_boundary_extraction.cpp
    test_element_tendency.cpp
    test_refinement_plan.cpp
    test_geometry_fidelity.cpp
    test_brep_fidelity.cpp
    test_geometry_volume_policy.cpp
    test_curved_pipeline_geometry.cpp
    test_mesher_boundary_gates.cpp
    test_geometry_display_surface.cpp
    test_quality.cpp
    test_cell_quality.cpp
    test_hex_vem_pipeline.cpp
    test_prism.cpp
    test_prism_fill.cpp
    test_graded_fill.cpp
    test_size_field_fill.cpp
    test_varyhedron_fill.cpp
    test_wall_project.cpp
    test_geogram_clip.cpp
    test_cvt_lloyd.cpp
    test_cvt_sites.cpp
    test_cvt_export.cpp
    test_cvt_poly_mesher.cpp
    test_mesh_conformity.cpp
    test_curved_mesh_quality.cpp
    test_conforming_fill.cpp
    test_pyramid.cpp
    test_transition_fill.cpp
    test_mixed_fill.cpp
    test_mesh_budget.cpp
    test_octa_fill.cpp
    test_p_elevate.cpp
    test_p_conformity.cpp
    test_traction_selection.cpp
    test_hp_driver.cpp
    test_d6_bench_smoke.cpp
    testlab_selfcheck.cpp
    test_probe_util.cpp
    test_advisor_dataset_rederive.cpp
    test_truth_guard.cpp
    test_peer_harness.cpp
    test_load_area_gate.cpp
    test_run_artifacts.cpp
    test_surface_render.cpp

    support/structured_mesh.cpp
    support/mms.cpp
    support/solve_job_setup.cpp
)
# Layering contract (CONTRIBUTING.md §2): tests link the product libraries, the
# ImGui-free app-private library gui_testlab_data, and include the header-only
# testlab helpers in apps/testlab (load_area.hpp, probe_util.hpp,
# run_artifacts.hpp). Never app entry points or UI code; no display required.
target_include_directories(polymesh_tests PRIVATE .
    ${PROJECT_SOURCE_DIR}/apps/testlab
)
target_link_libraries(polymesh_tests
    PRIVATE polymesh::geom polymesh::mesh polymesh::adapt polymesh::fea
            polymesh::bench_harness polymesh::pipeline polymesh::advisor_cost
            Catch2::Catch2WithMain polymesh_warnings
)

# Reuse the common test headers on MSVC. Keep product targets independent.
if(MSVC)
    target_precompile_headers(polymesh_tests PRIVATE <Eigen/Core> <catch2/catch_test_macros.hpp>)
endif()

# gui_testlab_data is defined in apps/gui, which only exists with
# POLYMESH_WITH_GUI=ON; otherwise compile its single ImGui-free unit here.
if(TARGET gui_testlab_data)
    target_link_libraries(polymesh_tests PRIVATE gui_testlab_data)
else()
    target_sources(polymesh_tests PRIVATE ${PROJECT_SOURCE_DIR}/apps/gui/testlab_data.cpp)
    target_include_directories(polymesh_tests PRIVATE ${PROJECT_SOURCE_DIR}/apps/gui)
    target_link_libraries(polymesh_tests PRIVATE nlohmann_json::nlohmann_json)
endif()

# Advisor inference needs the ONNX Runtime module; these tests are only
# meaningful in a build that has it.
if(TARGET polymesh::advisor)
    target_sources(polymesh_tests PRIVATE
        test_advisor_config.cpp
        test_advisor_inference.cpp
        test_advisor_explain.cpp
        test_advisor_guardrails.cpp
        support/advisor_fixture.cpp
    )
    target_link_libraries(polymesh_tests PRIVATE polymesh::advisor nlohmann_json::nlohmann_json)
    polymesh_stage_onnxruntime(polymesh_tests)
endif()

# Catch2 test names must stay ASCII: ctest re-encodes the name from
# CTestTestfile.cmake through the local ANSI code page before spawning the
# binary, so a non-ASCII name never matches its own test and ctest reports a
# failure for a test that never ran.

include(Catch)
# Working directory = repo root so the bench harness can load bench/reference/.
catch_discover_tests(polymesh_tests WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})

# Exercise the LU rung in its own process; Eigen assertions catch premature
# status queries before numeric factorization.
add_test(NAME direct_sparselu_cantilever
    COMMAND polymesh_tests "forced CG matches direct LDLT on small cantilever")
set_tests_properties(direct_sparselu_cantilever PROPERTIES
    ENVIRONMENT "POLYMESH_FEA_DIRECT=lu"
    WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
