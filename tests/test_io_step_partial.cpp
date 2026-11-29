/****************************************************************************
** Copyright (c) 2026, Fougue SAS <https://www.fougue.pro>
** SPDX-License-Identifier: BSD-2-Clause
****************************************************************************/

#include "test_io.h"
#include <Standard_Version.hxx>
#include <QtTest/QtTest>

#if OCC_VERSION_HEX >= 0x070800

#include "step_fixture_empty_product.h"
#include "../src/base/application.h"
#include "../src/base/brep_utils.h"
#include "../src/base/caf_utils.h"
#include "../src/base/document.h"
#include "../src/base/io_system.h"
#include "../src/base/occ_static_variables_rollback.h"
#include "../src/base/string_conv.h"
#include "../src/base/task_manager.h"
#include "../src/base/task_progress.h"
#include "../src/io_occ/io_occ_step.h"
#include "../src/io_occ/step_partial_preview.h"

#include <BRepBndLib.hxx>
#include <BRepBuilderAPI_MakeFace.hxx>
#include <BRepBuilderAPI_Sewing.hxx>
#include <BRepGProp.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <BRepPrimAPI_MakeCylinder.hxx>
#include <BRep_Tool.hxx>
#include <Bnd_Box.hxx>
#include <Geom_CylindricalSurface.hxx>
#include <GProp_GProps.hxx>
#include <StepBasic_ProductDefinition.hxx>
#include <StepData_StepModel.hxx>
#include <StepGeom_Axis2Placement3d.hxx>
#include <StepRepr_NextAssemblyUsageOccurrence.hxx>
#include <StepRepr_ProductDefinitionShape.hxx>
#include <StepShape_ShapeDefinitionRepresentation.hxx>
#include <StepShape_ShapeRepresentation.hxx>
#include <TDataStd_Name.hxx>
#include <TopExp_Explorer.hxx>
#include <TopExp.hxx>
#include <TopTools_IndexedDataMapOfShapeListOfShape.hxx>
#include <TopTools_ListIteratorOfListOfShape.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Compound.hxx>
#include <TransferBRep.hxx>
#include <Transfer_Binder.hxx>
#include <Transfer_TransientProcess.hxx>
#include <XSControl_TransferReader.hxx>
#include <XSControl_WorkSession.hxx>
#include <gp_Ax1.hxx>

#include <QtCore/QFile>
#include <QtCore/QRegularExpression>
#include <QtCore/QTemporaryDir>

#include <algorithm>
#include <array>
#include <cmath>
#include <iomanip>
#include <iterator>
#include <set>
#include <sstream>
#include <vector>

