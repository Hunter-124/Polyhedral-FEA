# Linear elasticity verification record

This record covers the Windows x64 Release build based on `c84906d3` with the accompanying changes, MSVC 19.44, Eigen 3.4.0, Catch2 3.7.1 and OpenMP. The direct backend here is Eigen. The results do not cover CHOLMOD, CUDA, arbitrary polyhedra or the accuracy of a physical component.

## Reproduce the checks

Build `polymesh_tests` with tests enabled. From the repository root run the executable with `"[verification]" -s`. For example, with Ninja on Windows:

```powershell
cmake --build build-proof --target polymesh_tests --parallel 6
$env:OMP_NUM_THREADS = '2'
./build-proof/tests/polymesh_tests.exe "[verification]" -s
ctest --test-dir build-proof --output-on-failure
```

The focused checks use both direct and iterative solution paths. Keep full test results alongside them. See the [mathematical assumptions and error bounds](../solver-proof.md).

### Exact continuum solution

The [traction test](../../tests/test_vem.cpp) applies uniform axial stress of 1 MPa to a unit cube on a 2 × 2 × 2 grid. Normal displacement is fixed on each corresponding zero-coordinate plane. The other surfaces are traction-free except for the loaded face. The prescribed stress tensor has only one nonzero entry and is divergence-free. Hooke's law gives

$$
u = (\sigma/E)(x,-\nu y,-\nu z),\qquad f^T u=\sigma^2 V/E.
$$

Here $E=200$ GPa, $\nu=0.3$ and $V=1$ m³. The expected end extension is 5 µm and the final load dotted with displacement is 5 J. Strain energy is half of that. The end nodal loads come from integrating the constant traction independently. Compare all displacement components, work, net force and the reassembled equilibrium residual including reactions to relative tolerance $10^{-10}$ for Hex8 and first-order VEM on the same cells. Reassembly uses the production stiffness and checks algebraic consistency. The closed form is the independent reference.

A second test verifies the [non-affine counterexample](../solver-proof.md). Equal traces coexist with a 7/4 ratio of VEM to Hex8 energy on one cubic mode. A passing patch test alone cannot certify bending accuracy.

### Replaying a different solver's predictions

The [cantilever test](../../tests/test_iterative_solve.cpp) uses four archived [CalculiX 2.23 results](../../bench/results/calculix-cantilever.json) and reruns the current solver. CalculiX was not rerun. The metric is maximum absolute vertical displacement across the tip face. Identical structured linear brick grids, fixed root and 1,000 N transverse resultant are essential. Each incident end face contributes one quarter of its load to each corner. Both solver paths must meet the previously published relative difference limit of $2\times10^{-7}$ (0.00002%).

| Grid | Free DOF | CalculiX tip (µm) | Current direct tip (µm) | Error vs beam |
|---|---:|---:|---:|---:|
| 4 × 1 × 1 | 48 | 56.03789 | 56.037891 | 72.19% |
| 8 × 2 × 2 | 216 | 120.5238 | 120.523820 | 40.20% |
| 16 × 4 × 4 | 1,200 | 171.0356 | 171.035593 | 15.13% |
| 32 × 8 × 8 | 7,776 | 191.6945 | 191.694504 | 4.88% |

