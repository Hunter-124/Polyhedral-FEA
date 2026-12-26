// SPDX-License-Identifier: BSD-3-Clause
// CadModel: STEP/BREP import, tessellation, scaling, and load_cad dispatch.
// Projection queries live in cad_projection.cpp; inspection/sampling in
// cad_brep_inspect.cpp.
#include "geom/cad_model.hpp"

#include "geom/stl.hpp" // detail::weld

#include <cctype>
#include <cmath>
#include <format>
#include <string>
#include <utility>
#include <vector>

#ifdef POLYMESH_WITH_OCC

#include <BRepAdaptor_Curve.hxx>
#include <BRepBndLib.hxx>
#include <BRepBuilderAPI_Transform.hxx>
#include <BRepMesh_IncrementalMesh.hxx>
#include <BRepTools.hxx>
#include <BRepTools_ReShape.hxx>
#include <BRep_Builder.hxx>
#include <BRep_Tool.hxx>
#include <Bnd_Box.hxx>
#include <IFSelect_ReturnStatus.hxx>
#include <Poly_Triangulation.hxx>
#include <STEPControl_Reader.hxx>
#include <TopAbs.hxx>
#include <TopAbs_Orientation.hxx>
#include <TopExp.hxx>
#include <TopExp_Explorer.hxx>
#include <TopLoc_Location.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Face.hxx>
#include <TopoDS_Shape.hxx>
#include <TopoDS_Vertex.hxx>
#include <TopoDS_Wire.hxx>
#include <gp_Pnt.hxx>
#include <gp_Trsf.hxx>

#include <algorithm>
#include <array>
#include <memory>

#endif // POLYMESH_WITH_OCC