namespace Mayo {
namespace {

using PartialShape = IO::Reader::PartialShape;
using PartialResult = IO::Private::StepPartialPreviewResult;
using PartialDiagnostic = IO::Private::StepPartialPreviewDiagnostic;

struct TestDocument {
    ApplicationPtr app = makeOccHandle<Application>();
    DocumentPtr doc = app->newDocument();
    ~TestDocument() { app->closeDocument(doc); }
};

TopLoc_Location placement(const gp_Dir& axis, double angle, const gp_Vec& translation)
{
    gp_Trsf transform;
    transform.SetRotation(gp_Ax1(gp_Pnt(), axis), angle);
    transform.SetTranslationPart(translation);
    return TopLoc_Location(transform);
}

// Compare observable, placed geometry rather than the implementation's assembly
// traversal. Unequal box sides, off-origin centers and the inertia tensor detect
// reversed multiplication order and duplicated/dropped root or part transforms.
using SolidSignature = std::array<double, 20>;

std::vector<SolidSignature> solidSignatures(const TopoDS_Shape& shape)
{
    std::vector<SolidSignature> signatures;
    for (TopExp_Explorer it(shape, TopAbs_SOLID); it.More(); it.Next()) {
        const TopoDS_Shape& solid = it.Current();
        GProp_GProps volume;
        BRepGProp::VolumeProperties(solid, volume);
        GProp_GProps area;
        BRepGProp::SurfaceProperties(solid, area);
        Bnd_Box bounds;
        BRepBndLib::AddOptimal(solid, bounds, false, false);
        SolidSignature value{};
        value[0] = volume.Mass();
        value[1] = area.Mass();
        const gp_Pnt center = volume.CentreOfMass();
        value[2] = center.X();
        value[3] = center.Y();
        value[4] = center.Z();
        bounds.Get(value[5], value[6], value[7], value[8], value[9], value[10]);
        const gp_Mat inertia = volume.MatrixOfInertia();
        for (int row = 1; row <= 3; ++row) {
            for (int column = 1; column <= 3; ++column)
                value[11 + (row - 1) * 3 + column - 1] = inertia.Value(row, column);
        }
        signatures.push_back(value);
    }
    return signatures;
}

std::vector<SolidSignature> documentSolids(const DocumentPtr& doc)
{
    std::vector<SolidSignature> result;
    for (const TDF_Label& root : doc->xcaf().topLevelFreeShapes()) {
        const auto values = solidSignatures(XCaf::shape(root));
        result.insert(result.end(), values.begin(), values.end());
    }
    return result;
}

bool signaturesEqual(const SolidSignature& left, const SolidSignature& right)
{
    for (std::size_t i = 0; i < left.size(); ++i) {
        double scale = std::max({1., std::abs(left[i]), std::abs(right[i])});
        // Near-zero inertia cross terms have cancellation error proportional to
        // the whole tensor, especially for the metre/mm fixture's large part.
        if (i >= 11) {
            for (std::size_t j = 11; j < left.size(); ++j)
                scale = std::max({scale, std::abs(left[j]), std::abs(right[j])});
        }
        const double tolerance = 2e-7 * scale;
        if (!std::isfinite(left[i]) || !std::isfinite(right[i])
                || std::abs(left[i] - right[i]) > tolerance)
            return false;
    }
    return true;
}

bool sameSolids(const std::vector<SolidSignature>& left, const std::vector<SolidSignature>& right)
{
    if (left.size() != right.size())
        return false;

    std::vector<bool> used(right.size(), false);
    for (const auto& solid : left) {
        std::size_t match = 0;
        while (match != right.size() && (used[match] || !signaturesEqual(solid, right[match])))
            ++match;
        if (match == right.size())
            return false;
        used[match] = true;
    }
    return true;
}

void appendLabelAttributes(const DocumentPtr& doc, const TDF_Label& label, std::ostream& stream)
{
    stream << '[' << to_stdString(CafUtils::labelAttrStdName(label))
           << ':' << XCaf::isShapeAssembly(label) << XCaf::isShapeReference(label)
           << XCaf::isShapeSimple(label);
    for (const XCAFDoc_ColorType type : {XCAFDoc_ColorGen, XCAFDoc_ColorSurf, XCAFDoc_ColorCurv}) {
        Quantity_Color color;
        const bool hasColor = doc->xcaf().colorTool()->GetColor(label, type, color);
        stream << ':' << hasColor;
        if (hasColor)
            stream << ',' << color.Red() << ',' << color.Green() << ',' << color.Blue();
    }
    for (const TDF_Label& sub : XCaf::shapeSubs(label))
        appendLabelAttributes(doc, sub, stream);
    if (XCaf::isShapeReference(label))
        appendLabelAttributes(doc, XCaf::shapeReferred(label), stream);
    else if (XCaf::isShapeAssembly(label)) {
        for (const TDF_Label& component : XCaf::shapeComponents(label))
            appendLabelAttributes(doc, component, stream);
    }
    stream << ']';
}

std::string documentAttributes(const DocumentPtr& doc)
{
    std::ostringstream stream;
    stream << std::setprecision(9);
    for (const TDF_Label& root : doc->xcaf().topLevelFreeShapes())
        appendLabelAttributes(doc, root, stream);
    return stream.str();
}

bool writeAssembly(const FilePath& filepath, bool placeRoot = false,
                   const char* unit = "MM", const char* externalPrefix = nullptr,
                   bool curved = false)
{
    TestDocument fixture;
    const auto shapes = fixture.doc->xcaf().shapeTool();
    const auto colors = fixture.doc->xcaf().colorTool();
    const auto newAssembly = [&](const char* name) {
        const TDF_Label label = shapes->AddShape(BRepUtils::makeEmptyCompound(), false);
        TDataStd_Name::Set(label, name);
        return label;
    };
    const auto newPart = [&](TopoDS_Shape shape, const char* name) {
        const TDF_Label label = fixture.doc->newEntityShapeLabel();
        fixture.doc->xcaf().setShape(label, shape);
        TDataStd_Name::Set(label, name);
        return label;
    };
    TopoDS_Shape firstShape = BRepPrimAPI_MakeBox(7., 11., 17.);
    TopoDS_Shape secondShape = BRepPrimAPI_MakeBox(9., 4., 15.);
    if (curved) {
        // Two sewn patches of the same curved surface exercise G1+ continuity
        // across distinct faces. A closed cylinder adds sharp cap boundaries
        // and a periodic seam; all are repeated under nontrivial placements.
        const double pi = std::acos(-1.);
        const auto surface = makeOccHandle<Geom_CylindricalSurface>(gp_Ax3(), 4.);
        BRepBuilderAPI_Sewing sewing;
        sewing.Add(BRepBuilderAPI_MakeFace(surface, 0., pi, 0., 17., 1e-7).Face());
        sewing.Add(BRepBuilderAPI_MakeFace(surface, pi, 2. * pi, 0., 17., 1e-7).Face());
        sewing.Perform();
        firstShape = sewing.SewedShape();
        secondShape = BRepPrimAPI_MakeCylinder(3., 15.);
    }
    firstShape.Location(placement(gp_Dir(0, 0, 1), .31, gp_Vec(3, -4, 6)));
    const TDF_Label first = newPart(firstShape, "Asymmetric red part");
    const TDF_Label second = newPart(secondShape, "Asymmetric blue part");
    colors->SetColor(first, Quantity_NOC_RED, XCAFDoc_ColorSurf);
    colors->SetColor(second, Quantity_NOC_BLUE1, XCAFDoc_ColorSurf);
    const TDF_Label faceLabel = shapes->AddSubShape(first,
            TopExp_Explorer(firstShape, TopAbs_FACE).Current());
    if (faceLabel.IsNull())
        return false;
    colors->SetColor(faceLabel, Quantity_NOC_YELLOW, XCAFDoc_ColorSurf);

    const TDF_Label nested = newAssembly("Nested products");
    const auto firstOccurrence = shapes->AddComponent(nested, first,
            placement(gp_Dir(1, 0, 0), .67, gp_Vec(13, 5, -2)));
    TDataStd_Name::Set(firstOccurrence, "First nested occurrence");
    shapes->AddComponent(nested, second,
            placement(gp_Dir(0, 1, 0), -.83, gp_Vec(-10, 20, 4)));
    const TDF_Label middle = newAssembly("Middle assembly");
    shapes->AddComponent(middle, nested,
            placement(gp_Dir(0, 0, 1), 1.07, gp_Vec(80, -12, 31)));
    const TDF_Label root = newAssembly("Single root assembly");
    const TDF_Label middleOccurrence = shapes->AddComponent(root, middle,
            placement(gp_Dir(0, 1, 0), -.39, gp_Vec(100, 45, -9)));
    colors->SetColor(middleOccurrence, Quantity_NOC_GREEN, XCAFDoc_ColorSurf);
    shapes->AddComponent(root, nested,
            placement(gp_Dir(1, 0, 0), 1.21, gp_Vec(-60, 90, 22)));
    const TDF_Label standalone = shapes->AddComponent(root, first,
            placement(gp_Dir(0, 0, 1), -.92, gp_Vec(-15, -80, 45)));
    colors->SetColor(standalone, Quantity_NOC_ORANGE, XCAFDoc_ColorSurf);
    shapes->UpdateAssemblies();
    if (placeRoot) {
        TDF_Label placed;
        if (!shapes->SetLocation(root, placement(gp_Dir(1, 2, 3), .51,
                gp_Vec(300, -120, 40)), placed))
            return false;
        TDataStd_Name::Set(placed, "Placed single root");
    }
    if (fixture.doc->xcaf().topLevelFreeShapes().Length() != 1)
        return false;

    STEPCAFControl_Writer writer;
    IO::OccStaticVariablesRollback staticVariables;
    staticVariables.change("write.step.unit", unit);
    staticVariables.change("write.step.schema", "AP214IS");
    writer.SetColorMode(true);
    writer.SetNameMode(true);
    return writer.Transfer(fixture.doc, STEPControl_AsIs, externalPrefix)
            && writer.Write(filepath.string().c_str()) == IFSelect_RetDone;
}

// Give only one leaf BRep a metre context while the other products and assembly
// contexts remain in millimetres. Clone its context so this is genuinely a mixed
// unit file even when an exporter shares context entities between products.
bool makeMixedUnits(const FilePath& filepath)
{
    QFile file(QString::fromStdString(filepath.string()));
    if (!file.open(QIODevice::ReadOnly))
        return false;
    QString text = QString::fromUtf8(file.readAll());
    file.close();
    const QRegularExpression representation(
            R"((#\d+\s*=\s*ADVANCED_BREP_SHAPE_REPRESENTATION\s*\([^;]*,)\s*#(\d+)\s*\)\s*;)");
    const auto representationMatch = representation.match(text);
    if (!representationMatch.hasMatch())
        return false;
    const QString contextId = representationMatch.captured(2);
    const QRegularExpression context("#" + contextId + R"(\s*=\s*([^;]+);)");
    const auto contextMatch = context.match(text);
    if (!contextMatch.hasMatch())
        return false;
    QString contextValue = contextMatch.captured(1);
    const QRegularExpression lengthUnit(R"((GLOBAL_UNIT_ASSIGNED_CONTEXT\s*\(\s*\(\s*)#\d+)");
    const auto unitMatch = lengthUnit.match(contextValue);
    if (!unitMatch.hasMatch())
        return false;
    int highestEntity = 0;
    auto entityMatches = QRegularExpression(R"(#(\d+)\s*=)").globalMatch(text);
    while (entityMatches.hasNext())
        highestEntity = std::max(highestEntity, entityMatches.next().captured(1).toInt());
    const QString metreId = QString::number(highestEntity + 1);
    const QString newContextId = QString::number(highestEntity + 2);
    contextValue.replace(unitMatch.capturedStart(), unitMatch.capturedLength(),
            unitMatch.captured(1) + '#' + metreId);
    text.replace(representationMatch.capturedStart(2), representationMatch.capturedLength(2), newContextId);
    const int endData = text.lastIndexOf("ENDSEC;");
    if (endData < 0)
        return false;
    text.insert(endData, '#' + metreId + "=(LENGTH_UNIT()NAMED_UNIT(*)SI_UNIT($,.METRE.));\n#"
            + newContextId + '=' + contextValue + ";\n");
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return false;
    return file.write(text.toUtf8()) == text.toUtf8().size();
}

// A placed XDE root is normally exported as an assembly occurrence. Exercise
// the different STEP case too: a root representation containing only axes,
// with a nonidentity axis which no NAUO transformation references. Ordinary
// OCCT import ignores this non-geometric root axis; previews must agree.
bool makeNonidentityRootAxis(const FilePath& filepath)
{
    STEPCAFControl_Reader reader;
    if (reader.ReadFile(filepath.string().c_str()) != IFSelect_RetDone
            || reader.NbRootsForTransfer() != 1)
        return false;
    const auto root = reader.ChangeReader().RootForTransfer(1);
    const auto model = reader.Reader().StepModel();
    Handle(StepShape_ShapeRepresentation) representation;
    for (int i = 1; i <= model->NbEntities(); ++i) {
        const auto definition = Handle(StepShape_ShapeDefinitionRepresentation)::DownCast(model->Value(i));
        if (definition.IsNull())
            continue;
        const auto productShape = Handle(StepRepr_ProductDefinitionShape)::DownCast(
                definition->Definition().PropertyDefinition());
        if (!productShape.IsNull() && productShape->Definition().ProductDefinition() == root) {
            representation = Handle(StepShape_ShapeRepresentation)::DownCast(definition->UsedRepresentation());
            break;
        }
    }
    if (representation.IsNull() || representation->NbItems() == 0)
        return false;
    for (int i = 1; i <= representation->NbItems(); ++i) {
        if (!representation->ItemsValue(i)->IsKind(STANDARD_TYPE(StepGeom_Axis2Placement3d)))
            return false;
    }
    const QString representationId = QString::number(model->Number(representation));
    QFile file(QString::fromStdString(filepath.string()));
    if (!file.open(QIODevice::ReadOnly))
        return false;
    QString text = QString::fromUtf8(file.readAll());
    file.close();
    const auto record = QRegularExpression("#" + representationId + R"(\s*=\s*[^;]+;)").match(text);
    if (!record.hasMatch())
        return false;
    int highestEntity = 0;
    auto entities = QRegularExpression(R"(#(\d+)\s*=)").globalMatch(text);
    while (entities.hasNext())
        highestEntity = std::max(highestEntity, entities.next().captured(1).toInt());
    const QString axis = QString::number(highestEntity + 1);
    const QString origin = QString::number(highestEntity + 2);
    const QString direction = QString::number(highestEntity + 3);
    const QString reference = QString::number(highestEntity + 4);
    QString modifiedRecord = record.captured();
    const auto items = QRegularExpression(
            R"(SHAPE_REPRESENTATION\s*\(\s*'[^']*'\s*,\s*\(([^)]*)\))").match(modifiedRecord);
    if (!items.hasMatch())
        return false;
    // Preserve all existing axes, including those referenced by component
    // transformations. Put the independent nonidentity axis first so an
    // incorrectly applied root-axis transform cannot be masked by identity.
    modifiedRecord.insert(items.capturedStart(1), '#' + axis + ',');
    text.replace(record.capturedStart(), record.capturedLength(), modifiedRecord);
    const int endData = text.lastIndexOf("ENDSEC;");
    if (endData < 0)
        return false;
    text.insert(endData, '#' + axis + "=AXIS2_PLACEMENT_3D('Independent root frame',#"
            + origin + ",#" + direction + ",#" + reference + ");\n#"
            + origin + "=CARTESIAN_POINT('',(400.,-300.,25.));\n#"
            + direction + "=DIRECTION('',(0.,1.,0.));\n#"
            + reference + "=DIRECTION('',(0.,0.,1.));\n");
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return false;
    return file.write(text.toUtf8()) == text.toUtf8().size();
}

bool readStandard(const FilePath& filepath, const DocumentPtr& doc)
{
    STEPCAFControl_Reader reader;
    return reader.ReadFile(filepath.string().c_str()) == IFSelect_RetDone && reader.Transfer(doc);
}

std::vector<SolidSignature> previewSolids(const std::vector<PartialShape>& previews)
{
    std::vector<SolidSignature> result;
    for (const PartialShape& preview : previews) {
        for (const TopLoc_Location& location : preview.instances) {
            const auto values = solidSignatures(preview.shape.Moved(location));
            result.insert(result.end(), values.begin(), values.end());
        }
    }
    return result;
}

std::vector<int> leafProducts(const Handle(StepData_StepModel)& model)
{
    std::set<int> parents;
    std::set<int> children;
    for (int i = 1; i <= model->NbEntities(); ++i) {
        const auto usage = Handle(StepRepr_NextAssemblyUsageOccurrence)::DownCast(model->Value(i));
        if (usage) {
            parents.insert(model->Number(usage->RelatingProductDefinition()));
            children.insert(model->Number(usage->RelatedProductDefinition()));
        }
    }
    std::vector<int> leaves;
    std::set_difference(children.begin(), children.end(), parents.begin(), parents.end(),
            std::back_inserter(leaves));
    return leaves;
}

} // namespace

void TestIO::StepPartial_nestedAssembly_test_data()
{
    QTest::addColumn<bool>("placedRoot");
    QTest::addColumn<bool>("mixedUnits");
    QTest::addColumn<bool>("nonidentityRootAxis");
    QTest::addColumn<QString>("unit");
    QTest::newRow("nested rotations and intrinsic part placement") << false << false << false << QString("MM");
    QTest::newRow("placed root and nested rotations") << true << false << false << QString("MM");
    QTest::newRow("inch geometry and placement units") << true << false << false << QString("INCH");
    QTest::newRow("mixed metre and millimetre products") << false << true << false << QString("MM");
    QTest::newRow("nonidentity root representation axis") << false << false << true << QString("MM");
}

void TestIO::StepPartial_nestedAssembly_test()
{
    QFETCH(bool, placedRoot);
    QFETCH(bool, mixedUnits);
    QFETCH(bool, nonidentityRootAxis);
    QFETCH(QString, unit);
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const FilePath filepath = directory.filePath("assembly.step").toStdString();
    QVERIFY(writeAssembly(filepath, placedRoot, unit.toLatin1().constData()));
    if (mixedUnits)
        QVERIFY(makeMixedUnits(filepath));
    std::vector<SolidSignature> beforeRootAxis;
    if (nonidentityRootAxis) {
        TestDocument unmodified;
        QVERIFY(readStandard(filepath, unmodified.doc));
        beforeRootAxis = documentSolids(unmodified.doc);
        QVERIFY(makeNonidentityRootAxis(filepath));
    }

    TestDocument reference;
    QVERIFY(readStandard(filepath, reference.doc));
    QCOMPARE(reference.doc->xcaf().topLevelFreeShapes().Length(), 1);
    const auto referenceSolids = documentSolids(reference.doc);
    QCOMPARE(referenceSolids.size(), std::size_t(5));
    if (nonidentityRootAxis)
        QVERIFY(sameSolids(beforeRootAxis, referenceSolids));
    if (mixedUnits) {
        // The altered context must actually affect geometry, not an unused unit.
        QVERIFY(std::any_of(referenceSolids.begin(), referenceSolids.end(),
                [](const SolidSignature& solid) { return solid[0] > 1.e10; }));
        QVERIFY(std::any_of(referenceSolids.begin(), referenceSolids.end(),
                [](const SolidSignature& solid) { return solid[0] < 1.e4; }));
    }

    TestDocument actual;
    IO::OccStepReader reader;
    std::vector<PartialShape> previews;
    std::vector<std::string> conversionEvents;
    bool documentEmptyDuringPreview = true;
    reader.setGeometryProgressCallback([&](std::size_t completed, std::size_t total) {
        conversionEvents.push_back("geometry:" + std::to_string(completed) + '/' + std::to_string(total));
    });
    reader.setPartialShapeCallback([&](PartialShape&& preview) {
        documentEmptyDuringPreview = documentEmptyDuringPreview
                && actual.doc->xcaf().topLevelFreeShapes().IsEmpty();
        conversionEvents.push_back("preview:" + std::to_string(preview.completedProducts));
        previews.push_back(std::move(preview));
        return true;
    });
    QVERIFY(reader.readFile(filepath, nullptr));
    const auto roots = reader.transfer(actual.doc, nullptr);
    QCOMPARE(roots.Length(), 1);
    QCOMPARE(previews.size(), std::size_t(2));
    QVERIFY(documentEmptyDuringPreview); // No whole-XDE transfer before the callback.
    const std::vector<std::string> expectedEvents{
        "geometry:0/2", "geometry:1/2", "preview:1", "geometry:2/2", "preview:2"
    };
    QVERIFY(conversionEvents == expectedEvents);
    std::set<std::uint64_t> productIds;
    std::size_t occurrenceCount = 0;
    for (std::size_t i = 0; i < previews.size(); ++i) {
        QVERIFY(!previews[i].shape.IsNull());
        QCOMPARE(previews[i].completedProducts, i + 1);
        QCOMPARE(previews[i].totalProducts, std::size_t(2));
        QVERIFY(productIds.insert(previews[i].productId).second);
        occurrenceCount += previews[i].instances.size();
    }
    QCOMPARE(occurrenceCount, std::size_t(5));
    QVERIFY(previews.front().completedProducts < previews.front().totalProducts);
    QVERIFY2(sameSolids(previewSolids(previews), referenceSolids),
            "Early product geometry/placements differ from normal STEP import");
    QVERIFY2(sameSolids(documentSolids(actual.doc), referenceSolids),
            "Final XDE geometry changed after partial conversion");
    QCOMPARE(documentAttributes(actual.doc), documentAttributes(reference.doc));
    QVERIFY(reader.isSelfContained());
}

void TestIO::StepPartial_reusesConvertedProducts_test()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const FilePath filepath = directory.filePath("reuse.step").toStdString();
    QVERIFY(writeAssembly(filepath, true));
    TestDocument actual;
    STEPCAFControl_Reader reader;
    QVERIFY(reader.ReadFile(filepath.string().c_str()) == IFSelect_RetDone);
    const auto model = reader.Reader().StepModel();
    const auto leaves = leafProducts(model);
    QCOMPARE(leaves.size(), std::size_t(2));
    struct ConvertedProduct {
        Handle(Standard_Transient) entity;
        Handle(Transfer_Binder) binder;
        TopoDS_Shape sourceShape;
        TopoDS_Shape snapshot;
    };
    std::vector<ConvertedProduct> converted;
    std::vector<IO::Private::StepProductTiming> productTimings;
    bool actualBindingCountMatchesProgress = true;
    const auto result = IO::Private::stepPartialPreview(reader, actual.doc, nullptr,
            [&](PartialShape&& preview) {
                const auto entity = model->Value(int(preview.productId));
                const auto process = reader.Reader().WS()->TransferReader()->TransientProcess();
                const auto binder = process->Find(entity);
                std::size_t boundGeometry = 0;
                for (int id : leaves) {
                    if (!TransferBRep::ShapeResult(process, model->Value(id)).IsNull())
                        ++boundGeometry;
                }
                actualBindingCountMatchesProgress = actualBindingCountMatchesProgress
                        && boundGeometry == preview.completedProducts;
                converted.push_back({entity, binder, TransferBRep::ShapeResult(binder), preview.shape});
                return true;
            }, {}, {}, [&](const IO::Private::StepProductTiming& timing) {
                productTimings.push_back(timing);
            });
    QVERIFY(result == PartialResult::Completed);
    QCOMPARE(converted.size(), std::size_t(2));
    QCOMPARE(productTimings.size(), std::size_t(4));
    for (std::size_t i = 0; i < converted.size(); ++i) {
        const auto& started = productTimings[i * 2];
        const auto& finished = productTimings[i * 2 + 1];
        QVERIFY(started.event == IO::Private::StepProductTiming::Event::Started);
        QVERIFY(finished.event == IO::Private::StepProductTiming::Event::Completed);
        QCOMPARE(started.ordinal, i + 1);
        QCOMPARE(finished.ordinal, i + 1);
        QCOMPARE(finished.totalProducts, converted.size());
        QCOMPARE(finished.entityId, model->IdentLabel(converted[i].entity));
        QVERIFY(finished.transferSucceeded);
        QVERIFY(finished.hasShape);
        QVERIFY(!finished.canceled);
        QVERIFY(finished.transferMs >= 0);
        QVERIFY(finished.copyMs >= 0);
        QVERIFY(finished.publishMs >= 0);
        QVERIFY(!finished.operations.empty());
        double operationMs = 0;
        for (const auto& operation : finished.operations) {
            QVERIFY(!operation.progressScope.empty());
            QVERIFY(operation.elapsedMs >= 0);
            operationMs += operation.elapsedMs;
        }
        // Progress-scope intervals partition the transfer, rather than
        // multiplying nested scopes into misleading CPU-time totals.
        QVERIFY(operationMs <= finished.transferMs + 0.1);
    }
    QVERIFY(actualBindingCountMatchesProgress); // Later product genuinely unconverted at first preview.
    QVERIFY(actual.doc->xcaf().topLevelFreeShapes().IsEmpty());
    for (const auto& product : converted) {
        QVERIFY(!product.binder.IsNull());
        QVERIFY(!product.sourceShape.IsNull());
        QVERIFY(!product.snapshot.IsPartner(product.sourceShape));
        const auto sourceFace = TopExp_Explorer(product.sourceShape, TopAbs_FACE).Current();
        const auto snapshotFace = TopExp_Explorer(product.snapshot, TopAbs_FACE).Current();
        QVERIFY(!sourceFace.IsPartner(snapshotFace));
        QVERIFY(BRep_Tool::Surface(TopoDS::Face(sourceFace)).get()
                != BRep_Tool::Surface(TopoDS::Face(snapshotFace)).get());
    }
    QVERIFY(reader.Transfer(actual.doc));
    const auto process = reader.Reader().WS()->TransferReader()->TransientProcess();
    for (const auto& product : converted) {
        const auto finalBinder = process->Find(product.entity);
        QCOMPARE(finalBinder.get(), product.binder.get());
        QVERIFY(TransferBRep::ShapeResult(finalBinder).IsPartner(product.sourceShape));
    }
    QCOMPARE(documentSolids(actual.doc).size(), std::size_t(5));
}

