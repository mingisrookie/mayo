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
#include <BRepBuilderAPI_MakeVertex.hxx>
#include <BRepBuilderAPI_MakeWire.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <BRepPrimAPI_MakeCylinder.hxx>
#include <BRepPrimAPI_MakeSphere.hxx>
#include <BRepMesh_ModelBuilder.hxx>
#include <BRepTools.hxx>
#include <BRep_Builder.hxx>
#include <BRep_Tool.hxx>
#include <Geom_CylindricalSurface.hxx>
#include <IMeshData_Model.hxx>
#include <Poly_Polygon3D.hxx>
#include <Poly_PolygonOnTriangulation.hxx>
#include <Precision.hxx>
#include <Standard_NumericError.hxx>
#include <TopExp_Explorer.hxx>
#include <TopTools_MapOfShape.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Compound.hxx>
#include <TopoDS_Shell.hxx>
#include <gp_Circ.hxx>

#include <QtCore/QCryptographicHash>
#include <QtCore/QDataStream>
#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFile>
#include <QtCore/QTemporaryDir>

#include <atomic>
#include <algorithm>
#include <cmath>
#include <stdexcept>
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

QString compareFaceMeshes(const TopoDS_Shape& actual, const TopoDS_Shape& reference)
{
    TopExp_Explorer actualIt(actual, TopAbs_FACE);
    TopExp_Explorer referenceIt(reference, TopAbs_FACE);
    int faceIndex = 0;
    for (; actualIt.More() && referenceIt.More(); actualIt.Next(), referenceIt.Next()) {
        ++faceIndex;
        const TopoDS_Face actualFace = TopoDS::Face(actualIt.Current());
        const TopoDS_Face referenceFace = TopoDS::Face(referenceIt.Current());
        TopLoc_Location actualLocation, referenceLocation;
        const auto actualMesh = BRep_Tool::Triangulation(actualFace, actualLocation);
        const auto referenceMesh = BRep_Tool::Triangulation(referenceFace, referenceLocation);
        if (actualMesh.IsNull() != referenceMesh.IsNull())
            return QStringLiteral("Face %1: triangulation availability differs").arg(faceIndex);
        if (!actualMesh)
            continue;
        if (actualMesh->NbNodes() != referenceMesh->NbNodes()
                || actualMesh->NbTriangles() != referenceMesh->NbTriangles())
            return QStringLiteral("Face %1: node/triangle counts differ").arg(faceIndex);
        if (std::abs(actualMesh->Deflection() - referenceMesh->Deflection())
                > 1e-7 * std::max(1., std::abs(referenceMesh->Deflection())))
            return QStringLiteral("Face %1: measured deflection differs").arg(faceIndex);

        Bnd_Box actualBounds, referenceBounds;
        for (int node = 1; node <= actualMesh->NbNodes(); ++node)
            actualBounds.Add(actualMesh->Node(node).Transformed(actualLocation.Transformation()));
        for (int node = 1; node <= referenceMesh->NbNodes(); ++node)
            referenceBounds.Add(referenceMesh->Node(node).Transformed(referenceLocation.Transformation()));
        double a[6], r[6];
        actualBounds.Get(a[0], a[1], a[2], a[3], a[4], a[5]);
        referenceBounds.Get(r[0], r[1], r[2], r[3], r[4], r[5]);
        for (int coord = 0; coord < 6; ++coord) {
            if (std::abs(a[coord] - r[coord]) > 1e-7)
                return QStringLiteral("Face %1: placed mesh bounds differ").arg(faceIndex);
        }

        TopExp_Explorer actualEdgeIt(actualFace, TopAbs_EDGE);
        TopExp_Explorer referenceEdgeIt(referenceFace, TopAbs_EDGE);
        for (; actualEdgeIt.More() && referenceEdgeIt.More(); actualEdgeIt.Next(), referenceEdgeIt.Next()) {
            const auto actualPolygon = BRep_Tool::PolygonOnTriangulation(
                TopoDS::Edge(actualEdgeIt.Current()), actualMesh, actualLocation);
            const auto referencePolygon = BRep_Tool::PolygonOnTriangulation(
                TopoDS::Edge(referenceEdgeIt.Current()), referenceMesh, referenceLocation);
            if (actualPolygon.IsNull() != referencePolygon.IsNull())
                return QStringLiteral("Face %1: edge polygon availability differs").arg(faceIndex);
            if (!actualPolygon)
                continue;
            if (actualPolygon->NbNodes() != referencePolygon->NbNodes())
                return QStringLiteral("Face %1: shared boundary node counts differ").arg(faceIndex);
            bool matchesForward = true;
            bool matchesReversed = true;
            for (int node = 1; node <= actualPolygon->NbNodes(); ++node) {
                if (actualPolygon->Node(node) < 1 || actualPolygon->Node(node) > actualMesh->NbNodes())
                    return QStringLiteral("Face %1: boundary references an invalid mesh node").arg(faceIndex);
                const int referenceForward = referencePolygon->Node(node);
                const int referenceReversed = referencePolygon->Node(referencePolygon->NbNodes() + 1 - node);
                if (referenceForward < 1 || referenceForward > referenceMesh->NbNodes()
                        || referenceReversed < 1 || referenceReversed > referenceMesh->NbNodes())
                    return QStringLiteral("Face %1: reference boundary has an invalid mesh node").arg(faceIndex);
                const gp_Pnt point = actualMesh->Node(actualPolygon->Node(node))
                        .Transformed(actualLocation.Transformation());
                matchesForward = matchesForward && point.Distance(referenceMesh->Node(referenceForward)
                    .Transformed(referenceLocation.Transformation())) < 1e-7;
                matchesReversed = matchesReversed && point.Distance(referenceMesh->Node(referenceReversed)
                    .Transformed(referenceLocation.Transformation())) < 1e-7;
            }
            if (!matchesForward && !matchesReversed)
                return QStringLiteral("Face %1: placed boundary geometry differs").arg(faceIndex);
        }
        if (actualEdgeIt.More() || referenceEdgeIt.More())
            return QStringLiteral("Face %1: source edge topology differs").arg(faceIndex);
    }
    return actualIt.More() || referenceIt.More() ? QStringLiteral("Source face topology differs") : QString();
}

