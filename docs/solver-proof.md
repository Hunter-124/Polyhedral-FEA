# What the linear elastic solver can prove

Scope at `c84906d3` on master. The arguments below concern exact arithmetic for the indicated
formulas. They do not certify a compiled executable, arbitrary meshes, physical material data,
or maximum stress at a singularity.

## 1. Which displacement minimizes energy?

For small-strain 3D isotropic elasticity take $E>0$, $-1<\nu<1/2$,
$\mu=E/[2(1+\nu)]$ and $K_b=E/[3(1-2\nu)]$. Write $\lambda=K_b-2\mu/3$.
The [strain operator](../src/fea/src/strain_displacement.hpp) uses engineering shear,
so [the material matrix](../src/fea/src/material.cpp) gives, for symmetric strain $e$,

$$
e_V^T D e_V=2\mu\,\|\operatorname{dev}e\|_F^2+K_b(\operatorname{tr}e)^2.
$$

Indeed, the normal block gives $2\mu\sum_i e_{ii}^2+\lambda(\operatorname{tr}e)^2$.
The shear contribution is $4\mu\sum_{i<j}e_{ij}^2$. Both terms in the decomposed
form have positive coefficients. Zero energy therefore requires zero strain.

Consider a connected Lipschitz solid with sufficient prescribed displacements to exclude
every infinitesimal rigid motion. Assume bounded loads on its admissible displacement space
and compatible prescribed values. The integrated strain product $a(u,v)$ is a coercive
inner product on homogeneous variations by Korn's inequality. The solution of
$a(u,v)=L(v)$ for every such variation uniquely minimizes
$\Pi(u)=a(u,u)/2-L(u)$ because $\Pi(u+v)-\Pi(u)=a(v,v)/2$.

For [conforming finite elements](../src/fea/src/assembly.cpp) assume exact geometry,
exact integration of the stiffness and load forms on the discrete space, conforming
interfaces, and a representable boundary trace. Let $u_h$ be the exact discrete solution.
Subtract the two equations on every discrete homogeneous variation $v_h$ to obtain
$a(u-u_h,v_h)=0$. For every admissible discrete $w_h$, expansion then gives

$$
\|u-w_h\|_a^2=\|u-u_h\|_a^2+\|u_h-w_h\|_a^2.
$$

Thus $u_h$ is the best energy approximation, and an exactly representable solution
has zero discretization error. If a shape-regular family admits a degree-$p$ interpolant
with energy error bounded by $C h^p |u|_{H^{p+1}}$, choosing it for $w_h$ transfers
that bound to $u_h$. This is a conditional upper bound. A nonzero leading error term
is needed to expect an observed rate of precisely $p$. Distorted mapped cells, numerical
quadrature, approximated boundary traces and stabilization require separate consistency
and stability estimates. In particular the cubic manufactured displacement in
[the convergence test](../tests/test_mms_convergence.cpp) has interpolated boundary
values. Its two-grid slope is empirical evidence.

## 2. How accurately was the discrete system solved?

In [solve_elastostatics](../src/fea/src/solve.cpp), combine the linear constraint transform
and free-column selection into $P$. Let $g$ be the transformed prescribed displacement.
Then $u_h=g+Px$, and varying the assembled energy in each free direction gives

$$
A x=b,\qquad A=P^T K P,\qquad b=P^T(f-Kg).
$$

The subtraction includes nonzero prescribed displacements. The full vector $Ku_h-f$
contains reactions. Free equilibrium requires $P^T(Ku_h-f)=0$. Assume $K$ symmetric
positive semidefinite, $P$ full column rank and $\operatorname{range}P\cap\ker K=\{0\}$.
Then $y^TAy=(Py)^TK(Py)>0$ for $y\ne0$. This excludes disconnected unsupported
parts and spurious zero-energy modes. Positive diagonal entries alone are insufficient.

For either a direct or iterative answer $\widehat x$, independently recompute
$r=b-A\widehat x$ after undoing all scaling. Since $x-\widehat x=A^{-1}r$,

$$
\|x-\widehat x\|_A^2=r^T A^{-1}r,\qquad
\frac{\|x-\widehat x\|_A}{\|x\|_A}
\le \sqrt{\kappa_2(A)}\,\frac{\|r\|_2}{\|b\|_2}.
$$