void TestIO::StepPartial_finalRegularity_test()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const FilePath filepath = directory.filePath("curved-continuity.step").toStdString();
    QVERIFY(writeAssembly(filepath, true, "MM", nullptr, true));
    IO::OccStaticVariablesRollback staticVariables;
    staticVariables.change("read.encoderegularity.angle", .1);
    TestDocument reference;
    QVERIFY(readStandard(filepath, reference.doc));
    TestDocument actual;
    IO::OccStepReader reader;
    int previews = 0;
    reader.setPartialShapeCallback([&](PartialShape&&) { ++previews; return true; });
    QVERIFY(reader.readFile(filepath, nullptr));
    QVERIFY(!reader.transfer(actual.doc, nullptr).IsEmpty());
    QCOMPARE(previews, 2);
    QVERIFY(sameSolids(documentSolids(actual.doc), documentSolids(reference.doc)));
    QCOMPARE(documentAttributes(actual.doc), documentAttributes(reference.doc));

    struct EdgeRecord {
        std::array<double, 7> geometry{};
        int parents = 0;
        int continuity = -1;
        bool seam = false;
    };
    const auto records = [](const DocumentPtr& doc) {
        std::vector<EdgeRecord> result;
        for (const auto& root : doc->xcaf().topLevelFreeShapes()) {
            TopTools_IndexedDataMapOfShapeListOfShape ancestors;
            TopExp::MapShapesAndAncestors(XCaf::shape(root), TopAbs_EDGE, TopAbs_FACE, ancestors);
            for (int i = 1; i <= ancestors.Extent(); ++i) {
                const auto edge = TopoDS::Edge(ancestors.FindKey(i));
                const auto& faces = ancestors.FindFromIndex(i);
                if (faces.IsEmpty())
                    continue;
                EdgeRecord record;
                record.parents = faces.Extent();
                const auto firstFace = TopoDS::Face(faces.First());
                record.seam = BRep_Tool::IsClosed(edge, firstFace);
                if (faces.Extent() >= 2)
                    record.continuity = int(BRep_Tool::Continuity(edge, firstFace, TopoDS::Face(faces.Last())));
                Bnd_Box bounds;
                BRepBndLib::AddOptimal(edge, bounds, false, false);
                bounds.Get(record.geometry[0], record.geometry[1], record.geometry[2],
                           record.geometry[3], record.geometry[4], record.geometry[5]);
                GProp_GProps length;
                BRepGProp::LinearProperties(edge, length);
                record.geometry[6] = length.Mass();
                result.push_back(record);
            }
        }
        return result;
    };
    const auto expected = records(reference.doc);
    const auto observed = records(actual.doc);
    QCOMPARE(observed.size(), expected.size());
    QVERIFY(std::any_of(expected.begin(), expected.end(), [](const auto& edge) { return edge.continuity == int(GeomAbs_C0); }));
    QVERIFY(std::any_of(expected.begin(), expected.end(), [](const auto& edge) { return edge.continuity > int(GeomAbs_C0); }));
    QVERIFY(std::any_of(expected.begin(), expected.end(), [](const auto& edge) { return edge.seam; }));
    std::vector<bool> matched(expected.size(), false);
    for (const auto& edge : observed) {
        std::size_t index = 0;
        for (; index != expected.size(); ++index) {
            const auto& other = expected[index];
            if (matched[index] || edge.parents != other.parents
                    || edge.continuity != other.continuity || edge.seam != other.seam)
                continue;
            bool same = true;
            for (std::size_t j = 0; j < edge.geometry.size(); ++j) {
                const double scale = std::max({1., std::abs(edge.geometry[j]), std::abs(other.geometry[j])});
                same = same && std::abs(edge.geometry[j] - other.geometry[j]) <= scale * 2e-7;
            }
            if (same)
                break;
        }
        QVERIFY2(index != expected.size(), "Placed edge continuity/seam differs from ordinary STEP import");
        matched[index] = true;
    }
}

