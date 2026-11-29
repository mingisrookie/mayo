/****************************************************************************
** Copyright (c) 2026, Fougue SAS <https://www.fougue.pro>
** SPDX-License-Identifier: BSD-2-Clause
****************************************************************************/

// Deterministic, public CAD fixture: one STEP root, nested assembly instances,
// 64 distinct products, 512 visible occurrences, curved surfaces and colors.
//   mayo-repro-progressive <output-directory>

#include "../../src/base/application.h"
#include "../../src/base/brep_utils.h"
#include "../../src/base/document.h"
#include "../step_fixture_empty_product.h"

#include <BRepPrimAPI_MakeBox.hxx>
#include <BRepPrimAPI_MakeCylinder.hxx>
#include <BRepPrimAPI_MakeSphere.hxx>
#include <BRepPrimAPI_MakeTorus.hxx>
#include <STEPCAFControl_Reader.hxx>
#include <STEPCAFControl_Writer.hxx>
#include <TDataStd_Name.hxx>
#include <TopExp_Explorer.hxx>
#include <TopoDS_Compound.hxx>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace {

TopLoc_Location translated(double x, double y, double z)
{
    gp_Trsf trsf;
    trsf.SetTranslation(gp_Vec(x, y, z));
    return TopLoc_Location(trsf);
}

} // namespace