namespace polymesh::geom {

#ifdef POLYMESH_WITH_OCC

namespace {

// Linear sag tolerance as a fraction of the bbox diagonal. Tight enough that a
// curved wall (pipe/fillet) is represented with sub-percent chord deviation.
constexpr double kDeflectionFraction = 5e-4;
constexpr double kMinDeflection = 1e-6;
// Angular deflection (radians) between adjacent facet normals on a curved face.
// 0.2 rad ≈ 11.5° → a cylinder gets ~30 facets around; curved-face fidelity
// comes first.
constexpr double kAngularDeflection = 0.2;

Soup triangulate_shape(const TopoDS_Shape& shape, double deflection,
                       double angular_deflection) {
    BRepMesh_IncrementalMesh mesher(shape, deflection, Standard_False, angular_deflection,
                                    Standard_True);
    (void)mesher;

    Soup soup;
    for (TopExp_Explorer exp(shape, TopAbs_FACE); exp.More(); exp.Next()) {
        const TopoDS_Face& face = TopoDS::Face(exp.Current());
        TopLoc_Location loc;
        const Handle(Poly_Triangulation) tri = BRep_Tool::Triangulation(face, loc);
        if (tri.IsNull() || tri->NbTriangles() == 0) {
            continue;
        }
        const gp_Trsf trsf = loc.Transformation();
        const bool reverse = face.Orientation() == TopAbs_REVERSED;
        const Standard_Integer ntri = tri->NbTriangles();
        for (Standard_Integer i = 1; i <= ntri; ++i) {
            Standard_Integer n1 = 0, n2 = 0, n3 = 0;
            tri->Triangle(i).Get(n1, n2, n3);
            if (reverse) {
                std::swap(n2, n3);
            }
            const gp_Pnt p1 = tri->Node(n1).Transformed(trsf);
            const gp_Pnt p2 = tri->Node(n2).Transformed(trsf);
            const gp_Pnt p3 = tri->Node(n3).Transformed(trsf);
            // Skip zero-area facets (OCC tessellation can emit them on spheres).
            const double ax = p2.X() - p1.X(), ay = p2.Y() - p1.Y(), az = p2.Z() - p1.Z();
            const double bx = p3.X() - p1.X(), by = p3.Y() - p1.Y(), bz = p3.Z() - p1.Z();
            const double cx = ay * bz - az * by, cy = az * bx - ax * bz,
                         cz = ax * by - ay * bx;
            const double area2 = cx * cx + cy * cy + cz * cz;
            if (area2 < 1e-30) {
                continue;
            }
            soup.push_back({static_cast<double>(p1.X()), static_cast<double>(p1.Y()),
                            static_cast<double>(p1.Z()), static_cast<double>(p2.X()),
                            static_cast<double>(p2.Y()), static_cast<double>(p2.Z()),
                            static_cast<double>(p3.X()), static_cast<double>(p3.Y()),
                            static_cast<double>(p3.Z())});
        }
    }
    return soup;
}

void fill_bbox(const TopoDS_Shape& shape, Eigen::Vector3d& lo, Eigen::Vector3d& hi) {
    Bnd_Box box;
    BRepBndLib::Add(shape, box);
    if (box.IsVoid()) {
        lo = Eigen::Vector3d::Zero();
        hi = Eigen::Vector3d::Zero();
        return;
    }
    Standard_Real xmin = 0, ymin = 0, zmin = 0, xmax = 0, ymax = 0, zmax = 0;
    box.Get(xmin, ymin, zmin, xmax, ymax, zmax);
    lo = Eigen::Vector3d(static_cast<double>(xmin), static_cast<double>(ymin),
                         static_cast<double>(zmin));
    hi = Eigen::Vector3d(static_cast<double>(xmax), static_cast<double>(ymax),
                         static_cast<double>(zmax));
}

std::vector<TopoDS_Edge> edges_of(const TopoDS_Shape& wire) {
    std::vector<TopoDS_Edge> edges;
    for (TopExp_Explorer exp(wire, TopAbs_EDGE); exp.More(); exp.Next()) {
        edges.push_back(TopoDS::Edge(exp.Current()));
    }
    return edges;
}

// Two edges drawn along one curve between the same vertices.
bool same_line(const TopoDS_Edge& a, const TopoDS_Edge& b) {
    if (a.IsSame(b)) {
        return true;
    }
    if (BRep_Tool::Degenerated(a) || BRep_Tool::Degenerated(b)) {
        return false;
    }
    TopoDS_Vertex a0, a1, b0, b1;
    TopExp::Vertices(a, a0, a1);
    TopExp::Vertices(b, b0, b1);
    if (a0.IsNull() || a1.IsNull() || b0.IsNull() || b1.IsNull() ||
        !((a0.IsSame(b0) && a1.IsSame(b1)) || (a0.IsSame(b1) && a1.IsSame(b0)))) {
        return false;
    }
    const BRepAdaptor_Curve on_a(a), on_b(b);
    const auto at = [](const BRepAdaptor_Curve& c, double s) {
        return c.Value((1.0 - s) * c.FirstParameter() + s * c.LastParameter());
    };
    const double tol = std::max(BRep_Tool::Tolerance(a), BRep_Tool::Tolerance(b));
    const auto along = [&](bool turned) {
        return std::ranges::all_of(std::array{0.25, 0.5, 0.75}, [&](double s) {
            return at(on_a, s).Distance(at(on_b, turned ? 1.0 - s : s)) <= tol;
        });
    };
    return along(false) || along(true);
}

// Where a boss touches the edge of its plate, a union can store the rim of the boss twice on
// the plate. Two rims of one hole cancel out: the plate then runs on across the boss, and a
// bore in the boss seems to have a wall in it. One of them is enough.
TopoDS_Shape without_repeated_rims(const TopoDS_Shape& shape) {
    const Handle(BRepTools_ReShape) edit = new BRepTools_ReShape;
    bool found = false;
    for (TopExp_Explorer faces(shape, TopAbs_FACE); faces.More(); faces.Next()) {
        std::vector<std::vector<TopoDS_Edge>> rims;
        const TopoDS_Wire outline = BRepTools::OuterWire(TopoDS::Face(faces.Current()));
        for (TopExp_Explorer exp(faces.Current(), TopAbs_WIRE); exp.More(); exp.Next()) {
            if (exp.Current().IsSame(outline)) {
                continue;
            }
            auto rim = edges_of(exp.Current());
            const bool repeated = std::ranges::any_of(rims, [&](const auto& other) {
                return other.size() == rim.size() &&
                       std::ranges::all_of(rim, [&](const TopoDS_Edge& e) {
                           return std::ranges::any_of(
                               other, [&](const TopoDS_Edge& o) { return same_line(e, o); });
                       });
            });
            if (repeated) {
                edit->Remove(exp.Current());
                found = true;
            } else if (!rim.empty()) {
                rims.push_back(std::move(rim));
            }
        }
    }
    return found ? edit->Apply(shape) : shape;
}

} // namespace

struct CadModel::Impl {
    TopoDS_Shape shape;
};

CadModel CadModel::load_step(const std::filesystem::path& path) {
    const std::string path_str = path.string();
    STEPControl_Reader reader;
    const IFSelect_ReturnStatus status = reader.ReadFile(path_str.c_str());
    if (status != IFSelect_RetDone) {
        throw GeomError(std::format("cannot read STEP file '{}'", path_str));
    }
    if (reader.NbRootsForTransfer() == 0) {
        throw GeomError(std::format("STEP file '{}' has no transferable roots", path_str));
    }
    const Standard_Integer ntrans = reader.TransferRoots();
    if (ntrans == 0) {
        throw GeomError(std::format("STEP file '{}': failed to transfer geometry", path_str));
    }
    TopoDS_Shape shape = reader.OneShape();
    if (shape.IsNull()) {
        throw GeomError(std::format("STEP file '{}' produced an empty shape", path_str));
    }
    shape = without_repeated_rims(shape);

    CadModel model;
    model.impl_ = std::make_shared<Impl>();
    model.impl_->shape = shape;
    model.name_ = path.filename().string();
    fill_bbox(shape, model.bbox_min_, model.bbox_max_);
    return model;
}

CadModel CadModel::load_brep(const std::filesystem::path& path) {
    const std::string path_str = path.string();
    TopoDS_Shape shape;
    BRep_Builder builder;
    if (!BRepTools::Read(shape, path_str.c_str(), builder)) {
        throw GeomError(std::format("cannot read BREP file '{}'", path_str));
    }
    if (shape.IsNull()) {
        throw GeomError(std::format("BREP file '{}' produced an empty shape", path_str));
    }
    CadModel model;
    model.impl_ = std::make_shared<Impl>();
    model.impl_->shape = without_repeated_rims(shape);
    model.name_ = path.filename().string();
    fill_bbox(model.impl_->shape, model.bbox_min_, model.bbox_max_);
    return model;
}

bool CadModel::empty() const noexcept { return !impl_ || impl_->shape.IsNull(); }

bool CadModel::has_brep() const noexcept { return !empty(); }

double CadModel::bbox_diagonal() const noexcept { return (bbox_max_ - bbox_min_).norm(); }

TriSurface CadModel::tessellate(double deflection, double angular_deflection) const {
    if (empty()) {
        throw GeomError("CadModel::tessellate: empty model");
    }
    double defl = deflection;
    if (defl <= 0.0) {
        const double diag = bbox_diagonal();
        defl = std::max(kMinDeflection, kDeflectionFraction * (diag > 0.0 ? diag : 1.0));
    }
    const double ang = angular_deflection > 0.0 ? angular_deflection : kAngularDeflection;
    const Soup soup = triangulate_shape(impl_->shape, defl, ang);
    if (soup.empty()) {
        throw GeomError("CadModel::tessellate: triangulation produced no triangles");
    }
    TriSurface surface = detail::weld(soup);
    surface.validate();
    return surface;
}

CadModel CadModel::scaled(double factor) const {
    if (!(factor > 0.0) || !std::isfinite(factor)) {
        throw GeomError(std::format("CadModel::scaled: factor must be finite and positive "
                                    "(got {:.6g})",
                                    factor));
    }
    CadModel out;
    out.name_ = name_;
    if (empty()) {
        out.impl_ = impl_;
        out.bbox_min_ = bbox_min_ * factor;
        out.bbox_max_ = bbox_max_ * factor;
        return out;
    }
    gp_Trsf trsf;
    trsf.SetScale(gp_Pnt(0.0, 0.0, 0.0), factor);
    BRepBuilderAPI_Transform transform(impl_->shape, trsf, /*Copy=*/Standard_True);
    if (!transform.IsDone()) {
        throw GeomError(std::format("CadModel::scaled: transform by {:.6g} failed", factor));
    }
    const TopoDS_Shape shape = transform.Shape();
    if (shape.IsNull()) {
        throw GeomError(std::format(
            "CadModel::scaled: transform by {:.6g} produced an empty shape", factor));
    }
    out.impl_ = std::make_shared<Impl>();
    out.impl_->shape = shape;
    fill_bbox(out.impl_->shape, out.bbox_min_, out.bbox_max_);
    return out;
}

const void* CadModel::shape_handle() const noexcept {
    if (empty()) {
        return nullptr;
    }
    return static_cast<const void*>(&impl_->shape);
}

#else // !POLYMESH_WITH_OCC

struct CadModel::Impl {};

CadModel CadModel::load_step(const std::filesystem::path& path) {
    (void)path;
    throw GeomError("OpenCASCADE not enabled");
}

CadModel CadModel::load_brep(const std::filesystem::path& path) {
    (void)path;
    throw GeomError("OpenCASCADE not enabled");
}

bool CadModel::empty() const noexcept { return true; }

bool CadModel::has_brep() const noexcept { return false; }

double CadModel::bbox_diagonal() const noexcept { return (bbox_max_ - bbox_min_).norm(); }

TriSurface CadModel::tessellate(double /*deflection*/, double /*angular_deflection*/) const {
    throw GeomError("OpenCASCADE not enabled");
}

CadModel CadModel::scaled(double factor) const {
    // No BRep exists in this build, so there is nothing to transform; only the
    // stored (zero) bbox scales. Rejecting a bad factor stays identical.
    if (!(factor > 0.0) || !std::isfinite(factor)) {
        throw GeomError(std::format("CadModel::scaled: factor must be finite and positive "
                                    "(got {:.6g})",
                                    factor));
    }
    CadModel out;
    out.name_ = name_;
    out.impl_ = impl_;
    out.bbox_min_ = bbox_min_ * factor;
    out.bbox_max_ = bbox_max_ * factor;
    return out;
}

const void* CadModel::shape_handle() const noexcept { return nullptr; }

#endif // POLYMESH_WITH_OCC

CadModel load_cad(const std::filesystem::path& path) {
    const std::string ext = path.extension().string();
    std::string lower;
    lower.reserve(ext.size());
    for (char c : ext) {
        lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    if (lower == ".step" || lower == ".stp") {
        return CadModel::load_step(path);
    }
    if (lower == ".brep" || lower == ".brp") {
        return CadModel::load_brep(path);
    }
    throw GeomError(
        std::format("load_cad: unsupported extension '{}' (use .step/.stp/.brep)", ext));
}

} // namespace polymesh::geom