void TestIO::StepPartial_cancelBeforeConversion_test()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const FilePath filepath = directory.filePath("cancel-before.step").toStdString();
    QVERIFY(writeAssembly(filepath));
    TestDocument actual;
    STEPCAFControl_Reader reader;
    QVERIFY(reader.ReadFile(filepath.string().c_str()) == IFSelect_RetDone);
    int published = 0;
    PartialResult result = PartialResult::Completed;
    TaskManager tasks;
    const TaskId task = tasks.newTask([&](TaskProgress* progress) {
        tasks.requestAbort(progress->taskId()); // exec() runs on the manager's owning thread.
        result = IO::Private::stepPartialPreview(reader, actual.doc, progress,
                [&](PartialShape&&) { ++published; return true; });
    });
    tasks.exec(task);
    QVERIFY(result == PartialResult::Aborted);
    QCOMPARE(published, 0);
    QVERIFY(actual.doc->xcaf().topLevelFreeShapes().IsEmpty());
    const auto process = reader.Reader().WS()->TransferReader()->TransientProcess();
    QVERIFY(process.IsNull() || process->NbMapped() == 0);
}

void TestIO::StepPartial_cancelBetweenProducts_test()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const FilePath filepath = directory.filePath("cancel-between.step").toStdString();
    QVERIFY(writeAssembly(filepath));
    TestDocument actual;
    IO::OccStepReader reader;
    int published = 0;
    bool remainingGeometry = false;
    reader.setPartialShapeCallback([&](PartialShape&& preview) {
        ++published;
        remainingGeometry = preview.completedProducts < preview.totalProducts;
        return false;
    });
    QVERIFY(reader.readFile(filepath, nullptr));
    QVERIFY(reader.transfer(actual.doc, nullptr).IsEmpty());
    QCOMPARE(published, 1);
    QVERIFY(remainingGeometry);
    QVERIFY(actual.doc->xcaf().topLevelFreeShapes().IsEmpty());
}