std::vector<TopoDS_Face> uniqueFaces(const TopoDS_Shape& shape)
{
    std::vector<TopoDS_Face> faces;
    TopTools_MapOfShape identities;
    for (TopExp_Explorer it(shape, TopAbs_FACE); it.More(); it.Next()) {
        const TopoDS_Face face = TopoDS::Face(it.Current());
        if (identities.Add(face.Located(TopLoc_Location())))
            faces.push_back(face);
    }
    return faces;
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

void TestApp::ProgressiveMesh_finalTopologyBatches_test_data()
{
    QTest::addColumn<bool>("userAbsolute");
    QTest::newRow("root-quality-absolute") << false;
    QTest::newRow("user-defined-absolute") << true;
}

void TestApp::ProgressiveMesh_finalTopologyBatches_test()
{
    QFETCH(bool, userAbsolute);
    ProgressiveFixture fixture;
    TopoDS_Shape firstBox = BRepPrimAPI_MakeBox(10, 20, 30);
    firstBox.Location(translated(5, 6, 7));
    TopoDS_Shape sphere = BRepPrimAPI_MakeSphere(4);
    sphere.Location(translated(1000));
    TopoDS_Shape lastBox = BRepPrimAPI_MakeBox(15, 25, 35);
    lastBox.Location(translated(2000, 30, 40));
    gp_Trsf rotation;
    rotation.SetRotation(gp_Ax1(gp::Origin(), gp::DZ()), 0.7);
    const auto rootShape = compoundOf(
        compoundOf(firstBox.Moved(translated(100)), firstBox.Moved(TopLoc_Location(rotation))),
        compoundOf(sphere, lastBox));
    const auto originalRoot = rootShape.TShape();
    const auto originalFaces = uniqueFaces(rootShape);
    const auto root = fixture.addShape(rootShape);
    BRepBuilderAPI_Copy copy(rootShape, true, false);
    const TopoDS_Shape reference = copy.Shape();
    BRepMeshingOptions options;
    if (userAbsolute) {
        options.quality = BRepMeshingOptions::Quality::UserDefined;
        options.customChordalDeflection = 0.3 * Quantity_Millimeter;
        options.customAngularDeflection = 17 * Quantity_Degree;
    }
    const auto parameters = BRepMeshingUtils::parameters(rootShape, options);
    QVERIFY(!parameters.Relative);
    if (!userAbsolute)
        QVERIFY(parameters.Deflection > 10 * BRepMeshingUtils::parameters(sphere, options).Deflection);
    BRepMeshingUtils::compute(reference, parameters);

    // The independent OCCT model builder is the oracle for actual discovery
    // counts; do not duplicate the new planner's identity assumptions here.
    auto model = BRepMesh_ModelBuilder().Perform(rootShape, parameters);
    QVERIFY(model);
    const int expectedFaces = model->FacesNb();
    const int expectedEdges = model->EdgesNb();
    model.Nullify();
    std::vector<ProgressiveMesh::FinalMeshEvent> events;
    ProgressiveMesh::FinalMeshSettings execution;
    execution.faceBudget = 6;
    execution.edgeBudget = 1000;
    execution.observer = [&](const ProgressiveMesh::FinalMeshEvent& event) { events.push_back(event); };
    QVERIFY(ProgressiveMesh::computeFinal(root, options, nullptr, {}, &execution)
        == ProgressiveMesh::Result::Completed);
    QVERIFY(!events.empty());
    const auto& plan = events.front();
    QVERIFY(plan.phase == ProgressiveMesh::FinalMeshPhase::PlanReady);
    QVERIFY(plan.strategy == ProgressiveMesh::FinalMeshStrategy::TopologyBatches);
    QVERIFY(plan.topologyCountsAvailable);
    QCOMPARE(plan.uniqueFaces, std::size_t(expectedFaces));
    QCOMPARE(plan.uniqueEdges, std::size_t(expectedEdges));
    QCOMPARE(plan.uniqueFaces, std::size_t(13)); // Two boxes, one sphere, no repeated occurrence work.
    QCOMPARE(plan.components, std::size_t(3));
    QCOMPARE(plan.maxComponentFaces, std::size_t(6));
    QCOMPARE(plan.batchCount, std::size_t(3));
    QCOMPARE(events.size(), std::size_t(7));
    for (std::size_t i = 1; i < events.size(); i += 2) {
        QVERIFY(events[i].phase == ProgressiveMesh::FinalMeshPhase::BatchStarted);
        QCOMPARE(events[i].elapsedMs, 0.);
        QVERIFY(events[i + 1].phase == ProgressiveMesh::FinalMeshPhase::BatchFinished);
        QVERIFY(events[i + 1].elapsedMs >= 0);
        QVERIFY(!events[i + 1].failed && !events[i + 1].aborted);
        QCOMPARE(events[i + 1].batchIndex, (i + 1) / 2);
    }
    QCOMPARE(rootShape.TShape().get(), originalRoot.get());
    const auto afterFaces = uniqueFaces(rootShape);
    QCOMPARE(afterFaces.size(), originalFaces.size());
    for (std::size_t i = 0; i < afterFaces.size(); ++i)
        QVERIFY(afterFaces[i].IsEqual(originalFaces[i]));
    const QString difference = compareFaceMeshes(rootShape, reference);
    QVERIFY2(difference.isEmpty(), qPrintable(difference));
}

void TestApp::ProgressiveMesh_finalSharedTopology_test()
{
    ProgressiveFixture fixture;
    const TopoDS_Shape box = BRepPrimAPI_MakeBox(10, 20, 30);
    const auto boxFaces = uniqueFaces(box);
    const TopoDS_Face first = boxFaces.front();
    TopoDS_Face neighbor;
    for (std::size_t i = 1; i < boxFaces.size() && neighbor.IsNull(); ++i) {
        for (TopExp_Explorer a(first, TopAbs_EDGE); a.More(); a.Next()) {
            for (TopExp_Explorer b(boxFaces[i], TopAbs_EDGE); b.More(); b.Next()) {
                if (a.Current().IsPartner(b.Current()))
                    neighbor = boxFaces[i];
            }
        }
    }
    QVERIFY(!neighbor.IsNull());
    // Shared underlying edges at different face placements must be joined,
    // while both placed edge representations are counted by OCCT's visitor.
    neighbor.Location(translated(50, 60, 70));
    TopoDS_Shape cylinder = BRepPrimAPI_MakeCylinder(4, 12);
    cylinder.Location(translated(500));
    const auto rootShape = compoundOf(
        compoundOf(first, first.Moved(translated(300))),
        compoundOf(neighbor, cylinder));
    const auto root = fixture.addShape(rootShape);
    BRepBuilderAPI_Copy copy(rootShape, true, false);
    const auto reference = copy.Shape();
    const BRepMeshingOptions options;
    const auto parameters = BRepMeshingUtils::parameters(rootShape, options);
    BRepMeshingUtils::compute(reference, parameters);
    auto model = BRepMesh_ModelBuilder().Perform(rootShape, parameters);
    QVERIFY(model);
    const int expectedFaces = model->FacesNb();
    const int expectedEdges = model->EdgesNb();
    model.Nullify();

    ProgressiveMesh::FinalMeshEvent plan;
    std::vector<ProgressiveMesh::FinalMeshEvent> finished;
    ProgressiveMesh::FinalMeshSettings execution;
    execution.faceBudget = 1;
    execution.edgeBudget = 1;
    execution.observer = [&](const ProgressiveMesh::FinalMeshEvent& event) {
        if (event.phase == ProgressiveMesh::FinalMeshPhase::PlanReady)
            plan = event;
        if (event.phase == ProgressiveMesh::FinalMeshPhase::BatchFinished)
            finished.push_back(event);
    };
    QVERIFY(ProgressiveMesh::computeFinal(root, options, nullptr, {}, &execution)
        == ProgressiveMesh::Result::Completed);
    QCOMPARE(plan.uniqueFaces, std::size_t(expectedFaces));
    QCOMPARE(plan.uniqueEdges, std::size_t(expectedEdges));
    QCOMPARE(plan.uniqueFaces, std::size_t(5));
    QCOMPARE(plan.components, std::size_t(2));
    QCOMPARE(plan.maxComponentFaces, std::size_t(3));
    QCOMPARE(plan.batchCount, std::size_t(2));
    QCOMPARE(finished.size(), std::size_t(2));
    QCOMPARE(finished[0].batchFaces, std::size_t(2));
    QCOMPARE(finished[0].batchEdges, std::size_t(8)); // The shared edge has two placements.
    QCOMPARE(finished[1].batchFaces, std::size_t(3));
    const QString difference = compareFaceMeshes(rootShape, reference);
    QVERIFY2(difference.isEmpty(), qPrintable(difference));

    int seamCount = 0;
    for (TopExp_Explorer faceIt(cylinder, TopAbs_FACE); faceIt.More(); faceIt.Next()) {
        const TopoDS_Face face = TopoDS::Face(faceIt.Current());
        TopLoc_Location location;
        const auto mesh = BRep_Tool::Triangulation(face, location);
        QVERIFY(mesh);
        for (TopExp_Explorer edgeIt(face, TopAbs_EDGE); edgeIt.More(); edgeIt.Next()) {
            const TopoDS_Edge edge = TopoDS::Edge(edgeIt.Current());
            if (!BRep_Tool::IsClosed(edge, face))
                continue;
            ++seamCount;
            QVERIFY(BRep_Tool::IsClosed(edge, mesh, location));
            const auto forward = BRep_Tool::PolygonOnTriangulation(
                TopoDS::Edge(edge.Oriented(TopAbs_FORWARD)), mesh, location);
            const auto reversed = BRep_Tool::PolygonOnTriangulation(
                TopoDS::Edge(edge.Oriented(TopAbs_REVERSED)), mesh, location);
            QVERIFY(forward && reversed);
            QVERIFY(forward.get() != reversed.get());
            QCOMPARE(forward->NbNodes(), reversed->NbNodes());
        }
    }
    QVERIFY(seamCount > 0);
}

void TestApp::ProgressiveMesh_finalSharedVertexAndFreeEdges_test()
{
    ProgressiveFixture fixture;
    const TopoDS_Vertex common = BRepBuilderAPI_MakeVertex(gp_Pnt(0, 0, 0));
    const TopoDS_Vertex a = BRepBuilderAPI_MakeVertex(gp_Pnt(20, 0, 0));
    const TopoDS_Vertex b = BRepBuilderAPI_MakeVertex(gp_Pnt(0, 25, 0));
    const TopoDS_Edge first = BRepBuilderAPI_MakeEdge(a, common);
    const TopoDS_Edge second = BRepBuilderAPI_MakeEdge(common, b);
    const TopoDS_Wire wire = BRepBuilderAPI_MakeWire(first, second);
    const TopoDS_Edge circle = BRepBuilderAPI_MakeEdge(gp_Circ(gp_Ax2(gp_Pnt(100, 0, 0), gp::DZ()), 5));
    const auto source = compoundOf(wire, circle);
    const auto root = fixture.addShape(source);
    const auto wireIdentity = wire.TShape();
    const gp_Pnt pointBefore = BRep_Tool::Pnt(common);
    const double toleranceBefore = BRep_Tool::Tolerance(common);
    BRepBuilderAPI_Copy copy(source, true, false);
    const auto reference = copy.Shape();
    const BRepMeshingOptions options;
    BRepMeshingUtils::compute(reference, BRepMeshingUtils::parameters(source, options));
    ProgressiveMesh::FinalMeshEvent plan;
    ProgressiveMesh::FinalMeshSettings execution;
    execution.faceBudget = 1;
    execution.edgeBudget = 1;
    execution.observer = [&](const ProgressiveMesh::FinalMeshEvent& event) {
        if (event.phase == ProgressiveMesh::FinalMeshPhase::PlanReady)
            plan = event;
    };
    QVERIFY(ProgressiveMesh::computeFinal(root, options, nullptr, {}, &execution)
        == ProgressiveMesh::Result::Completed);
    QCOMPARE(plan.uniqueFaces, std::size_t(0));
    QCOMPARE(plan.uniqueEdges, std::size_t(3));
    QCOMPARE(plan.components, std::size_t(2));
    QCOMPARE(plan.maxComponentEdges, std::size_t(2)); // The shared-vertex wire is not split.
    QCOMPARE(plan.batchCount, std::size_t(2));
    QCOMPARE(wire.TShape().get(), wireIdentity.get());
    QCOMPARE(BRep_Tool::Tolerance(common), toleranceBefore);
    QVERIFY(BRep_Tool::Pnt(common).IsEqual(pointBefore, 0.));
    TopExp_Explorer actualIt(source, TopAbs_EDGE), referenceIt(reference, TopAbs_EDGE);
    for (; actualIt.More() && referenceIt.More(); actualIt.Next(), referenceIt.Next()) {
        TopLoc_Location actualLocation, referenceLocation;
        const auto actualPolygon = BRep_Tool::Polygon3D(TopoDS::Edge(actualIt.Current()), actualLocation);
        const auto referencePolygon = BRep_Tool::Polygon3D(TopoDS::Edge(referenceIt.Current()), referenceLocation);
        QVERIFY(actualPolygon && referencePolygon);
        QCOMPARE(actualPolygon->NbNodes(), referencePolygon->NbNodes());
        for (int node = 1; node <= actualPolygon->NbNodes(); ++node) {
            const gp_Pnt actualPoint = actualPolygon->Nodes()(node).Transformed(actualLocation.Transformation());
            const gp_Pnt referencePoint = referencePolygon->Nodes()(node).Transformed(referenceLocation.Transformation());
            QVERIFY(actualPoint.Distance(referencePoint) < 1e-8);
        }
    }
    QVERIFY(!actualIt.More() && !referenceIt.More());

    // Empty and vertex-only entities never enter the OCCT mesher (whose
    // deflection initialization is not meaningful for a zero-size vertex).
    const auto emptyRoot = fixture.addShape(BRepUtils::makeEmptyCompound());
    QVERIFY(ProgressiveMesh::computeFinal(emptyRoot, {}, nullptr, {}, &execution)
        == ProgressiveMesh::Result::Completed);
    QVERIFY(plan.topologyCountsAvailable);
    QCOMPARE(plan.uniqueFaces, std::size_t(0));
    QCOMPARE(plan.uniqueEdges, std::size_t(0));
    QCOMPARE(plan.batchCount, std::size_t(0));
    const auto vertexRoot = fixture.addShape(common);
    QVERIFY(ProgressiveMesh::computeFinal(vertexRoot, {}, nullptr, {}, &execution)
        == ProgressiveMesh::Result::Completed);
    QCOMPARE(plan.uniqueFaces, std::size_t(0));
    QCOMPARE(plan.uniqueEdges, std::size_t(0));
    QCOMPARE(plan.batchCount, std::size_t(0));
    QVERIFY(BRep_Tool::Pnt(common).IsEqual(pointBefore, 0.));
}

void TestApp::ProgressiveMesh_finalRelativeFallback_test()
{
    ProgressiveFixture fixture;
    const auto source = compoundOf(BRepPrimAPI_MakeSphere(4), BRepPrimAPI_MakeSphere(25).Shape().Moved(translated(1000)));
    const auto root = fixture.addShape(source);
    BRepBuilderAPI_Copy copy(source, true, false);
    const auto reference = copy.Shape();
    BRepMeshingOptions options;
    options.quality = BRepMeshingOptions::Quality::UserDefined;
    options.customChordalDeflection = 0.02 * Quantity_Millimeter;
    options.customAngularDeflection = 17 * Quantity_Degree;
    options.customRelative = true;
    BRepMeshingUtils::compute(reference, options);
    std::vector<ProgressiveMesh::FinalMeshEvent> events;
    ProgressiveMesh::FinalMeshSettings execution;
    execution.faceBudget = execution.edgeBudget = 1;
    execution.observer = [&](const ProgressiveMesh::FinalMeshEvent& event) { events.push_back(event); };
    QVERIFY(ProgressiveMesh::computeFinal(root, options, nullptr, {}, &execution)
        == ProgressiveMesh::Result::Completed);
    QCOMPARE(events.size(), std::size_t(3));
    for (const auto& event : events) {
        QVERIFY(event.strategy == ProgressiveMesh::FinalMeshStrategy::WholeRootRelative);
        QVERIFY(!event.topologyCountsAvailable);
        QCOMPARE(event.batchCount, std::size_t(1));
    }
    const QString difference = compareFaceMeshes(source, reference);
    QVERIFY2(difference.isEmpty(), qPrintable(difference));
}

void TestApp::ProgressiveMesh_finalExistingMeshes_test()
{
    ProgressiveFixture fixture;
    const auto source = compoundOf(BRepPrimAPI_MakeBox(10, 20, 30),
        BRepPrimAPI_MakeBox(15, 25, 35).Shape().Moved(translated(200)));
    const auto root = fixture.addShape(source);
    const BRepMeshingOptions options;
    BRepMeshingUtils::compute(source, options);
    const auto faces = uniqueFaces(source);
    std::vector<Handle(Poly_Triangulation)> originalMeshes;
    for (const auto& face : faces) {
        TopLoc_Location location;
        const auto mesh = BRep_Tool::Triangulation(face, location);
        QVERIFY(mesh);
        originalMeshes.push_back(mesh);
    }
    ProgressiveMesh::FinalMeshSettings execution;
    execution.faceBudget = 1; // Keep each connected box whole, in separate operations.
    QVERIFY(ProgressiveMesh::computeFinal(root, options, nullptr, {}, &execution)
        == ProgressiveMesh::Result::Completed);
    for (std::size_t i = 0; i < faces.size(); ++i) {
        TopLoc_Location location;
        QCOMPARE(BRep_Tool::Triangulation(faces[i], location).get(), originalMeshes[i].get());
    }
    QCOMPARE(triangleCount(source), std::size_t(24));
}

void TestApp::ProgressiveMesh_finalCancelAndDiagnostics_test()
{
    ProgressiveFixture fixture;
    const TopoDS_Shape first = BRepPrimAPI_MakeBox(10, 20, 30);
    const TopoDS_Shape second = BRepPrimAPI_MakeBox(15, 25, 35);
    const TopoDS_Shape third = BRepPrimAPI_MakeBox(20, 30, 40);
    const auto root = fixture.addShape(compoundOf(first, compoundOf(second, third)));
    std::vector<ProgressiveMesh::FinalMeshEvent> events;
    ProgressiveMesh::FinalMeshSettings execution;
    execution.faceBudget = 6;
    bool abort = true;
    execution.observer = [&](const ProgressiveMesh::FinalMeshEvent& event) { events.push_back(event); };
    QVERIFY(ProgressiveMesh::computeFinal(root, {}, nullptr, [&] { return abort; }, &execution)
        == ProgressiveMesh::Result::Aborted);
    QVERIFY(events.empty());
    QCOMPARE(triangleCount(first), std::size_t(0));

    abort = false;
    execution.observer = [&](const ProgressiveMesh::FinalMeshEvent& event) {
        events.push_back(event);
        if (event.phase == ProgressiveMesh::FinalMeshPhase::PlanReady)
            throw std::runtime_error("A diagnostic failure must not affect meshing");
        if (event.phase == ProgressiveMesh::FinalMeshPhase::BatchStarted && event.batchIndex == 2)
            abort = true;
    };
    QVERIFY(ProgressiveMesh::computeFinal(root, {}, nullptr, [&] { return abort; }, &execution)
        == ProgressiveMesh::Result::Aborted);
    QCOMPARE(events.size(), std::size_t(5));
    QVERIFY(events.back().phase == ProgressiveMesh::FinalMeshPhase::BatchFinished);
    QVERIFY(events.back().aborted && !events.back().failed);
    QCOMPARE(triangleCount(first), std::size_t(12));
    QCOMPARE(triangleCount(second), std::size_t(0));
    QCOMPARE(triangleCount(third), std::size_t(0));

    events.clear();
    BRepMeshingOptions invalid;
    invalid.quality = BRepMeshingOptions::Quality::UserDefined;
    invalid.customChordalDeflection = 0 * Quantity_Millimeter;
    execution.observer = [&](const ProgressiveMesh::FinalMeshEvent& event) { events.push_back(event); };
    bool caughtOriginal = false;
    try {
        ProgressiveMesh::computeFinal(root, invalid, nullptr, {}, &execution);
    }
    catch (const Standard_NumericError&) {
        caughtOriginal = true;
    }
    QVERIFY(caughtOriginal);
    QCOMPARE(events.size(), std::size_t(3));
    QVERIFY(events.back().phase == ProgressiveMesh::FinalMeshPhase::BatchFinished);
    QVERIFY(events.back().failed && !events.back().aborted);
    QVERIFY(events.back().elapsedMs >= 0);
    QCOMPARE(triangleCount(second), std::size_t(0));
}

void TestApp::ProgressiveMesh_finalMeshingStress_test_data()
{
    QTest::addColumn<bool>("topologyBatches");
    QTest::newRow("whole-root") << false;
    QTest::newRow("topology-batches") << true;
}

void TestApp::ProgressiveMesh_finalMeshingStress_test()
{
    QFETCH(bool, topologyBatches);
    // Normal CI uses 64 boxes. A private fresh-process run can select one row
    // and request up to 8192 distinct solids to measure temporary model peaks.
    bool validCount = false;
    const int requestedCount = qEnvironmentVariableIntValue("MAYO_MESH_STRESS_BOXES", &validCount);
    const int boxCount = validCount ? std::clamp(requestedCount, 1, 8192) : 64;
    ProgressiveFixture fixture;
    TopoDS_Compound source = BRepUtils::makeEmptyCompound();
    BRep_Builder builder;
    for (int i = 0; i < boxCount; ++i) {
        TopoDS_Shape box = BRepPrimAPI_MakeBox(10, 20, 30); // Independent TShape every time.
        box.Location(translated(40 * (i % 128), 40 * (i / 128)));
        builder.Add(source, box);
    }
    const auto root = fixture.addShape(source);
    const BRepMeshingOptions options;
    const auto parameters = BRepMeshingUtils::parameters(source, options);
    std::size_t batchCount = 1;
    ProgressiveMesh::FinalMeshEvent plan;
    bool planObserved = false;
    QElapsedTimer timer;
    timer.start();
    if (topologyBatches) {
        ProgressiveMesh::FinalMeshSettings execution;
        execution.observer = [&](const ProgressiveMesh::FinalMeshEvent& event) {
            if (event.phase == ProgressiveMesh::FinalMeshPhase::PlanReady) {
                plan = event;
                planObserved = true;
                batchCount = event.batchCount;
            }
        };
        QVERIFY(ProgressiveMesh::computeFinal(root, options, nullptr, {}, &execution)
            == ProgressiveMesh::Result::Completed);
    }
    else {
        BRepMeshingUtils::compute(source, options);
    }
    const double meshingMs = timer.nsecsElapsed() / 1e6;
    if (topologyBatches) {
        QVERIFY(planObserved);
        QCOMPARE(plan.uniqueFaces, std::size_t(6 * boxCount));
        QCOMPARE(plan.components, std::size_t(boxCount));
    }
    QCOMPARE(triangleCount(source), std::size_t(12 * boxCount));
    qInfo().nospace() << "final_mesh_stress boxes=" << boxCount
                     << " strategy=" << (topologyBatches ? "topology-batches" : "whole-root")
                     << " batches=" << batchCount << " deflection=" << parameters.Deflection
                     << " angle=" << parameters.Angle << " meshing_ms=" << meshingMs;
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