int main(int argc, char** argv)
{
    try {
        const std::filesystem::path directory = argc > 1 ? argv[1] : "progressive-repro";
        std::filesystem::create_directories(directory);
        const auto app = Mayo::makeOccHandle<Mayo::Application>();
        const auto doc = app->newDocument();
        const auto shapes = doc->xcaf().shapeTool();
        const auto colors = doc->xcaf().colorTool();
        const auto root = shapes->AddShape(Mayo::BRepUtils::makeEmptyCompound(), false);
        const auto grid = shapes->AddShape(Mayo::BRepUtils::makeEmptyCompound(), false);
        TDataStd_Name::Set(root, "Progressive loading - 512 occurrences");
        TDataStd_Name::Set(grid, "64 unique products");
        constexpr int productCount = 64;
        constexpr int gridCount = 8;
        for (int i = 0; i < productCount; ++i) {
            TopoDS_Shape shape;
            const double size = 4. + i * .03125;
            switch (i % 4) {
            case 0: shape = BRepPrimAPI_MakeBox(size, size * 1.4, size * 1.8); break;
            case 1: shape = BRepPrimAPI_MakeSphere(size); break;
            case 2: shape = BRepPrimAPI_MakeTorus(size * 1.5, size * .3); break;
            default: shape = BRepPrimAPI_MakeCylinder(size, size * 2.); break;
            }
            const TDF_Label part = shapes->AddShape(shape, false);
            TDataStd_Name::Set(part, ("Product " + std::to_string(i + 1)).c_str());
            colors->SetColor(part, Quantity_Color(.2 + (i % 3) * .3,
                    .2 + (i % 5) * .15, .2 + (i % 7) * .1, Quantity_TOC_RGB), XCAFDoc_ColorSurf);
            shapes->AddComponent(grid, part, translated((i % 8) * 30., (i / 8) * 30., 0.));
        }
        for (int i = 0; i < gridCount; ++i) {
            const TDF_Label occurrence = shapes->AddComponent(root, grid,
                    translated((i % 4) * 270., (i / 4) * 270., i * 3.));
            TDataStd_Name::Set(occurrence, ("Grid occurrence " + std::to_string(i + 1)).c_str());
            if (i == 7)
                colors->SetColor(occurrence, Quantity_NOC_ORANGE, XCAFDoc_ColorSurf);
        }
        shapes->UpdateAssemblies();
        STEPCAFControl_Writer writer;
        writer.SetColorMode(true);
        writer.SetNameMode(true);
        if (!writer.Transfer(doc, STEPControl_AsIs))
            throw std::runtime_error("Cannot transfer the synthetic assembly to STEP");
        const auto filepath = directory / "nested-512.step";
        if (writer.Write(filepath.string().c_str()) != IFSelect_RetDone)
            throw std::runtime_error("Cannot write the synthetic STEP fixture");

        const auto checkDoc = app->newDocument();
        STEPCAFControl_Reader reader;
        if (reader.ReadFile(filepath.string().c_str()) != IFSelect_RetDone || !reader.Transfer(checkDoc))
            throw std::runtime_error("Cannot re-import the synthetic STEP fixture");
        TDF_LabelSequence roots;
        checkDoc->xcaf().shapeTool()->GetFreeShapes(roots);
        if (roots.Length() != 1)
            throw std::runtime_error("The synthetic fixture must have exactly one assembly root");
        int solids = 0;
        for (TopExp_Explorer it(Mayo::XCaf::shape(roots.First()), TopAbs_SOLID); it.More(); it.Next())
            ++solids;
        if (solids != productCount * gridCount)
            throw std::runtime_error("Synthetic assembly lost occurrences during STEP round-trip");
        std::ofstream manifest(directory / "fixture.json");
        manifest << "{\n  \"file\": \"nested-512.step\",\n  \"roots\": 1,\n"
                 << "  \"products\": 64,\n  \"instances\": 512\n}\n";
        if (!manifest)
            throw std::runtime_error("Cannot write synthetic fixture manifest");
        std::cout << "VERIFIED progressive STEP: roots=1 products=64 instances=" << solids << '\n';

        // Keep nested-512.step unchanged for direct v3/v4 timing comparisons.
        // The separate regression fixture mirrors AP214 files which also carry
        // a metadata-only top-level document product with a PDS but no SDR.
        const auto emptyRootFilepath = directory / "nested-512-empty-root.step";
        const auto extra = Mayo::Tests::appendExtraProductFixture(filepath, emptyRootFilepath);
        const auto emptyRootDoc = app->newDocument();
        STEPCAFControl_Reader emptyRootReader;
        if (emptyRootReader.ReadFile(emptyRootFilepath.string().c_str()) != IFSelect_RetDone
                || emptyRootReader.NbRootsForTransfer() != 2 || !emptyRootReader.Transfer(emptyRootDoc))
            throw std::runtime_error("Cannot re-import the synthetic assembly with an empty STEP root");
        TDF_LabelSequence geometryRoots;
        emptyRootDoc->xcaf().shapeTool()->GetFreeShapes(geometryRoots);
        if (geometryRoots.Length() != 1)
            throw std::runtime_error("An empty STEP document product must not create an extra geometric root");
        int emptyRootSolids = 0;
        for (TopExp_Explorer it(Mayo::XCaf::shape(geometryRoots.First()), TopAbs_SOLID); it.More(); it.Next())
            ++emptyRootSolids;
        if (emptyRootSolids != productCount * gridCount)
            throw std::runtime_error("Empty-root STEP fixture changed the assembly occurrence count");
        std::ofstream emptyRootManifest(directory / "fixture-empty-root.json");
        emptyRootManifest << "{\n  \"file\": \"nested-512-empty-root.step\",\n  \"roots\": 2,\n"
                          << "  \"geometryRoots\": 1,\n  \"emptyRoots\": 1,\n  \"products\": 64,\n"
                          << "  \"instances\": 512,\n  \"emptyProductEntity\": "
                          << extra.productDefinition << "\n}\n";
        if (!emptyRootManifest)
            throw std::runtime_error("Cannot write empty-root fixture manifest");
        std::cout << "VERIFIED empty-root STEP: roots=2 geometryRoots=1 products=64 instances="
                  << emptyRootSolids << " emptyProduct=#" << extra.productDefinition << '\n';
        app->closeDocument(emptyRootDoc);
        app->closeDocument(checkDoc);
        app->closeDocument(doc);
        return 0;
    }
    catch (const Standard_Failure& error) {
        std::cerr << error.GetMessageString() << '\n';
    }
    catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
    }
    return 1;
}