void TestIO::StepPartial_externalReferencesFallback_test()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const FilePath filepath = directory.filePath("external-assembly.step").toStdString();
    const std::string externalPrefix = directory.filePath("component-").toStdString();
    QVERIFY(writeAssembly(filepath, false, "MM", externalPrefix.c_str()));
    TestDocument actual;
    STEPCAFControl_Reader reader;
    QVERIFY(reader.ReadFile(filepath.string().c_str()) == IFSelect_RetDone);
    int published = 0;
    const auto result = IO::Private::stepPartialPreview(reader, actual.doc, nullptr,
            [&](PartialShape&&) { ++published; return true; });
    QVERIFY(result == PartialResult::Unsupported);
    QCOMPARE(published, 0);
    QVERIFY(actual.doc->xcaf().topLevelFreeShapes().IsEmpty());
    const auto process = reader.Reader().WS()->TransferReader()->TransientProcess();
    QVERIFY(process.IsNull() || process->NbMapped() == 0);
    QVERIFY(reader.Transfer(actual.doc));
    QCOMPARE(documentSolids(actual.doc).size(), std::size_t(5));
    QVERIFY(!reader.ExternFiles().IsEmpty());

    TestDocument integrated;
    IO::OccStepReader integratedReader;
    integratedReader.setPartialShapeCallback([&](PartialShape&&) { ++published; return true; });
    QVERIFY(integratedReader.readFile(filepath, nullptr));
    QCOMPARE(integratedReader.transfer(integrated.doc, nullptr).Length(), 1);
    QCOMPARE(published, 0);
    QVERIFY(!integratedReader.isSelfContained());
    QVERIFY(sameSolids(documentSolids(actual.doc), documentSolids(integrated.doc)));
    QCOMPARE(documentAttributes(actual.doc), documentAttributes(integrated.doc));
}

