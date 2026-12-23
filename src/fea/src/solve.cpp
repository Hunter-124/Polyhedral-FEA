// SPDX-License-Identifier: BSD-3-Clause
#include "fea/solve.hpp"
#include "fea/solve_cost.hpp"

#include "fea/backend.hpp"

#include <Eigen/IterativeLinearSolvers>
#include <Eigen/SparseCholesky>
#include <Eigen/SparseLU>
#if defined(POLYMESH_WITH_CHOLMOD)
// Eigen::CholmodSupernodalLLT — SuiteSparse's BLAS3 supernodal Cholesky.
#include <Eigen/CholmodSupport>
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <format>
#include <functional>
#include <limits>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace polymesh::fea {

namespace {

// Eigen exposes IncompleteCholesky::shift() only from 5.0 on; 3.4 (Ubuntu LTS,
// still supported) keeps the escalated shift private. The value is
// diagnostic only, so report the exact final shift where the accessor exists and
// the requested initial shift otherwise, labelled so a log is never misread.
template <class T>
concept HasShiftAccessor = requires(const T& ic) {
    { ic.shift() } -> std::convertible_to<double>;
};

template <class T> std::string ichol_shift_text(const T& ic, double requested_initial_shift) {
    if constexpr (HasShiftAccessor<T>) {
        return std::format("{}", ic.shift());
    } else {
        return std::format("{} (initial; final not exposed by this Eigen)",
                           requested_initial_shift);
    }
}

} // namespace

SolveMethod select_solve_method(Eigen::Index nfree, const SolveOptions& options) {
    switch (options.method) {
    case SolveMethod::kDirect:
        return SolveMethod::kDirect;
    case SolveMethod::kCG:
        return SolveMethod::kCG;
    case SolveMethod::kAuto:
        return (nfree > options.cg_threshold) ? SolveMethod::kCG : SolveMethod::kDirect;
    }
    return SolveMethod::kDirect;
}

SolveDecision decide_solve_method(Eigen::Index nfree, const SolveOptions& options,
                                  const SolveResourceEstimate& estimate,
                                  std::uint64_t effective_cap_bytes) {
    SolveDecision decision;
    decision.method = select_solve_method(nfree, options);
    if (options.method == SolveMethod::kAuto && decision.method == SolveMethod::kDirect &&
        estimate.direct_peak_bytes > effective_cap_bytes &&
        estimate.cg_peak_bytes <= effective_cap_bytes) {
        decision.method = SolveMethod::kCG;
        decision.note = std::format("memory budget: direct-factor estimate {} exceeds cap {}; "
                                    "using CG estimate {}",
                                    format_memory_bytes(estimate.direct_peak_bytes),
                                    format_memory_bytes(effective_cap_bytes),
                                    format_memory_bytes(estimate.cg_peak_bytes));
    }
    decision.estimated_bytes = decision.method == SolveMethod::kDirect
                                   ? estimate.direct_peak_bytes
                                   : estimate.cg_peak_bytes;
    return decision;
}

Eigen::VectorXd symmetric_diagonal_scaling(const Eigen::SparseMatrix<double>& spd) {
    if (spd.rows() != spd.cols()) {
        throw FeaError(std::format("symmetric_diagonal_scaling: matrix is not square ({}x{})",
                                   spd.rows(), spd.cols()));
    }
    Eigen::VectorXd s(spd.rows());
    for (Eigen::Index col = 0; col < spd.outerSize(); ++col) {
        double diag = 0.0;
        for (Eigen::SparseMatrix<double>::InnerIterator it(spd, col); it; ++it) {
            if (it.row() == col) {
                diag = it.value();
                break;
            }
        }
        // !(diag > 0) also rejects NaN; an SPD matrix needs a positive diagonal.
        if (!(diag > 0.0) || !std::isfinite(diag)) {
            throw FeaError(std::format(
                "symmetric_diagonal_scaling: non-positive or non-finite diagonal at index {} "
                "(value={}); matrix is not SPD",
                col, diag));
        }
        s[col] = 1.0 / std::sqrt(diag);
    }
    return s;
}

