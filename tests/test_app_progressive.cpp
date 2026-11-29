/****************************************************************************
** Copyright (c) 2026, Fougue SAS <https://www.fougue.pro>
** SPDX-License-Identifier: BSD-2-Clause
****************************************************************************/

#include "test_app.h"

#include "../src/app/progressive_mesh.h"
#include "../src/app/preview_cache.h"
#include "../src/base/application.h"
#include "../src/base/brep_utils.h"
#include "../src/base/document.h"
#include "../src/base/mesh_utils.h"

#include <BRepBuilderAPI_Copy.hxx>
#include <BRepBuilderAPI_MakeEdge.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <BRepPrimAPI_MakeSphere.hxx>
#include <BRepTools.hxx>
#include <BRep_Builder.hxx>
#include <BRep_Tool.hxx>
#include <Geom_CylindricalSurface.hxx>
#include <Precision.hxx>
#include <TopExp_Explorer.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Compound.hxx>
#include <TopoDS_Shell.hxx>
#include <gp_Circ.hxx>

#include <QtCore/QCryptographicHash>
#include <QtCore/QDataStream>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QTemporaryDir>

#include <atomic>
#include <cmath>
#include <vector>

namespace Mayo {
namespace {

struct ProgressiveFixture {
    ApplicationPtr app = makeOccHandle<Application>();
    DocumentPtr doc = app->newDocument();

    ~ProgressiveFixture() { app->closeDocument(doc); }

    TDF_Label addShape(const TopoDS_Shape& shape)
    {
        const TDF_Label label = doc->newEntityShapeLabel();
        doc->xcaf().setShape(label, shape);
        return label;
    }