void TestIO::StepPartial_emptyIndependentRoot_test_data()
{
    QTest::addColumn<bool>("emptyRootFirst");
    QTest::newRow("empty root follows geometric assembly") << false;
    QTest::newRow("empty root precedes geometric assembly") << true;
}

void TestIO::StepPartial_emptyIndependentRoot_test()
{
    QFETCH(bool, emptyRootFirst);
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const FilePath original = directory.filePath("original.step").toStdString();
    const FilePath filepath = directory.filePath("assembly-with-empty-root.step").toStdString();
    QVERIFY(writeAssembly(original, true));
    const auto extra = Tests::appendExtraProductFixture(original, filepath,
            Tests::ExtraProductRelation::IndependentEmpty, emptyRootFirst);
    TestDocument reference;
    QVERIFY(readStandard(filepath, reference.doc));
    QCOMPARE(documentSolids(reference.doc).size(), std::size_t(5));
    QCOMPARE(reference.doc->xcaf().topLevelFreeShapes().Length(), 1);

    TestDocument actual;
    STEPCAFControl_Reader reader;
    QVERIFY(reader.ReadFile(filepath.string().c_str()) == IFSelect_RetDone);
    QCOMPARE(reader.NbRootsForTransfer(), 2);
    const auto model = reader.Reader().StepModel();
    const auto leaves = leafProducts(model);
    QCOMPARE(leaves.size(), std::size_t(2));
    std::vector<PartialShape> previews;
    std::vector<PartialDiagnostic> diagnostics;
    std::vector<std::pair<std::size_t, std::size_t>> geometry;
    bool actualBindingCountMatchesProgress = true;
    bool documentEmptyDuringPreview = true;
    const auto result = IO::Private::stepPartialPreview(reader, actual.doc, nullptr,
            [&](PartialShape&& preview) {
                const auto process = reader.Reader().WS()->TransferReader()->TransientProcess();
                std::size_t boundGeometry = 0;
                for (int id : leaves) {
                    if (!TransferBRep::ShapeResult(process, model->Value(id)).IsNull())
                        ++boundGeometry;
                }
                actualBindingCountMatchesProgress = actualBindingCountMatchesProgress
                        && boundGeometry == preview.completedProducts;
                documentEmptyDuringPreview = documentEmptyDuringPreview
                        && actual.doc->xcaf().topLevelFreeShapes().IsEmpty();
                previews.push_back(std::move(preview));
                return true;
            }, [&](std::size_t completed, std::size_t total) {
                geometry.emplace_back(completed, total);
            }, [&](const PartialDiagnostic& diagnostic) {
                diagnostics.push_back(diagnostic);
            });
    QVERIFY(result == PartialResult::Completed);
    QCOMPARE(previews.size(), std::size_t(2));
    QVERIFY(actualBindingCountMatchesProgress);
    QVERIFY(documentEmptyDuringPreview);
    QCOMPARE(previews.front().completedProducts, std::size_t(1));
    QCOMPARE(previews.front().totalProducts, std::size_t(2));
    const std::vector<std::pair<std::size_t, std::size_t>> expectedGeometry{{0, 2}, {1, 2}, {2, 2}};
    QVERIFY(geometry == expectedGeometry);
    QCOMPARE(diagnostics.size(), std::size_t(1));
    const auto& skipped = diagnostics.front();
    QVERIFY(skipped.kind == PartialDiagnostic::Kind::SkippedEmptyRoot);
    QCOMPARE(skipped.code, std::string("empty-independent-root"));
    QVERIFY(!skipped.reason.empty());
    QCOMPARE(skipped.entityId, extra.productDefinition);
    QVERIFY(skipped.modelIndex > 0);
    QVERIFY(skipped.entityId != skipped.modelIndex);
    QCOMPARE(model->IdentLabel(model->Value(skipped.modelIndex)), skipped.entityId);
    QVERIFY(TransferBRep::ShapeResult(reader.Reader().WS()->TransferReader()->TransientProcess(),
            model->Value(skipped.modelIndex)).IsNull());
    QVERIFY(sameSolids(previewSolids(previews), documentSolids(reference.doc)));

    QVERIFY(reader.Transfer(actual.doc));
    QVERIFY2(sameSolids(documentSolids(actual.doc), documentSolids(reference.doc)),
            "Ignoring a proven metadata-only root must not alter the final geometry or placements");
    QCOMPARE(documentAttributes(actual.doc), documentAttributes(reference.doc));
}