namespace {

/// Iteration cap `kAuto` applies when the caller leaves `cg_max_iters` at 0.
/// Even at ~10 ms per iteration this bounds a hopeless solve to minutes rather
/// than letting `2 * nfree` grind for hours on a system that will not converge.
constexpr int kCgAutoIterCap = 30000;

int cg_iteration_budget(Eigen::Index nfree, const SolveOptions& options) {
    if (options.cg_max_iters > 0) {
        return options.cg_max_iters;
    }
    return static_cast<int>(
        std::clamp<Eigen::Index>(2 * nfree, Eigen::Index{1000}, Eigen::Index{kCgAutoIterCap}));
}

/// Why a PCG attempt stopped.
enum class CgStop {
    kConverged,
    kIterationLimit,
    kAttainableAccuracy,
    kBreakdown,
};

struct CgAttempt {
    Eigen::VectorXd x;
    int iterations = 0;
    int reliable_restarts = 0;
    double true_relative_residual = std::numeric_limits<double>::infinity();
    CgStop stop = CgStop::kBreakdown;
};

struct ReducedSolveResult {
    Eigen::VectorXd u;
    SolveCostMeasured cost;
    SolvePhaseTimings phases;
};

using SolveClock = std::chrono::steady_clock;

double elapsed_ms(SolveClock::time_point since) {
    return std::chrono::duration<double, std::milli>(SolveClock::now() - since).count();
}

std::string_view cg_stop_text(CgStop stop) {
    switch (stop) {
    case CgStop::kConverged:
        return "converged";
    case CgStop::kIterationLimit:
        return "iteration limit";
    case CgStop::kAttainableAccuracy:
        return "attainable-accuracy limit";
    case CgStop::kBreakdown:
        return "breakdown";
    }
    return "unknown";
}

std::string join_attempts(const std::vector<std::string>& attempts) {
    std::string joined;
    for (const auto& attempt : attempts) {
        if (!joined.empty()) {
            joined += "; ";
        }
        joined += attempt;
    }
    return joined;
}

/// Preconditioned conjugate gradient that reports progress from inside one
/// uninterrupted recurrence. Before accepting recursive convergence it
/// recomputes b-A*x. If round-off has let the recurrence drift, that true
/// residual restarts the recurrence instead of returning a false success.
template <typename Precond>
CgAttempt run_cg(const Eigen::SparseMatrix<double>& a, const Eigen::VectorXd& rhs,
                 const Precond& precond, double tol, int max_iters, int report_every,
                 const Eigen::VectorXd& scaling, double physical_rhs_norm,
                 const std::function<void(int, int, double)>& on_progress) {
    CgAttempt result;
    result.x = Eigen::VectorXd::Zero(rhs.size());
    const double rhs_norm2 = rhs.squaredNorm();
    if (!std::isfinite(rhs_norm2)) {
        return result;
    }
    if (rhs_norm2 == 0.0) {
        result.true_relative_residual = 0.0;
        result.stop = CgStop::kConverged;
        return result;
    }
    const double threshold = tol * tol * rhs_norm2;
    // A reliable replacement is useful after the recursive residual has fallen
    // substantially from the last independently measured residual. Limiting
    // replacement frequency prevents a requested tolerance below attainable
    // accuracy from repeatedly discarding the Krylov space, while allowing a
    // long ill-conditioned solve several updates to repair accumulated drift.
    constexpr double kReliableUpdateDelta = 1e-2;
    constexpr int kMaxReliableRestarts = 4;

    Eigen::VectorXd r = rhs; // b-A*x0 with x0=0
    Eigen::VectorXd z = precond.solve(r);
    Eigen::VectorXd p = z;
    Eigen::VectorXd ap(rhs.size());
    double r_norm2 = rhs_norm2;
    double last_reliable_norm2 = rhs_norm2;
    double rz = r.dot(z);
    bool breakdown = !(rz > 0.0);
    bool attainable_accuracy = false;
    bool measured = true;

    while (!breakdown && result.iterations < max_iters && tol < 1.0) {
        ap.noalias() = a * p;
        const double pap = p.dot(ap);
        if (!(pap > 0.0)) {
            breakdown = true; // K_ff is not positive definite along p
            break;
        }
        const double alpha = rz / pap;
        measured = false;
        result.x += alpha * p;
        r -= alpha * ap;
        r_norm2 = r.squaredNorm();
        ++result.iterations;

        // Equilibration changes the norm. A small scaled residual may still
        // miss the physical target, particularly on graded meshes. In that
        // case keep the Krylov space instead of switching preconditioners.
        if (r_norm2 <= threshold &&
            (scaling.size() == 0 ||
             r.cwiseQuotient(scaling).stableNorm() <= tol * physical_rhs_norm)) {
            // Recursive residuals lose their connection to b-A*x on long,
            // ill-conditioned solves. Never report success without measuring
            // the same residual that callers and campaign health gates see.
            const double recursive_norm2 = r_norm2;
            r = rhs;
            r.noalias() -= a * result.x;
            r_norm2 = r.squaredNorm();
            measured = true;
            if (r_norm2 <= threshold) {
                break;
            }

            const double update_bound2 =
                kReliableUpdateDelta * kReliableUpdateDelta * last_reliable_norm2;
            if (recursive_norm2 > update_bound2 ||
                result.reliable_restarts >= kMaxReliableRestarts) {
                // The recurrence has not earned another replacement, or the
                // bounded reliable-update allowance is exhausted. At this
                // precision another restart would cycle at the same floor.
                attainable_accuracy = true;
                break;
            }

            last_reliable_norm2 = r_norm2;
            ++result.reliable_restarts;
            z = precond.solve(r);
            rz = r.dot(z);
            if (!(rz > 0.0)) {
                breakdown = true;
                break;
            }
            p = z;
            if (on_progress) {
                on_progress(result.iterations, max_iters, std::sqrt(r_norm2 / rhs_norm2));
            }
            continue;
        }

        z = precond.solve(r);
        const double rz_next = r.dot(z);
        if (!(rz_next > 0.0)) {
            breakdown = true; // preconditioner lost positive definiteness
            break;
        }
        p = (rz_next / rz) * p + z;
        rz = rz_next;
        if (on_progress && report_every > 0 && result.iterations % report_every == 0) {
            on_progress(result.iterations, max_iters, std::sqrt(r_norm2 / rhs_norm2));
        }
    }

    // The error/result contract is always based on the independently
    // recomputed residual, including iteration-limit and breakdown exits.
    if (!measured) {
        r = rhs;
        r.noalias() -= a * result.x;
        r_norm2 = r.squaredNorm();
    }
    result.true_relative_residual = std::sqrt(r_norm2 / rhs_norm2);
    if (result.true_relative_residual <= tol) {
        result.stop = CgStop::kConverged;
    } else if (attainable_accuracy) {
        result.stop = CgStop::kAttainableAccuracy;
    } else if (!breakdown && result.iterations >= max_iters) {
        result.stop = CgStop::kIterationLimit;
    } else {
        result.stop = CgStop::kBreakdown;
    }
    return result;
}

/// Preconditioned CG path: diagonal equilibration, then incomplete Cholesky
/// (with one shifted retry) and a Jacobi fallback. Success and degraded
/// acceptance are judged only on the recomputed physical true residual.
ReducedSolveResult solve_reduced_cg(const Eigen::SparseMatrix<double>& kff,
                                    const Eigen::VectorXd& rhs, const SolveOptions& options,
                                    const SolveCostEstimate& symbolic_cost) {
    const Eigen::Index nfree = kff.rows();
    SolvePhaseTimings phases;
    const int max_iters = cg_iteration_budget(nfree, options);
    const int report_every = std::max(options.cg_progress_chunk, 0);
    constexpr double kIcRetryInitialShift = 0.5;

    auto emit_note = [&](std::string note) {
        if (options.on_note) {
            options.on_note(note);
        }
    };
    auto attempt_summary = [](std::string_view preconditioner, const CgAttempt& attempt) {
        return std::format("{}: {}, {} iterations, true relative residual={}, "
                           "reliable restarts={}",
                           preconditioner, cg_stop_text(attempt.stop), attempt.iterations,
                           attempt.true_relative_residual, attempt.reliable_restarts);
    };

    // Symmetric diagonal equilibration: MPC transforms and graded meshes
    // spread the K_ff diagonal over orders of magnitude, which degrades
    // incomplete Cholesky. Solve the exact congruence K_hat = S·K·S,
    // rhs_hat = S·rhs (unit diagonal) and unscale x = S·x_hat afterwards.
    // A non-positive diagonal means the system is not SPD; solve the unscaled
    // system in that case.
    Eigen::VectorXd scaling; // empty = not equilibrated
    Eigen::SparseMatrix<double> kff_hat;
    Eigen::VectorXd rhs_hat;
    const auto equilibrate_start = SolveClock::now();
    try {
        scaling = symmetric_diagonal_scaling(kff);
        kff_hat = kff; // same sparsity pattern; values equilibrated in one pass
        for (Eigen::Index col = 0; col < kff_hat.outerSize(); ++col) {
            for (Eigen::SparseMatrix<double>::InnerIterator it(kff_hat, col); it; ++it) {
                it.valueRef() *= scaling[it.row()] * scaling[it.col()];
            }
        }
        rhs_hat = scaling.cwiseProduct(rhs);
        emit_note("CG system equilibrated by symmetric diagonal scaling "
                  "(S·K_ff·S has unit diagonal)");
    } catch (const FeaError& e) {
        scaling.resize(0);
        emit_note(std::format("CG diagonal equilibration unavailable ({}); "
                              "solving the unscaled system",
                              e.what()));
    }
    phases.analyze_ms += elapsed_ms(equilibrate_start);
    const bool equilibrated = scaling.size() > 0;
    const Eigen::SparseMatrix<double>& a = equilibrated ? kff_hat : kff;
    // Keep dot products representable even when the load units make
    // squaredNorm underflow or overflow. Leave ordinary solves bit-for-bit alone.
    const double peak = (equilibrated ? rhs_hat : rhs).cwiseAbs().maxCoeff();
    if (!std::isfinite(peak)) {
        throw FeaError("solve_elastostatics: non-finite scaled load");
    }
    const bool normalize = peak > 0.0 && (peak < 1e-100 || peak > 1e100);
    if (normalize) {
        if (!equilibrated) {
            rhs_hat = rhs;
        }
        rhs_hat /= peak;
    }
    const Eigen::VectorXd& b = equilibrated || normalize ? rhs_hat : rhs;
    const double rhs_norm = rhs.stableNorm();
    if (!std::isfinite(rhs_norm)) {
        throw FeaError("solve_elastostatics: non-finite reduced load norm");
    }

    std::vector<std::string> attempts;
    attempts.reserve(3);
    CgAttempt selected_attempt;
    std::string selected_preconditioner;
    int total_iterations = 0;
    bool have_attempt = false;
    bool target_met = false;

    auto run_attempt = [&](std::string_view name, const auto& preconditioner) {
        emit_note(std::format("CG using {} (target tol={}, acceptance tol={}, "
                              "max iterations={})",
                              name, options.cg_tol, options.cg_accept_tol, max_iters));
        const auto attempt_start = SolveClock::now();
        CgAttempt attempt = run_cg(a, b, preconditioner, options.cg_tol, max_iters,
                                   report_every, scaling, normalize ? rhs_norm / peak : rhs_norm,
                                   options.on_progress);
        total_iterations += attempt.iterations;
        if (normalize) {
            attempt.x *= peak;
        }
        if (equilibrated || normalize) {
            // The honesty contract measures the physical system: unscale
            // x = S·x_hat, then independently recompute ‖b−K·x‖/‖b‖ in the
            // original space for the summary, acceptance, and throw paths.
            if (equilibrated) {
                attempt.x = scaling.cwiseProduct(attempt.x);
            }
            if (rhs_norm > 0.0) {
                const Eigen::VectorXd r = rhs - kff * attempt.x;
                attempt.true_relative_residual = r.stableNorm() / rhs_norm;
            } else {
                attempt.true_relative_residual = 0.0;
            }
            // Never claim target convergence the physical residual did not
            // reach, and never withhold it when it did.
            if (attempt.true_relative_residual <= options.cg_tol) {
                attempt.stop = CgStop::kConverged;
            } else if (attempt.stop == CgStop::kConverged) {
                attempt.stop = CgStop::kAttainableAccuracy;
            }
        }
        phases.factorize_ms += elapsed_ms(attempt_start);
        if (!attempt.x.allFinite() || !std::isfinite(attempt.true_relative_residual)) {
            attempt.true_relative_residual = std::numeric_limits<double>::infinity();
            attempt.stop = CgStop::kBreakdown;
        }
        attempts.push_back(attempt_summary(name, attempt));
        const bool converged = attempt.stop == CgStop::kConverged;
        if (!have_attempt || converged ||
            attempt.true_relative_residual < selected_attempt.true_relative_residual) {
            selected_attempt = std::move(attempt);
            selected_preconditioner = name;
            have_attempt = true;
        }
        target_met = converged;
    };
    // Eigen's modified incomplete Cholesky is the primary preconditioner.
    // Its default initial shift (1e-3) makes ten attempts ending near
    // 0.256 on the scaled matrix. Continue at the next shift scale before
    // giving up on IC and falling back to Jacobi. Preconditioners are
    // built on the equilibrated matrix when equilibration succeeded.
    const std::string_view eq = equilibrated ? "equilibrated " : "";
    constexpr double kIcDefaultInitialShift = 1e-3;
    Eigen::IncompleteCholesky<double> ichol;
    const auto ic_start = SolveClock::now();
    ichol.compute(a);
    phases.analyze_ms += elapsed_ms(ic_start);
    if (ichol.info() == Eigen::Success) {
        const std::string name = std::format("{}incomplete Cholesky (shift={})", eq,
                                             ichol_shift_text(ichol, kIcDefaultInitialShift));
        run_attempt(name, ichol);
    } else {
        const std::string failed_shift = ichol_shift_text(ichol, kIcDefaultInitialShift);
        attempts.push_back(std::format(
            "{}incomplete Cholesky: factorization failed after shift {}", eq, failed_shift));
        emit_note(std::format("CG incomplete Cholesky factorization failed after shift {}; "
                              "retrying with initial shift {}",
                              failed_shift, kIcRetryInitialShift));

        ichol.setInitialShift(kIcRetryInitialShift);
        const auto retry_start = SolveClock::now();
        ichol.factorize(a); // reuse the already-computed AMD ordering
        phases.analyze_ms += elapsed_ms(retry_start);
        if (ichol.info() == Eigen::Success) {
            const std::string name = std::format(
                "{}shifted incomplete Cholesky (initial shift={}, final shift={})", eq,
                kIcRetryInitialShift, ichol_shift_text(ichol, kIcRetryInitialShift));
            run_attempt(name, ichol);
        } else {
            const std::string retry_shift = ichol_shift_text(ichol, kIcRetryInitialShift);
            attempts.push_back(std::format(
                "{}shifted incomplete Cholesky: factorization failed after shift {}", eq,
                retry_shift));
            emit_note(std::format(
                "CG shifted incomplete Cholesky factorization failed after shift {}; "
                "using Jacobi",
                retry_shift));
        }
    }

    if (!target_met) {
        if (!attempts.empty() && ichol.info() == Eigen::Success) {
            emit_note("CG incomplete Cholesky target not met; using Jacobi");
        }
        const auto jacobi_start = SolveClock::now();
        const Eigen::DiagonalPreconditioner<double> jacobi(a);
        phases.analyze_ms += elapsed_ms(jacobi_start);
        run_attempt(equilibrated ? "equilibrated Jacobi" : "Jacobi", jacobi);
    }

    const std::string provenance = join_attempts(attempts);
    if (!target_met &&
        (!have_attempt || selected_attempt.true_relative_residual > options.cg_accept_tol)) {
        throw FeaError(std::format(
            "solve_elastostatics: CG failed (target tol={}, acceptance tol={}, "
            "max iterations per attempt={}, total iterations={}, best preconditioner={}, "
            "best true relative residual={}, preconditioner attempts=[{}])",
            options.cg_tol, options.cg_accept_tol, max_iters, total_iterations,
            selected_preconditioner, selected_attempt.true_relative_residual, provenance));
    }
    if (options.on_progress) {
        options.on_progress(selected_attempt.iterations, max_iters,
                            selected_attempt.true_relative_residual);
    }
    if (target_met) {
        emit_note(
            std::format("CG converged with {} after {} iterations ({} total; "
                        "true relative residual={}; reliable restarts={}); attempts=[{}]",
                        selected_preconditioner, selected_attempt.iterations, total_iterations,
                        selected_attempt.true_relative_residual,
                        selected_attempt.reliable_restarts, provenance));
    } else {
        emit_note(std::format(
            "CG TARGET NOT MET: accepted {} after {} iterations ({} total; "
            "target tol={}; acceptance tol={}; achieved true relative residual={}; "
            "reliable restarts={}); attempts=[{}]",
            selected_preconditioner, selected_attempt.iterations, total_iterations,
            options.cg_tol, options.cg_accept_tol, selected_attempt.true_relative_residual,
            selected_attempt.reliable_restarts, provenance));
    }
    SolveCostMeasured measured;
    measured.method =
        selected_preconditioner.find("Jacobi") != std::string::npos ? "cg-jacobi" : "cg-ichol";
    measured.cg_iterations = selected_attempt.iterations;
    measured.cg_restarts = selected_attempt.reliable_restarts;
    measured.factor_nnz = symbolic_cost.factor_nnz;
    measured.flops =
        static_cast<double>(measured.cg_iterations) * symbolic_cost.cg_flops_per_iter;
    measured.bytes =
        static_cast<double>(measured.cg_iterations) * symbolic_cost.cg_bytes_per_iter;
    return {.u = std::move(selected_attempt.x), .cost = std::move(measured), .phases = phases};
}

/// Direct ladder for SPD K_ff (rigid-body modes removed): CholmodSupernodalLLT
/// where compiled in, then SimplicialLDLT(AMD), then SparseLU(COLAMD), which
/// exists only for a genuinely indefinite reduced matrix. The supernodal rung
/// wins on both time and memory for quadratic 3-D meshes, so do not reorder on
/// an "LDLT is lighter" rule of thumb. OpenMP is capped for the ladder only:
/// nested CHOLMOD/BLAS pools oversubscribe SMT hosts; the caller's limit is
/// restored on exit. Measurements: docs/solver-core.md §6.1 and §6.1a.
ReducedSolveResult solve_reduced_direct(const Eigen::SparseMatrix<double>& kff,
                                        const Eigen::VectorXd& rhs,
                                        const SolveOptions& options,
                                        const SolveCostEstimate& symbolic_cost) {
    SolvePhaseTimings phases;
    constexpr int kMaxFactorizationThreads = 8;
    const int caller_threads = openmp_max_threads();
    const bool cap_threads = caller_threads > kMaxFactorizationThreads;
    if (cap_threads) {
        set_openmp_threads(kMaxFactorizationThreads);
    }
    struct ThreadLimitRestore {
        bool active;
        int previous;
        ~ThreadLimitRestore() {
            if (active) {
                set_openmp_threads(previous);
            }
        }
    } restore_threads{cap_threads, caller_threads};
    auto emit_note = [&](std::string note) {
        if (options.on_note) {
            options.on_note(note);
        }
    };
    std::vector<std::string> rungs;
    Eigen::VectorXd uf;
    std::string factorization;

    const auto try_rung = [&](std::string_view label, auto&& factorize) {
        if (!factorization.empty()) {
            return;
        }
        SolvePhaseTimings attempt;
        if (factorize(attempt, uf)) {
            factorization = label;
            phases.analyze_ms += attempt.analyze_ms;
            phases.factorize_ms += attempt.factorize_ms;
            phases.backsolve_ms += attempt.backsolve_ms;
            return;
        }
        // A failed rung's time is real time spent and stays in the account.
        phases.analyze_ms += attempt.analyze_ms;
        phases.factorize_ms += attempt.factorize_ms;
        rungs.emplace_back(label);
        emit_note(std::format("direct solve: {} failed on this system; trying the next rung",
                              label));
    };

    // One shape for every rung: symbolic analysis, numeric factorization, one
    // triangular back-substitution, each timed separately so the phase table
    // shows where a direct solve actually spends its seconds.
    const auto run = [&kff, &rhs](auto& solver, SolvePhaseTimings& attempt,
                                  Eigen::VectorXd& out) {
        const auto analyze_start = SolveClock::now();
        solver.analyzePattern(kff);
        attempt.analyze_ms = elapsed_ms(analyze_start);
        // SparseLU initializes its status only in factorize(), unlike the
        // Cholesky solvers. Querying it after analysis asserts in Eigen.
        using Solver = std::remove_cvref_t<decltype(solver)>;
        if constexpr (!std::is_same_v<Solver, Eigen::SparseLU<Eigen::SparseMatrix<double>>>) {
            if (solver.info() != Eigen::Success) {
                return false;
            }
        }
        const auto factorize_start = SolveClock::now();
        solver.factorize(kff);
        attempt.factorize_ms = elapsed_ms(factorize_start);
        if (solver.info() != Eigen::Success) {
            return false;
        }
        const auto backsolve_start = SolveClock::now();
        Eigen::VectorXd solved = solver.solve(rhs);
        attempt.backsolve_ms = elapsed_ms(backsolve_start);
        if (solver.info() != Eigen::Success || !solved.allFinite()) {
            return false;
        }
        out = std::move(solved);
        return true;
    };

    // Canonical rung order: supernodal → simplicial → LU. A promoted rung still
    // leaves the others as fallbacks in canonical order, so forcing a rung can
    // never turn a solvable system into a failure.
#if defined(POLYMESH_WITH_CHOLMOD)
    const auto cholmod_rung = [&](SolvePhaseTimings& attempt, Eigen::VectorXd& out) {
        Eigen::CholmodSupernodalLLT<Eigen::SparseMatrix<double>> chol;
        return run(chol, attempt, out);
    };
#endif
    const auto ldlt_rung = [&](SolvePhaseTimings& attempt, Eigen::VectorXd& out) {
        Eigen::SimplicialLDLT<Eigen::SparseMatrix<double>> ldlt;
        return run(ldlt, attempt, out);
    };
    const auto lu_rung = [&](SolvePhaseTimings& attempt, Eigen::VectorXd& out) {
        Eigen::SparseLU<Eigen::SparseMatrix<double>> lu;
        return run(lu, attempt, out);
    };
    struct Rung {
        std::string_view label;
        std::function<bool(SolvePhaseTimings&, Eigen::VectorXd&)> factorize;
    };
    std::vector<Rung> ladder;
    ladder.reserve(3);
#if defined(POLYMESH_WITH_CHOLMOD)
    ladder.push_back({"CholmodSupernodalLLT", cholmod_rung});
#endif
    ladder.push_back({"SimplicialLDLT(AMD)", ldlt_rung});
    ladder.push_back({"SparseLU(COLAMD)", lu_rung});
    // Supported override: POLYMESH_FEA_DIRECT=cholmod|ldlt|lu leads the ladder; else ignored.
    if (const char* requested = std::getenv("POLYMESH_FEA_DIRECT"); requested != nullptr) {
        const std::string_view want = requested;
        const auto matches = [&](std::string_view label) {
            return (want == "cholmod" && label.starts_with("Cholmod")) ||
                   (want == "ldlt" && label.starts_with("Simplicial")) ||
                   (want == "lu" && label.starts_with("SparseLU"));
        };
        const auto it = std::find_if(ladder.begin(), ladder.end(),
                                     [&](const Rung& r) { return matches(r.label); });
        if (it != ladder.end()) {
            std::rotate(ladder.begin(), it, it + 1);
            emit_note(
                std::format("direct solve: POLYMESH_FEA_DIRECT={} leads the ladder", want));
        }
    }
    for (const auto& rung : ladder) {
        try_rung(rung.label, rung.factorize);
    }

    if (factorization.empty()) {
        throw FeaError(
            std::format("solve_elastostatics: factorization failed — system is singular "
                        "(insufficient constraints?); rungs tried: [{}]",
                        join_attempts(rungs)));
    }
    if (!rungs.empty()) {
        emit_note(std::format("direct solve: {} produced the answer after [{}]", factorization,
                              join_attempts(rungs)));
    } else {
        emit_note(std::format("direct solve: {}", factorization));
    }
    SolveCostMeasured measured;
    measured.method = "direct";
    measured.factor_nnz = symbolic_cost.factor_nnz;
    measured.flops =
        symbolic_cost.factor_flops + 4.0 * static_cast<double>(symbolic_cost.factor_nnz);
    measured.bytes = estimate_direct_solve_bytes(symbolic_cost);
    return {.u = std::move(uf), .cost = std::move(measured), .phases = phases};
}

ReducedSolveResult solve_reduced(const Eigen::SparseMatrix<double>& kff,
                                 const Eigen::VectorXd& rhs, const SolveOptions& options,
                                 const SolveCostEstimate& symbolic_cost) {
    const Eigen::Index nfree = kff.rows();
    const SolveMethod method = select_solve_method(nfree, options);
    if (nfree == 0) {
        // All displacements are prescribed. No factorization is needed, but
        // the caller still recovers reactions from the assembled stiffness.
        ReducedSolveResult prescribed;
        prescribed.cost.method = method == SolveMethod::kCG ? "cg-ichol" : "direct";
        if (method == SolveMethod::kCG && options.on_progress) {
            options.on_progress(0, cg_iteration_budget(nfree, options), 0.0);
        }
        return prescribed;
    }
    if (!rhs.allFinite()) {
        throw FeaError("solve_elastostatics: non-finite reduced load");
    }
    if (method == SolveMethod::kCG) {
        return solve_reduced_cg(kff, rhs, options, symbolic_cost);
    }
    return solve_reduced_direct(kff, rhs, options, symbolic_cost);
}

} // namespace