The [Timoshenko reference](hand-calcs.md#cantilever) is 201.53 µm. This is a beam approximation to the 3D problem. The comparison shows refinement matters even under very close code agreement.

Use the solver API for this replay. On this revision the CLI promotes linear input to quadratic by default. The existing Python peer driver then finds eight tip nodes where four were expected on the first grid. Preserve the node-count check. Before refreshing the archive, verify identical element order, connectivity, units, constraints and load resultants on both sides, and update the driver's hard-coded native version.

## Scope of the measured run

The three new cases passed all 51 assertions with OpenCASCADE enabled. The largest relative displacement error in the four traction solves was below $3.2\times10^{-13}$. The largest equilibrium defect divided by load norm was below $6.2\times10^{-13}$. These figures describe a representable affine solution. For bending, both paths were within 0.000017% of the archived solver values.

| Windows configuration | Passed | Skipped by existing tests | Failed |
|---|---:|---:|---:|
| Unmodified c84906d3 | 434 | 32 | 4 |
| Verification branch | 437 | 32 | 4 |

Both builds used two CTest jobs, two OpenMP threads and the same OCCT and Python dependencies. Geogram, GUI and learned advisor were disabled. All common test names and outcomes were compared. Existing Kirsch, Goodier, Timoshenko and manufactured-solution tests passed.

**Open failures.** Both builds produced the same failing measurements. The [graded sphere](../../tests/test_curved_mesh_quality.cpp) scored 0.5142 against a 0.75 minimum. The [CAD boundary tests](../../tests/test_mesher_boundary_gates.cpp) reported 99th percentile reverse edge distances divided by mesh size of 0.09179 for plate-hole and 0.31033 for cylinder against limits of 0.09 and 0.20. Two cone checks exceeded $10^{-12}$ with values near $1.97\times10^{-12}$ and $1.91\times10^{-12}$. Investigate the graded tet boundary projection and edge sampling independently from the solver. These failures block any general claim about CAD-to-result accuracy.

## Performance observations

- Without multipoint constraints, the Eigen 3.4 sparse stiffness transfer now swaps storage. A 151,959-DOF synthetic sparse matrix with 11,655,261 nonzeros avoided an extra 134 MiB of matrix storage. This is a transient allocation estimate. The process working set depends on the allocator and other solver phases.
- In paired MSVC Release tests on a 24 × 8 × 8 Hex8 cantilever with 6,075 DOF, two OpenMP threads and a 10 N tip load, the final run's median reduction phase fell from 1.66 to 0.92 ms for direct and 1.72 to 1.09 ms for CG. The displacement and reaction vectors matched bitwise in all 80 final pairs. Whole-solve timing was variable and did not establish an end-to-end speedup.
- Ninja with six workers rebuilt the MSVC test executable in 42.53 s without precompiled headers and 26.93 s with a freshly generated private header (36.7% less elapsed time). Each timed run compiled all 91 test translation units and linked the executable against already built libraries. Reusing the generated header took 25.32 s. The focused verification tests passed in each configuration. This comparison excludes configuration, engine and application builds.

## Route to independently reviewed evidence

1. Define the intended use, quantities of interest, tolerances, material range and allowable mesh distortion before collecting new data. Use [ASME V&V 10-2019 (R2025)](https://www.asme.org/codes-standards/find-codes-standards/standard-for-verification-and-validation-in-computational-solid-mechanics/2019) as a framework. Distinguish calculation error from model discrepancy.
2. Obtain authorized specifications for relevant 3D cases in [NAFEMS linear static benchmarks](https://www.nafems.org/publications/resource_center/p07/). Choose bending and stress concentration cases within implemented capabilities. Freeze probe locations, stress averaging, units and pass criteria. Record failure cases too.
3. Run at least three refinement levels per case and solver backend. Report displacement, reactions, energy, stress away from singularities, true residual, method, fallback and mesh quality. Extend manufactured-solution studies to non-hex polyhedra and skew cells. Compare independently generated inputs as well as matched meshes.
4. Archive revision, compiler settings, dependency versions, mesh and input hashes, raw outputs and reproducible scripts with each release. Have an independent reviewer reproduce them on Windows and Linux. For physical validation use a measured load-deflection and strain experiment with calibrated instruments and quantified material, fixture and measurement uncertainty. Reserve a blind case.
5. Publish a versioned verification manual. [NAFEMS Code Verification](https://www.nafems.org/publications/code-verification/) lists vendor-performed work. [Contact NAFEMS](https://www.nafems.org/about-us/contact/) to confirm [Vendor Network](https://www.nafems.org/community/vendor-network/) eligibility, submission requirements and fees before applying. [PSE certification](https://www.nafems.org/professional-development/certification/) concerns practitioners. No listing, certification or external signoff is claimed here.