void TestIO::StepPartial_ambiguousEmptyProductFallback_test_data()
{
    using Relation = Tests::ExtraProductRelation;
    QTest::addColumn<int>("relation");
    QTest::newRow("empty product has assembly children") << int(Relation::ParentOfAssembly);
    QTest::newRow("empty product belongs to an assembly") << int(Relation::ChildOfAssembly);
    QTest::newRow("standalone product owns actual geometry") << int(Relation::DirectGeometry);
    QTest::newRow("PDS has a shape aspect") << int(Relation::ShapeAspect);
    QTest::newRow("product has an indirect representation") << int(Relation::IndirectRepresentation);
    QTest::newRow("product has a non-assembly relationship") << int(Relation::OtherProductRelationship);
}

void TestIO::StepPartial_ambiguousEmptyProductFallback_test()
{
    QFETCH(int, relation);
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const FilePath filepath = directory.filePath("ambiguous-extra-product.step").toStdString();
    QVERIFY(writeAssembly(filepath));
    Tests::appendExtraProductFixture(filepath, filepath, Tests::ExtraProductRelation(relation));
    TestDocument actual;
    STEPCAFControl_Reader reader;
    QVERIFY(reader.ReadFile(filepath.string().c_str()) == IFSelect_RetDone);
    int published = 0;
    std::vector<PartialDiagnostic> diagnostics;
    const auto result = IO::Private::stepPartialPreview(reader, actual.doc, nullptr,
            [&](PartialShape&&) { ++published; return true; }, {},
            [&](const PartialDiagnostic& diagnostic) { diagnostics.push_back(diagnostic); });
    QVERIFY(result == PartialResult::Unsupported);
    QCOMPARE(published, 0);
    QVERIFY(actual.doc->xcaf().topLevelFreeShapes().IsEmpty());
    const auto process = reader.Reader().WS()->TransferReader()->TransientProcess();
    QVERIFY(process.IsNull() || process->NbMapped() == 0);
    QVERIFY(!diagnostics.empty());
    for (const auto& diagnostic : diagnostics) {
        QVERIFY(diagnostic.kind == PartialDiagnostic::Kind::Fallback);
        QVERIFY(!diagnostic.code.empty());
        QVERIFY(!diagnostic.reason.empty());
        QVERIFY(diagnostic.entityId > 0);
        QVERIFY(diagnostic.modelIndex > 0);
        const auto model = reader.Reader().StepModel();
        QCOMPARE(model->IdentLabel(model->Value(diagnostic.modelIndex)), diagnostic.entityId);
    }
}