    TDF_Label addAssembly()
    {
        return this->addShape(BRepUtils::makeEmptyCompound());
    }
};

TopLoc_Location translated(double x, double y = 0, double z = 0)
{
    gp_Trsf trsf;
    trsf.SetTranslation(gp_Vec(x, y, z));
    return TopLoc_Location(trsf);
}

std::size_t triangleCount(const TopoDS_Shape& shape)
{
    std::size_t count = 0;
    for (TopExp_Explorer it(shape, TopAbs_FACE); it.More(); it.Next()) {
        TopLoc_Location location;
        const auto& mesh = BRep_Tool::Triangulation(TopoDS::Face(it.Current()), location);
        if (mesh)
            count += mesh->NbTriangles();
    }

    return count;
}

TopoDS_Compound compoundOf(const TopoDS_Shape& first, const TopoDS_Shape& second)
{
    TopoDS_Compound compound = BRepUtils::makeEmptyCompound();
    BRepUtils::addShape(&compound, first);
    BRepUtils::addShape(&compound, second);
    return compound;
}

void addMeshPreparationData()
{
    QTest::addColumn<bool>("wholeRoot");
    QTest::newRow("incremental products") << false;
    QTest::newRow("whole root then snapshot") << true;
}

ProgressiveMesh::Result prepareSnapshots(
        const TDF_Label& label, const BRepMeshingOptions& options,
        const ProgressiveMesh::Publish& publish, bool wholeRoot)
{
    if (wholeRoot) {
        const auto result = ProgressiveMesh::computeFinal(label, options, nullptr);
        if (result != ProgressiveMesh::Result::Completed)
            return result;
        return ProgressiveMesh::snapshotMeshed(label, nullptr, publish);
    }

    return ProgressiveMesh::compute(label, options, nullptr, publish);
}

} // namespace

void TestApp::ProgressiveMesh_sharedInstances_test_data()
{
    addMeshPreparationData();
}

void TestApp::ProgressiveMesh_sharedInstances_test()
{
    QFETCH(bool, wholeRoot);
    ProgressiveFixture fixture;
    const auto shapeTool = fixture.doc->xcaf().shapeTool();
    TopoDS_Shape placedPart = BRepPrimAPI_MakeBox(10, 20, 30);
    placedPart.Location(translated(5, 6, 7));
    const TDF_Label part = fixture.addShape(placedPart);
    const TDF_Label nested = fixture.addAssembly();
    shapeTool->AddComponent(nested, part, translated(30, 40));
    const TDF_Label root = fixture.addAssembly();
    shapeTool->AddComponent(root, part, translated(100));
    const TDF_Label nestedOccurrence = shapeTool->AddComponent(root, nested, translated(200, 300));
    fixture.doc->xcaf().colorTool()->SetColor(nestedOccurrence, Quantity_NOC_RED, XCAFDoc_ColorSurf);
    shapeTool->UpdateAssemblies();

    std::vector<MeshPreview> previews;
    const auto result = prepareSnapshots(root, {}, [&](MeshPreview&& preview) {
        previews.push_back(std::move(preview));
        return true;
    }, wholeRoot);
    QVERIFY(result == ProgressiveMesh::Result::Completed);
    QCOMPARE(previews.size(), std::size_t(1));
    const MeshPreview& preview = previews.front();
    QCOMPARE(preview.instances.size(), std::size_t(2));
    QCOMPARE(preview.triangleCount, std::size_t(12));
    QVERIFY(preview.shape.Location().IsIdentity());
    const gp_Pnt origin;
    const gp_Pnt first = origin.Transformed(preview.instances[0].location.Transformation());
    const gp_Pnt second = origin.Transformed(preview.instances[1].location.Transformation());
    QVERIFY(first.Distance(gp_Pnt(105, 6, 7)) < 1e-9);
    QVERIFY(second.Distance(gp_Pnt(235, 346, 7)) < 1e-9);
    QVERIFY(!preview.instances[0].color);
    QVERIFY(preview.instances[1].color.has_value());
    QVERIFY(preview.instances[1].color->GetRGB().IsEqual(Quantity_Color(Quantity_NOC_RED)));
    QVERIFY(!preview.rootBounds.IsVoid());
}

void TestApp::ProgressiveMesh_detachedSnapshots_test_data()
{
    addMeshPreparationData();
}

void TestApp::ProgressiveMesh_detachedSnapshots_test()
{
    QFETCH(bool, wholeRoot);
    ProgressiveFixture fixture;
    const TopoDS_Shape source = BRepPrimAPI_MakeSphere(20);
    const TDF_Label label = fixture.addShape(source);
    MeshPreview preview;
    QVERIFY(prepareSnapshots(label, {}, [&](MeshPreview&& value) {
        preview = std::move(value);
        return true;
    }, wholeRoot) == ProgressiveMesh::Result::Completed);
    QVERIFY(!preview.shape.IsNull());

    const TopoDS_Face sourceFace = TopoDS::Face(TopExp_Explorer(source, TopAbs_FACE).Current());
    const TopoDS_Face previewFace = TopoDS::Face(TopExp_Explorer(preview.shape, TopAbs_FACE).Current());
    QVERIFY(!sourceFace.IsPartner(previewFace));
    QVERIFY(BRep_Tool::Surface(previewFace).IsNull());
    TopLoc_Location sourceLoc, previewLoc;
    const auto sourceMesh = BRep_Tool::Triangulation(sourceFace, sourceLoc);
    const auto previewMesh = BRep_Tool::Triangulation(previewFace, previewLoc);
    QVERIFY(sourceMesh && previewMesh);
    QVERIFY(sourceMesh.get() != previewMesh.get());
    QVERIFY(previewMesh->HasNormals());
    const gp_Pnt originalNode = previewMesh->Node(1);
    const std::size_t originalCount = triangleCount(preview.shape);
    MeshUtils::setNode(sourceMesh, 1, gp_Pnt(999, 888, 777));
    QVERIFY(previewMesh->Node(1).Distance(originalNode) < 1e-12);

    BRepTools::Clean(source);
    BRepMeshingOptions finer;
    finer.quality = BRepMeshingOptions::Quality::VeryPrecise;
    BRepMeshingUtils::compute(source, finer);
    QCOMPARE(triangleCount(preview.shape), originalCount);
    QVERIFY(previewMesh->Node(1).Distance(originalNode) < 1e-12);
}

void TestApp::ProgressiveMesh_detachedConversionProduct_test()
{
    TopoDS_Shape source = BRepPrimAPI_MakeBox(10, 20, 30);
    gp_Trsf intrinsic;
    intrinsic.SetRotation(gp_Ax1(gp_Pnt(3, 4, 5), gp_Dir(0, 0, 1)), 0.63);
    intrinsic.SetTranslationPart(gp_Vec(11, 17, 23));
    source.Location(TopLoc_Location(intrinsic));
    const TopoDS_Shape detached = BRepBuilderAPI_Copy(source, true, false).Shape();
    gp_Trsf placement;
    placement.SetRotation(gp_Ax1(gp_Pnt(), gp_Dir(1, 0, 0)), 0.41);
    placement.SetTranslationPart(gp_Vec(80, 130, -40));
    const std::vector<TopLoc_Location> instances{ TopLoc_Location(placement), translated(-200) };
    const MeshPreview preview = ProgressiveMesh::computeDetached(detached, instances, nullptr);
    QVERIFY(!preview.shape.IsNull());
    QVERIFY(preview.shape.Location().IsIdentity());
    QCOMPARE(preview.instances.size(), instances.size());
    QCOMPARE(preview.triangleCount, std::size_t(12));
    QCOMPARE(triangleCount(source), std::size_t(0));

    // Check actual emitted mesh vertices, including noncommuting intrinsic and
    // occurrence transforms. A box's extrema occur at its eight corner points.
    for (std::size_t i = 0; i < instances.size(); ++i) {
        Bnd_Box expected;
        const gp_Trsf world = instances[i].Transformation() * intrinsic;
        for (double x : { 0., 10. })
            for (double y : { 0., 20. })
                for (double z : { 0., 30. })
                    expected.Add(gp_Pnt(x, y, z).Transformed(world));
        Bnd_Box actual;
        for (TopExp_Explorer it(preview.shape, TopAbs_FACE); it.More(); it.Next()) {
            const TopoDS_Face face = TopoDS::Face(it.Current());
            QVERIFY(BRep_Tool::Surface(face).IsNull());
            TopLoc_Location location;
            const auto mesh = BRep_Tool::Triangulation(face, location);
            QVERIFY(mesh && mesh->HasNormals());
            const gp_Trsf meshWorld = preview.instances[i].location.Transformation()
                    * location.Transformation();
            for (int node = 1; node <= mesh->NbNodes(); ++node)
                actual.Add(mesh->Node(node).Transformed(meshWorld));
        }
        double a[6], e[6];
        actual.Get(a[0], a[1], a[2], a[3], a[4], a[5]);
        expected.Get(e[0], e[1], e[2], e[3], e[4], e[5]);
        for (int coord = 0; coord < 6; ++coord)
            QVERIFY(std::abs(a[coord] - e[coord]) < 1e-8);
    }
    BRepTools::Clean(detached);
    QCOMPARE(triangleCount(preview.shape), std::size_t(12));
    QVERIFY(ProgressiveMesh::computeDetached(detached, instances, nullptr,
        [] { return true; }).shape.IsNull());
}

void TestApp::ProgressiveMesh_rootTolerance_test_data()
{
    addMeshPreparationData();
}

void TestApp::ProgressiveMesh_rootTolerance_test()
{
    QFETCH(bool, wholeRoot);
    ProgressiveFixture fixture;
    const TopoDS_Shape small = BRepPrimAPI_MakeSphere(4);
    TopoDS_Shape large = BRepPrimAPI_MakeSphere(50);
    large.Location(translated(1000));
    const TopoDS_Compound compound = compoundOf(small, large);
    const TopoDS_Shape reference = BRepBuilderAPI_Copy(compound).Shape();
    const BRepMeshingOptions options;
    const auto rootParameters = BRepMeshingUtils::parameters(compound, options);
    const auto smallParameters = BRepMeshingUtils::parameters(small, options);
    QVERIFY(rootParameters.Deflection > 10 * smallParameters.Deflection);
    BRepMeshingUtils::compute(reference, options);
    const auto label = fixture.addShape(compound);

    std::vector<MeshPreview> previews;
    QVERIFY(prepareSnapshots(label, options, [&](MeshPreview&& preview) {
        previews.push_back(std::move(preview));
        return true;
    }, wholeRoot) == ProgressiveMesh::Result::Completed);
    QCOMPARE(previews.size(), std::size_t(2));
    QCOMPARE(triangleCount(compound), triangleCount(reference));
    QCOMPARE(previews[0].triangleCount + previews[1].triangleCount, triangleCount(reference));
    QVERIFY(previews[1].instances[0].location.Transformation().TranslationPart().IsEqual(gp_XYZ(1000, 0, 0), 1e-9));
}

void TestApp::ProgressiveMesh_cancel_test()
{
    ProgressiveFixture fixture;
    const TopoDS_Shape first = BRepPrimAPI_MakeBox(10, 20, 30);
    const TopoDS_Shape second = BRepPrimAPI_MakeSphere(20);
    const TDF_Label label = fixture.addShape(compoundOf(first, second));
    int published = 0;
    QVERIFY(ProgressiveMesh::compute(label, {}, nullptr, [&](MeshPreview&&) {
        ++published;
        return true;
    }, [] { return true; }) == ProgressiveMesh::Result::Aborted);
    QCOMPARE(published, 0);
    QCOMPARE(triangleCount(first), std::size_t(0));

    QVERIFY(ProgressiveMesh::compute(label, {}, nullptr, [&](MeshPreview&&) {
        ++published;
        return false;
    }) == ProgressiveMesh::Result::Aborted);
    QCOMPARE(published, 1);
    QVERIFY(triangleCount(first) > 0);
    QCOMPARE(triangleCount(second), std::size_t(0));
}

void TestApp::ProgressiveMesh_faceStyles_test_data()
{
    addMeshPreparationData();
}

void TestApp::ProgressiveMesh_faceStyles_test()
{
    QFETCH(bool, wholeRoot);
    ProgressiveFixture fixture;
    const TopoDS_Shape source = BRepPrimAPI_MakeBox(10, 20, 30);
    const TDF_Label label = fixture.addShape(source);
    const TopoDS_Face sourceFace = TopoDS::Face(TopExp_Explorer(source, TopAbs_FACE).Current());
    const TDF_Label faceLabel = fixture.doc->xcaf().shapeTool()->AddSubShape(label, sourceFace);
    const auto colorTool = fixture.doc->xcaf().colorTool();
    colorTool->SetColor(label, Quantity_NOC_BLUE, XCAFDoc_ColorSurf);
    colorTool->SetColor(faceLabel, Quantity_NOC_RED, XCAFDoc_ColorSurf);
    MeshPreview preview;
    QVERIFY(prepareSnapshots(label, {}, [&](MeshPreview&& value) {
        preview = std::move(value);
        return true;
    }, wholeRoot) == ProgressiveMesh::Result::Completed);
    QVERIFY(preview.color.has_value());
    QVERIFY(preview.color->GetRGB().IsEqual(Quantity_Color(Quantity_NOC_BLUE)));
    QCOMPARE(preview.faceStyles.size(), std::size_t(1));
    QVERIFY(preview.faceStyles[0].color.GetRGB().IsEqual(Quantity_Color(Quantity_NOC_RED)));
    QVERIFY(!preview.faceStyles[0].face.IsPartner(sourceFace));
    QCOMPARE(preview.faceStyles[0].face.Orientation(), sourceFace.Orientation());
}

void TestApp::ProgressiveMesh_infiniteBounds_test()
{
    const TopoDS_Shape box = BRepPrimAPI_MakeBox(10, 20, 30);
    TopoDS_Face infinite;
    BRep_Builder().MakeFace(infinite, new Geom_CylindricalSurface(gp_Ax3(gp::XOY()), 3), Precision::Confusion());
    const Bnd_Box bounds = ProgressiveMesh::finiteBounds(compoundOf(box, infinite));
    QVERIFY(!bounds.IsVoid());
    QVERIFY(!bounds.IsOpen());
    double xMin, yMin, zMin, xMax, yMax, zMax;
    bounds.Get(xMin, yMin, zMin, xMax, yMax, zMax);
    QVERIFY(std::abs(xMin) < 1e-5 && std::abs(yMin) < 1e-5 && std::abs(zMin) < 1e-5);
    QVERIFY(std::abs(xMax - 10) < 1e-5 && std::abs(yMax - 20) < 1e-5 && std::abs(zMax - 30) < 1e-5);

    const TopoDS_Shape detached = BRepBuilderAPI_Copy(compoundOf(box, infinite), true, false).Shape();
    const std::vector<TopLoc_Location> occurrences{ translated(100, 200, 300) };
    const MeshPreview early = ProgressiveMesh::computeDetached(detached, occurrences, nullptr);
    QCOMPARE(early.triangleCount, std::size_t(12));
    QCOMPARE(triangleCount(box), std::size_t(0));
    QVERIFY(!early.rootBounds.IsVoid() && !early.rootBounds.IsOpen());

    ProgressiveFixture fixture;
    const auto root = fixture.addShape(compoundOf(box, infinite));
    std::vector<MeshPreview> previews;
    QVERIFY(ProgressiveMesh::compute(root, {}, nullptr, [&](MeshPreview&& preview) {
        previews.push_back(std::move(preview));
        return true;
    }) == ProgressiveMesh::Result::Completed);
    QCOMPARE(previews.size(), std::size_t(1));
    QCOMPARE(previews.front().triangleCount, std::size_t(12));
    QVERIFY(!BRep_Tool::Surface(infinite).IsNull());

    // The cache-only pass must not try to mesh the unbounded source surface.
    const std::string sourceBefore = BRepUtils::shapeToString(XCaf::shape(root));
    previews.clear();
    QVERIFY(ProgressiveMesh::snapshotMeshed(root, nullptr, [&](MeshPreview&& preview) {
        previews.push_back(std::move(preview));
        return true;
    }) == ProgressiveMesh::Result::Completed);
    QCOMPARE(previews.size(), std::size_t(1));
    QCOMPARE(previews.front().triangleCount, std::size_t(12));
    QCOMPARE(BRepUtils::shapeToString(XCaf::shape(root)), sourceBefore);
}

void TestApp::ProgressiveMesh_snapshotMeshed_noMutation_test()
{
    ProgressiveFixture fixture;
    const TopoDS_Shape source = BRepPrimAPI_MakeSphere(20);
    const TDF_Label label = fixture.addShape(source);
    int published = 0;
    QVERIFY(ProgressiveMesh::snapshotMeshed(label, nullptr, [&](MeshPreview&&) {
        ++published;
        return true;
    }) == ProgressiveMesh::Result::Completed);
    QCOMPARE(published, 0);
    QCOMPARE(triangleCount(source), std::size_t(0)); // No implicit mesh generation.

    BRepMeshingOptions precise;
    precise.quality = BRepMeshingOptions::Quality::VeryPrecise;
    BRepMeshingUtils::compute(source, precise);
    const auto sourceFace = TopoDS::Face(TopExp_Explorer(source, TopAbs_FACE).Current());
    TopLoc_Location location;
    const auto sourceMesh = BRep_Tool::Triangulation(sourceFace, location);
    QVERIFY(sourceMesh);
    const std::string sourceBefore = BRepUtils::shapeToString(source);
    const double deflectionBefore = sourceMesh->Deflection();
    const bool hadNormals = sourceMesh->HasNormals();

    MeshPreview preview;
    QVERIFY(ProgressiveMesh::snapshotMeshed(label, nullptr, [&](MeshPreview&& value) {
        ++published;
        preview = std::move(value);
        return true;
    }) == ProgressiveMesh::Result::Completed);
    QCOMPARE(published, 1);
    QCOMPARE(preview.triangleCount, triangleCount(source));
    QCOMPARE(BRep_Tool::Triangulation(sourceFace, location).get(), sourceMesh.get());
    QCOMPARE(sourceMesh->Deflection(), deflectionBefore);
    QCOMPARE(sourceMesh->HasNormals(), hadNormals);
    QCOMPARE(BRepUtils::shapeToString(source), sourceBefore);
    const auto snapshotFace = TopoDS::Face(TopExp_Explorer(preview.shape, TopAbs_FACE).Current());
    const auto snapshotMesh = BRep_Tool::Triangulation(snapshotFace, location);
    QVERIFY(snapshotMesh && snapshotMesh.get() != sourceMesh.get());
    QVERIFY(snapshotMesh->HasNormals());
    QVERIFY(BRep_Tool::Surface(snapshotFace).IsNull());
}

void TestApp::ProgressiveMesh_snapshotMeshed_cancel_test()
{
    ProgressiveFixture fixture;
    const auto root = fixture.addShape(compoundOf(
        BRepPrimAPI_MakeBox(10, 20, 30), BRepPrimAPI_MakeSphere(20)));
    BRepMeshingUtils::compute(root, {});
    const std::string sourceBefore = BRepUtils::shapeToString(XCaf::shape(root));
    int published = 0;
    QVERIFY(ProgressiveMesh::snapshotMeshed(root, nullptr, [&](MeshPreview&&) {
        ++published;
        return true;
    }, [] { return true; }) == ProgressiveMesh::Result::Aborted);
    QCOMPARE(published, 0);
    QVERIFY(ProgressiveMesh::snapshotMeshed(root, nullptr, [&](MeshPreview&&) {
        ++published;
        return false;
    }) == ProgressiveMesh::Result::Aborted);
    QCOMPARE(published, 1);
    QCOMPARE(BRepUtils::shapeToString(XCaf::shape(root)), sourceBefore);
}

void TestApp::ProgressiveMesh_computeFinal_unboundedAndWire_test()
{
    ProgressiveFixture fixture;
    const TopoDS_Shape sphere = BRepPrimAPI_MakeSphere(20);
    const TopoDS_Edge edge = BRepBuilderAPI_MakeEdge(gp_Circ(gp::XOY(), 5));
    TopoDS_Face infinite;
    BRep_Builder builder;
    builder.MakeFace(infinite, new Geom_CylindricalSurface(gp_Ax3(gp::XOY()), 3), Precision::Confusion());
    TopoDS_Shell shell;
    builder.MakeShell(shell);
    builder.Add(shell, infinite);
    const auto rootShape = compoundOf(compoundOf(sphere, shell), edge);
    const auto root = fixture.addShape(rootShape);
    const auto sourceSurface = BRep_Tool::Surface(infinite);
    const auto sourceShape = rootShape.TShape();
    const auto sourceShell = shell.TShape();

    // Reference retains the same complete-root tolerance but excludes only the
    // unsafe face. Compare both bounded-face and independent-edge mesh results.
    BRepBuilderAPI_Copy copy(compoundOf(sphere, edge), true, false);
    const TopoDS_Shape reference = copy.Shape();
    const TopoDS_Edge referenceEdge = TopoDS::Edge(copy.ModifiedShape(edge));
    const BRepMeshingOptions options;
    const auto parameters = BRepMeshingUtils::parameters(rootShape, options);
    BRepMeshingUtils::compute(reference, parameters);
    QVERIFY(ProgressiveMesh::computeFinal(root, options, nullptr) == ProgressiveMesh::Result::Completed);
    QCOMPARE(triangleCount(rootShape), triangleCount(reference));
    QVERIFY(triangleCount(sphere) > 0);
    QCOMPARE(rootShape.TShape().get(), sourceShape.get());
    QCOMPARE(shell.TShape().get(), sourceShell.get());
    QCOMPARE(BRep_Tool::Surface(infinite).get(), sourceSurface.get());
    TopLoc_Location location;
    QVERIFY(BRep_Tool::Triangulation(infinite, location).IsNull());
    const auto polygon = BRep_Tool::Polygon3D(edge, location);
    const auto referencePolygon = BRep_Tool::Polygon3D(referenceEdge, location);
    QCOMPARE(polygon.IsNull(), referencePolygon.IsNull());
    if (polygon)
        QCOMPARE(polygon->NbNodes(), referencePolygon->NbNodes());

    std::size_t count = 0;
    QVERIFY(ProgressiveMesh::snapshotMeshed(root, nullptr, [&](MeshPreview&& preview) {
        count += preview.triangleCount;
        return true;
    }) == ProgressiveMesh::Result::Completed);
    QCOMPARE(count, triangleCount(reference));
    const auto unchanged = BRepUtils::shapeToString(rootShape);
    QVERIFY(ProgressiveMesh::computeFinal(root, options, nullptr, [] { return true; })
            == ProgressiveMesh::Result::Aborted);
    QCOMPARE(BRepUtils::shapeToString(rootShape), unchanged);
}

void TestApp::PreviewCache_roundTrip_test()
{
    ProgressiveFixture fixture;
    const auto part = fixture.addShape(BRepPrimAPI_MakeBox(10, 20, 30));
    const auto shapeTool = fixture.doc->xcaf().shapeTool();
    const auto face = TopoDS::Face(TopExp_Explorer(XCaf::shape(part), TopAbs_FACE).Current());
    const auto faceLabel = shapeTool->AddSubShape(part, face);
    fixture.doc->xcaf().colorTool()->SetColor(part, Quantity_NOC_BLUE, XCAFDoc_ColorSurf);
    fixture.doc->xcaf().colorTool()->SetColor(faceLabel, Quantity_NOC_RED, XCAFDoc_ColorSurf);
    const auto root = fixture.addAssembly();
    shapeTool->AddComponent(root, part, translated(100, 200, 300));
    gp_Trsf rotation;
    rotation.SetRotation(gp_Ax1(gp_Pnt(), gp::DZ()), 0.5);
    shapeTool->AddComponent(root, part, translated(-80, 90, 40) * TopLoc_Location(rotation));
    shapeTool->UpdateAssemblies();

    std::vector<PreviewCache::PreviewPtr> original;
    QVERIFY(ProgressiveMesh::compute(root, {}, nullptr, [&](MeshPreview&& preview) {
        original.push_back(std::make_shared<const MeshPreview>(std::move(preview)));
        return true;
    }) == ProgressiveMesh::Result::Completed);
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const PreviewCache cache(directory.path());
    const QString key(64, QLatin1Char('a'));
    QVERIFY(cache.save(key, original));
    std::vector<PreviewCache::PreviewPtr> loaded;
    QVERIFY(cache.load(key, [&](PreviewCache::PreviewPtr preview) {
        loaded.push_back(std::move(preview));
        return true;
    }));
    QCOMPARE(loaded.size(), original.size());
    QCOMPARE(loaded.front()->triangleCount, original.front()->triangleCount);
    QCOMPARE(loaded.front()->instances.size(), std::size_t(2));
    QVERIFY(loaded.front()->color.has_value());
    QVERIFY(*loaded.front()->color == *original.front()->color);
    QCOMPARE(loaded.front()->faceStyles.size(), original.front()->faceStyles.size());
    QVERIFY(loaded.front()->faceStyles.front().color == original.front()->faceStyles.front().color);
    for (std::size_t i = 0; i < original.front()->instances.size(); ++i) {
        const gp_Pnt point(7, 8, 9);
        const auto before = point.Transformed(original.front()->instances[i].location.Transformation());
        const auto after = point.Transformed(loaded.front()->instances[i].location.Transformation());
        QVERIFY(before.Distance(after) < 1e-9);
    }

    TopExp_Explorer before(original.front()->shape, TopAbs_FACE);
    TopExp_Explorer after(loaded.front()->shape, TopAbs_FACE);
    for (; before.More() && after.More(); before.Next(), after.Next()) {
        const auto firstFace = TopoDS::Face(before.Current());
        const auto secondFace = TopoDS::Face(after.Current());
        QVERIFY(!firstFace.IsPartner(secondFace));
        QCOMPARE(firstFace.Orientation(), secondFace.Orientation());
        QVERIFY(BRep_Tool::Surface(secondFace).IsNull());
        TopLoc_Location firstLocation, secondLocation;
        const auto firstMesh = BRep_Tool::Triangulation(firstFace, firstLocation);
        const auto secondMesh = BRep_Tool::Triangulation(secondFace, secondLocation);
        QVERIFY(firstMesh.get() != secondMesh.get());
        QCOMPARE(firstMesh->NbNodes(), secondMesh->NbNodes());
        QCOMPARE(firstMesh->NbTriangles(), secondMesh->NbTriangles());
        QVERIFY(secondMesh->HasNormals());
        for (int i = 1; i <= firstMesh->NbNodes(); ++i)
            QVERIFY(firstMesh->Node(i).Distance(secondMesh->Node(i)) < 1e-12);
    }
    QCOMPARE(before.More(), after.More());
}

void TestApp::PreviewCache_invalidPayload_test()
{
    ProgressiveFixture fixture;
    const auto root = fixture.addShape(compoundOf(BRepPrimAPI_MakeBox(10, 20, 30), BRepPrimAPI_MakeBox(40, 50, 60)));
    std::vector<PreviewCache::PreviewPtr> previews;
    QVERIFY(ProgressiveMesh::compute(root, {}, nullptr, [&](MeshPreview&& preview) {
        previews.push_back(std::make_shared<const MeshPreview>(std::move(preview)));
        return true;
    }) == ProgressiveMesh::Result::Completed);
    QCOMPARE(previews.size(), std::size_t(2));
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const PreviewCache cache(directory.path());
    const QString key(64, QLatin1Char('b'));
    QVERIFY(cache.save(key, previews));
    const QString path = QDir(directory.path()).filePath(key + QStringLiteral(".mpreview"));
    QFile file(path);
    QVERIFY(file.open(QIODevice::ReadOnly));
    const QByteArray valid = file.readAll();
    file.close();

    auto loadPublishesNothing = [&] {
        int publications = 0;
        const bool ok = cache.load(key, [&](PreviewCache::PreviewPtr) {
            ++publications;
            return true;
        });
        QVERIFY(!ok);
        QCOMPARE(publications, 0);
    };

    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    QCOMPARE(file.write(valid.left(valid.size() - 7)), qint64(valid.size() - 7));
    file.close();
    loadPublishesNothing();

    // Preserve the checksum while making the final product's last triangle
    // invalid. A one-pass publish-as-you-decode loader would leak product #1.
    QByteArray invalid = valid;
    constexpr int footerBytes = 5; // Version 2 product count and preview kind.
    const int lastTriangle = invalid.size() - footerBytes - 12;
    invalid.replace(lastTriangle, 4, QByteArray(4, char(0)));
    constexpr int headerBytes = 52;
    invalid.replace(20, 32, QCryptographicHash::hash(invalid.mid(headerBytes), QCryptographicHash::Sha256));
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    QCOMPARE(file.write(invalid), qint64(invalid.size()));
    file.close();
    loadPublishesNothing();

    invalid = valid;
    invalid[invalid.size() - 1] = char(invalid.back() ^ 0x40);
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    QCOMPARE(file.write(invalid), qint64(invalid.size()));
    file.close();
    loadPublishesNothing();
    QVERIFY(!cache.save(QStringLiteral("../unsafe"), previews));
}

void TestApp::PreviewCache_cancel_test()
{
    ProgressiveFixture fixture;
    const auto root = fixture.addShape(BRepPrimAPI_MakeBox(10, 20, 30));
    std::vector<PreviewCache::PreviewPtr> previews;
    QVERIFY(ProgressiveMesh::compute(root, {}, nullptr, [&](MeshPreview&& preview) {
        previews.push_back(std::make_shared<const MeshPreview>(std::move(preview)));
        return true;
    }) == ProgressiveMesh::Result::Completed);
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const PreviewCache cache(directory.path());
    const QString key(64, QLatin1Char('c'));
    std::atomic<int> checks{0};
    QVERIFY(!cache.save(key, previews, [&] { return ++checks > 4; }));
    QVERIFY(QDir(directory.path()).entryList({ QStringLiteral("*.mpreview") }, QDir::Files).isEmpty());

    QVERIFY(cache.save(key, previews));
    checks = 0;
    QVERIFY(!cache.save(key, previews, [&] { return ++checks > 4; }));
    int publications = 0;
    QVERIFY(cache.load(key, [&](PreviewCache::PreviewPtr) {
        ++publications;
        return true;
    }));
    QCOMPARE(publications, 1);
    publications = 0;
    QVERIFY(!cache.load(key, [&](PreviewCache::PreviewPtr) {
        ++publications;
        return true;
    }, [] { return true; }));
    QCOMPARE(publications, 0);
}

} // namespace Mayo