LinearSolveResult solve_elastostatics(const NodalMesh& mesh, const Material& material,
                                      const Dirichlet& dirichlet, const Eigen::VectorXd& loads,
                                      const SolveOptions& options,
                                      const LinearConstraints* constraints) {
    const auto call_start = SolveClock::now();
    const Eigen::Index ndof = 3 * static_cast<Eigen::Index>(mesh.nodes.size());
    if (loads.size() != ndof) {
        throw FeaError(std::format("solve_elastostatics: load vector size {} != 3N = {}",
                                   loads.size(), ndof));
    }
    if (!std::isfinite(options.cg_tol) || options.cg_tol <= 0.0) {
        throw FeaError("solve_elastostatics: cg_tol must be finite and positive");
    }
    if (!std::isfinite(options.cg_accept_tol) || options.cg_accept_tol <= 0.0) {
        throw FeaError("solve_elastostatics: cg_accept_tol must be finite and positive");
    }
    if (!loads.allFinite()) {
        throw FeaError("solve_elastostatics: load vector contains a non-finite value");
    }
    const bool has_linear_constraints = constraints != nullptr && !constraints->empty();
    if (has_linear_constraints) {
        constraints->validate(ndof);
    }
    const auto is_slave = [&](Eigen::Index dof) {
        return has_linear_constraints && dof >= 0 &&
               static_cast<std::uint64_t>(dof) <=
                   static_cast<std::uint64_t>(std::numeric_limits<std::uint32_t>::max()) &&
               constraints->is_slave(static_cast<std::uint32_t>(dof));
    };
    for (const auto& [dof, value] : dirichlet.dof_values) {
        if (dof < 0 || dof >= ndof) {
            throw FeaError(
                std::format("solve_elastostatics: constrained DOF {} out of range", dof));
        }
        if (!std::isfinite(value)) {
            throw FeaError(std::format(
                "solve_elastostatics: constrained DOF {} has a non-finite value", dof));
        }
        if (is_slave(dof)) {
            throw FeaError(std::format(
                "solve_elastostatics: Dirichlet-prescribed DOF {} is a linear-constraint "
                "slave; prescribe its unconstrained masters instead",
                dof));
        }
    }

    const Eigen::Index constrained_dofs =
        has_linear_constraints ? static_cast<Eigen::Index>(constraints->size()) : 0;
    const Eigen::Index system_dofs = ndof - constrained_dofs;
    const Eigen::Index nfree =
        system_dofs - static_cast<Eigen::Index>(dirichlet.dof_values.size());
    const auto symbolic_cost = analyze_solve_cost(mesh, dirichlet, constraints);
    if (symbolic_cost.nfree != nfree) {
        throw FeaError("solve_elastostatics: symbolic free-DOF count mismatch");
    }
    const auto estimate = estimate_solve_resources(mesh, nfree, symbolic_cost.factor_nnz);
    const auto budget = effective_memory_budget(options.max_mem_gb);
    const auto decision =
        decide_solve_method(nfree, options, estimate, budget.effective_cap_bytes);
    if (decision.estimated_bytes > budget.effective_cap_bytes) {
        const bool direct = decision.method == SolveMethod::kDirect;
        throw FeaError(std::format(
            "solve_elastostatics: estimated {} solve footprint {} exceeds "
            "effective memory cap "
            "{} (limiting term: {}); raise --max-mem <GB> or free system memory",
            direct ? "direct" : "CG", format_memory_bytes(decision.estimated_bytes),
            format_memory_bytes(budget.effective_cap_bytes),
            limiting_resource_term(estimate, direct)));
    }
    if (options.on_note) {
        if (!decision.note.empty()) {
            options.on_note(decision.note);
        } else if (decision.method == SolveMethod::kDirect) {
            // The concrete rung is reported by the ladder itself once it has
            // run; this note is the budget decision, so it names neither.
            options.on_note(std::format(
                "direct solve selected for {} free DOFs (estimated footprint {}, cap {})",
                nfree, format_memory_bytes(decision.estimated_bytes),
                format_memory_bytes(budget.effective_cap_bytes)));
        }
    }
    init_runtime_performance();

    SolveOptions selected_options = options;
    selected_options.method = decision.method;

    // Map original unconstrained DOFs to T columns in ascending original order.
    std::vector<Eigen::Index> original_to_system(static_cast<std::size_t>(ndof), -1);
    Eigen::Index system_index = 0;
    for (Eigen::Index dof = 0; dof < ndof; ++dof) {
        if (!is_slave(dof)) {
            original_to_system[static_cast<std::size_t>(dof)] = system_index++;
        }
    }
    std::map<Eigen::Index, double> system_dirichlet;
    for (const auto& [dof, value] : dirichlet.dof_values) {
        system_dirichlet.emplace(original_to_system[static_cast<std::size_t>(dof)], value);
    }

    const double preflight_ms = elapsed_ms(call_start);
    const auto assemble_start = SolveClock::now();
    auto k = assemble_stiffness(mesh, material);
    const double assemble_ms = elapsed_ms(assemble_start);
    const auto reduce_start = SolveClock::now();
    Eigen::SparseMatrix<double> k_system;
    Eigen::VectorXd f_system;
    if (has_linear_constraints) {
        const auto t = constraints->transform(ndof);
        Eigen::SparseMatrix<double> left = t.transpose() * k;
        k_system = left * t;
        f_system = t.transpose() * loads;
    } else {
        // Eigen 3.4 copies sparse matrices on move assignment. Transfer the
        // assembled storage directly to avoid retaining a second copy of K.
        k_system.swap(k);
        f_system = loads;
    }

    // Map constrained-system DOFs to Dirichlet-free indices; -1 is prescribed.
    std::vector<Eigen::Index> reduced(static_cast<std::size_t>(system_dofs), -1);
    Eigen::Index reduced_count = 0;
    for (Eigen::Index dof = 0; dof < system_dofs; ++dof) {
        if (!system_dirichlet.contains(dof)) {
            reduced[static_cast<std::size_t>(dof)] = reduced_count++;
        }
    }

    // Reduced system: K_ff u_f = f_f - K_fc u_c.
    Eigen::VectorXd rhs(reduced_count);
    for (Eigen::Index dof = 0; dof < system_dofs; ++dof) {
        const auto r = reduced[static_cast<std::size_t>(dof)];
        if (r >= 0) {
            rhs[r] = f_system[dof];
        }
    }
    // K_ff is a SELECTION of K_system's entries, not a sum of them, so it is
    // built straight into compressed storage: one pass to count the surviving
    // entries per free column and to fold the prescribed columns into the rhs,
    // one pass to copy (rows are already ascending per column; no sort needed).
    Eigen::SparseMatrix<double> kff(reduced_count, reduced_count);
    std::vector<int> column_counts(static_cast<std::size_t>(reduced_count) + 1, 0);
    std::uint64_t kept = 0;
    for (Eigen::Index outer = 0; outer < k_system.outerSize(); ++outer) {
        const auto col = reduced[static_cast<std::size_t>(outer)];
        const double prescribed = col < 0 ? system_dirichlet.at(outer) : 0.0;
        if (col < 0 && prescribed == 0.0) {
            continue;
        }
        for (Eigen::SparseMatrix<double>::InnerIterator it(k_system, outer); it; ++it) {
            const auto row = reduced[static_cast<std::size_t>(it.row())];
            if (row < 0) {
                continue;
            }
            if (col >= 0) {
                ++column_counts[static_cast<std::size_t>(col) + 1];
                ++kept;
            } else {
                rhs[row] -= it.value() * prescribed;
            }
        }
    }
    if (kept > static_cast<std::uint64_t>(std::numeric_limits<int>::max())) {
        throw FeaError(std::format(
            "solve_elastostatics: {} reduced-system nonzeros exceed the {} that Eigen's "
            "int sparse index can address; coarsen the mesh",
            kept, std::numeric_limits<int>::max()));
    }
    kff.resizeNonZeros(static_cast<Eigen::Index>(kept));
    {
        int* const kff_outer = kff.outerIndexPtr();
        int* const kff_inner = kff.innerIndexPtr();
        double* const kff_values = kff.valuePtr();
        for (std::size_t c = 0; c < static_cast<std::size_t>(reduced_count); ++c) {
            column_counts[c + 1] += column_counts[c];
            kff_outer[c] = column_counts[c];
        }
        kff_outer[static_cast<std::size_t>(reduced_count)] = static_cast<int>(kept);
        for (Eigen::Index outer = 0; outer < k_system.outerSize(); ++outer) {
            const auto col = reduced[static_cast<std::size_t>(outer)];
            if (col < 0) {
                continue;
            }
            auto at = column_counts[static_cast<std::size_t>(col)];
            for (Eigen::SparseMatrix<double>::InnerIterator it(k_system, outer); it; ++it) {
                const auto row = reduced[static_cast<std::size_t>(it.row())];
                if (row < 0) {
                    continue;
                }
                kff_inner[at] = static_cast<int>(row);
                kff_values[at] = it.value();
                ++at;
            }
        }
    }
    const double reduce_ms = elapsed_ms(reduce_start);

    // The allocation-free preflight above uses the post-constraint free count;
    // kAuto may downgrade direct to CG when only the iterative footprint fits.
    ReducedSolveResult reduced_solve =
        solve_reduced(kff, rhs, selected_options, symbolic_cost);

    const auto recover_start = SolveClock::now();
    Eigen::VectorXd u_system(system_dofs);
    for (Eigen::Index dof = 0; dof < system_dofs; ++dof) {
        const auto r = reduced[static_cast<std::size_t>(dof)];
        u_system[dof] = r >= 0 ? reduced_solve.u[r] : system_dirichlet.at(dof);
    }
    const Eigen::VectorXd system_reactions = k_system * u_system - f_system;
    Eigen::VectorXd reactions = Eigen::VectorXd::Zero(ndof);
    for (const auto& [dof, value] : dirichlet.dof_values) {
        (void)value;
        const Eigen::Index system_dof = original_to_system[static_cast<std::size_t>(dof)];
        reactions[dof] = system_reactions[system_dof];
    }
    Eigen::VectorXd u =
        has_linear_constraints ? constraints->recover(u_system, ndof) : std::move(u_system);

    SolvePhaseTimings phases = reduced_solve.phases;
    phases.preflight_ms = preflight_ms;
    phases.assemble_ms = assemble_ms;
    phases.reduce_ms = reduce_ms;
    phases.backsolve_ms += elapsed_ms(recover_start);
    phases.total_ms = elapsed_ms(call_start);
    return {.u = std::move(u),
            .reactions = std::move(reactions),
            .reactions_complete = !has_linear_constraints,
            .cost = std::move(reduced_solve.cost),
            .phases = phases};
}

double strain_energy(const NodalMesh& mesh, const Material& material,
                     const Eigen::VectorXd& u) {
    const auto k = assemble_stiffness(mesh, material);
    return 0.5 * u.dot(k * u);
}

} // namespace polymesh::fea