void TestIO::StepPartial_diagnosticBeforeTransferCompletion_test_data()
{
    QTest::addColumn<bool>("fallback");
    QTest::newRow("empty-root skip immediately reported") << false;
    QTest::newRow("unsupported representation immediately reported") << true;
}

void TestIO::StepPartial_diagnosticBeforeTransferCompletion_test()
{
    QFETCH(bool, fallback);
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const FilePath filepath = directory.filePath("immediate-diagnostic.step").toStdString();
    QVERIFY(writeAssembly(filepath));
    const auto extra = Tests::appendExtraProductFixture(filepath, filepath, fallback
            ? Tests::ExtraProductRelation::ShapeAspect : Tests::ExtraProductRelation::IndependentEmpty);
    TestDocument actual;
    bool transferComplete = false;
    bool entitiesPublished = false;
    bool everyDiagnosticWasImmediate = true;
    bool entityIdentified = false;
    std::size_t diagnosticCount = 0;
    std::size_t productStartCount = 0;
    std::size_t productTimingCount = 0;
    std::size_t assemblyTimingCount = 0;
    std::size_t previewCount = 0;
    const bool imported = m_ioSystem->importInDocument(IO::System::ArgsImport()
            .setTargetDocument(actual.doc)
            .setFilepath(filepath)
            .setPartialShape([&](PartialShape&&) { ++previewCount; return true; })
            .setTransferDiagnostic([&](MessageType, std::string_view message) {
                // Profiling now uses the same live diagnostic channel. All
                // messages precede the import-completed callback, but the
                // final assembly timing is emitted after XDE is populated.
                everyDiagnosticWasImmediate = everyDiagnosticWasImmediate
                        && !transferComplete && !entitiesPublished;
                if (message.find("[STEP product start]") != std::string_view::npos)
                    ++productStartCount;
                if (message.find("[STEP product timing]") != std::string_view::npos)
                    ++productTimingCount;
                if (message.find("[STEP assembly timing]") != std::string_view::npos)
                    ++assemblyTimingCount;
                const bool planDiagnostic = message.find("[STEP preview fallback]") != std::string_view::npos
                        || message.find("[STEP preview skipped empty root]") != std::string_view::npos;
                if (!planDiagnostic)
                    return;
                ++diagnosticCount;
                everyDiagnosticWasImmediate = everyDiagnosticWasImmediate
                        && actual.doc->xcaf().topLevelFreeShapes().IsEmpty();
                const std::string identifier = '#' + std::to_string(
                        fallback ? extra.association : extra.productDefinition);
                entityIdentified = entityIdentified || message.find(identifier) != std::string_view::npos;
            })
            .setTransferCompleted([&](const auto&, const auto&) { transferComplete = true; })
            .setPublishEntities([&](const auto&) { entitiesPublished = true; }));
    QVERIFY(imported);
    QVERIFY(transferComplete);
    QVERIFY(entitiesPublished);
    QVERIFY(diagnosticCount > 0);
    QVERIFY(everyDiagnosticWasImmediate);
    QVERIFY(entityIdentified);
    QCOMPARE(previewCount, fallback ? std::size_t(0) : std::size_t(2));
    QCOMPARE(productStartCount, previewCount);
    QCOMPARE(productTimingCount, previewCount);
    QCOMPARE(assemblyTimingCount, fallback ? std::size_t(0) : std::size_t(1));
    QCOMPARE(documentSolids(actual.doc).size(), std::size_t(5));
}

} // namespace Mayo

#else

namespace Mayo {

void TestIO::StepPartial_nestedAssembly_test_data() {}

void TestIO::StepPartial_nestedAssembly_test()
{
    QSKIP("Partial STEP conversion requires OCCT 7.8+");
}

void TestIO::StepPartial_reusesConvertedProducts_test()
{
    QSKIP("Partial STEP conversion requires OCCT 7.8+");
}

void TestIO::StepPartial_cancelBeforeConversion_test()
{
    QSKIP("Partial STEP conversion requires OCCT 7.8+");
}

void TestIO::StepPartial_cancelBetweenProducts_test()
{
    QSKIP("Partial STEP conversion requires OCCT 7.8+");
}

void TestIO::StepPartial_externalReferencesFallback_test()
{
    QSKIP("Partial STEP conversion requires OCCT 7.8+");
}

void TestIO::StepPartial_emptyIndependentRoot_test_data() {}
void TestIO::StepPartial_ambiguousEmptyProductFallback_test_data() {}
void TestIO::StepPartial_diagnosticBeforeTransferCompletion_test_data() {}

void TestIO::StepPartial_emptyIndependentRoot_test()
{
    QSKIP("Partial STEP conversion requires OCCT 7.8+");
}

void TestIO::StepPartial_ambiguousEmptyProductFallback_test()
{
    QSKIP("Partial STEP conversion requires OCCT 7.8+");
}

void TestIO::StepPartial_diagnosticBeforeTransferCompletion_test()
{
    QSKIP("Partial STEP conversion requires OCCT 7.8+");
}

} // namespace Mayo

#endif