The inequality follows by bounding the numerator and denominator squared with
$1/\lambda_{\min}$ and $1/\lambda_{\max}$ respectively. For zero RHS use the absolute
identity. Under section 1's assumptions, the squared algebraic energy error adds to
the squared discretization error by orthogonality. For a linear output $q^Tx$, solving
$Az=q$ gives the exact discrete output error $z^Tr$. With an approximate adjoint
$\widehat z$ the remaining error has magnitude at most
$\|q-A\widehat z\|_2\|r\|_2/\lambda_{\min}(A)$.

A quantitative certificate needs a justified positive lower eigenvalue bound and
allowances for assembly and residual roundoff. [The CG options](../src/fea/include/fea/solve.hpp)
distinguish a target of $10^{-8}$ and a fallback acceptance threshold of $10^{-6}$.
Record which one was achieved. For example, take $A=\operatorname{diag}(1,10^{-12})$,
$b=(1,10^{-6})^T$ and $\widehat x=(1,0)^T$. Relative residual is below $10^{-6}$,
yet $x=(1,10^6)^T$ and relative energy error is $1/\sqrt{2}$. A successful residual
check alone supplies no universal displacement tolerance.

## 3. What does first-order polyhedral stabilization preserve?

For [vem_stiffness_k1](../src/fea/src/vem.cpp) assume a closed solid of positive volume
$V$, correctly oriented planar faces, nondegenerate face weights, and a full-rank
12-column affine basis. The face weights integrate affine values exactly. On each signed
triangle in the face fan the average equals the mean at its three vertices. The fan
center is the mean of the vertices, giving its weight $1/(3n)$ at each vertex.
The two adjacent triangle areas contribute the other two terms in the source formula.
Hence the boundary sum divided by volume recovers the exact gradient of any affine field
by the divergence theorem.

Writing $Q$ for an orthonormal affine basis, the cell energy is

$$
d^T K_v d=V(Bd)^TD(Bd)+\alpha\|(I-QQ^T)d\|_2^2.
$$

For a nonempty complement assume positive stabilization as in the trace formula.
Zero energy forces an affine vector with zero symmetric gradient, precisely three
translations and three rotations. When the complement is empty all vectors are already
affine. Affine strains have exact cell energy. Uniform stability on degenerating families
and order-two behavior on arbitrary polyhedra remain separate questions.

### A check that distinguishes trace matching from matrix equality

On $[-1,1]^3$ take vertex values of $u=(xyz,0,0)$. By sign symmetry these values
are orthogonal to all affine fields and all face averages vanish. Their squared norm
is 8. Each corner has mean shape gradient $(\pm1,\pm1,\pm1)/8$, so the consistency
trace is $3(\lambda+4\mu)$ after summing all 24 vector basis functions. The complement
has dimension 12. Thus $\alpha=(7/9)\,3(\lambda+4\mu)/12$ and $d^TK_vd=8\alpha$.

Fully integrated Hex8 represents $xyz$ exactly. Integrating
$(\lambda+2\mu)y^2z^2+\mu x^2z^2+\mu x^2y^2$ gives
$d^T K_{\mathrm{Hex8}}d=8(\lambda+4\mu)/9$. The ratio is **7/4**.
This is a predicted difference for one energy mode. It cannot be interpreted as a
75% error in general loads. Both elements can pass constant-strain checks.

## 4. Evidence to collect for each claim

| Claim | Existing check | Additional evidence needed for a wider claim |
| --- | --- | --- |
| Algebraic agreement | [Iterative solves](../tests/test_iterative_solve.cpp) | Save unscaled residuals, reactions, target versus fallback and a reference on the identical constrained matrix. |
| Smooth FEM convergence | [Manufactured solutions](../tests/test_mms_convergence.cpp) | Add a third refinement, independently integrated error, nonuniform cells and multiple fields. Report norms and rates separately. |
| Polyhedral consistency | [VEM tests](../tests/test_vem.cpp) | Test skew non-hex cells, complement eigenvalues, the mode above and refinement on genuine polyhedral families. |
| Physical prediction | Outside these proofs | Compare specified outputs against measured data with documented load, fixture, material and instrument uncertainties. |

Background on [Galerkin orthogonality and optimality](https://www.ams.sunysb.edu/~jiao/teaching/ams527/lectures/19_FEM.pdf#page=30).
