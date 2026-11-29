/****************************************************************************
** Copyright (c) 2026, Mayo contributors
** SPDX-License-Identifier: BSD-2-Clause
****************************************************************************/

#pragma once

// A standalone PRODUCT_DEFINITION_SHAPE without an SDR is emitted by some
// AP214 exporters for the surrounding document. Keep the geometry-bearing
// fixture untouched and append explicit STEP records to reproduce that case.

#include <STEPCAFControl_Reader.hxx>
#include <StepBasic_Product.hxx>
#include <StepBasic_ProductContext.hxx>
#include <StepBasic_ProductDefinition.hxx>
#include <StepBasic_ProductDefinitionContext.hxx>
#include <StepBasic_ProductDefinitionFormation.hxx>
#include <StepData_StepModel.hxx>
#include <StepGeom_Axis2Placement3d.hxx>
#include <StepShape_ShapeDefinitionRepresentation.hxx>
#include <StepShape_ShapeRepresentation.hxx>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <stdexcept>
#include <string>

namespace Mayo::Tests {

enum class ExtraProductRelation {
    IndependentEmpty,
    ParentOfAssembly,
    ChildOfAssembly,
    DirectGeometry,
    ShapeAspect,
    IndirectRepresentation,
    OtherProductRelationship
};

struct ExtraProductIds {
    int productDefinition = 0;
    int productDefinitionShape = 0;
    int association = 0;
};

inline ExtraProductIds appendExtraProductFixture(
        const std::filesystem::path& source, const std::filesystem::path& output,
        ExtraProductRelation relation = ExtraProductRelation::IndependentEmpty,
        bool beforeOriginalRecords = false)
{
    STEPCAFControl_Reader reader;
    if (reader.ReadFile(source.string().c_str()) != IFSelect_RetDone
            || reader.NbRootsForTransfer() != 1)
        throw std::runtime_error("Extra-product fixture needs one valid STEP assembly root");
    const auto root = Handle(StepBasic_ProductDefinition)::DownCast(reader.ChangeReader().RootForTransfer(1));
    if (root.IsNull() || root->Formation().IsNull() || root->Formation()->OfProduct().IsNull()
            || root->Formation()->OfProduct()->NbFrameOfReference() == 0)
        throw std::runtime_error("Extra-product fixture has no product context");

    const auto model = reader.Reader().StepModel();
    const int productContext = model->IdentLabel(root->Formation()->OfProduct()->FrameOfReferenceValue(1));
    const int definitionContext = model->IdentLabel(root->FrameOfReference());
    const int rootId = model->IdentLabel(root);
    int highestId = 0;
    int geometryRepresentation = 0;
    for (int i = 1; i <= model->NbEntities(); ++i) {
        highestId = std::max(highestId, model->IdentLabel(model->Value(i)));
        const auto sdr = Handle(StepShape_ShapeDefinitionRepresentation)::DownCast(model->Value(i));
        if (sdr.IsNull() || geometryRepresentation != 0)
            continue;
        const auto representation = Handle(StepShape_ShapeRepresentation)::DownCast(sdr->UsedRepresentation());
        if (representation.IsNull())
            continue;
        for (int item = 1; item <= representation->NbItems(); ++item) {
            if (!representation->ItemsValue(item)->IsKind(STANDARD_TYPE(StepGeom_Axis2Placement3d))) {
                geometryRepresentation = model->IdentLabel(representation);
                break;
            }
        }
    }
    if (productContext <= 0 || definitionContext <= 0 || rootId <= 0 || geometryRepresentation <= 0)
        throw std::runtime_error("Extra-product fixture is missing source STEP entities");

    // Deliberately sparse IDs test that diagnostics use the file's #identifier,
    // not OCCT's compact in-memory entity index.
    const int product = highestId + 101;
    const int formation = product + 1;
    const int definition = product + 2;
    const int pds = product + 3;
    const int extra = product + 4;
    std::ostringstream records;
    records << '#' << product << "=PRODUCT('Empty document product','Empty document product','',(#"
            << productContext << "));\n#" << formation << "=PRODUCT_DEFINITION_FORMATION('','',#"
            << product << ");\n#" << definition << "=PRODUCT_DEFINITION('design','',#" << formation
            << ",#" << definitionContext << ");\n#" << pds << "=PRODUCT_DEFINITION_SHAPE('','',#"
            << definition << ");\n";
    switch (relation) {
    case ExtraProductRelation::IndependentEmpty:
        break;
    case ExtraProductRelation::ParentOfAssembly:
    case ExtraProductRelation::ChildOfAssembly:
        records << '#' << extra << "=NEXT_ASSEMBLY_USAGE_OCCURRENCE('extra','', '',#"
                << (relation == ExtraProductRelation::ParentOfAssembly ? definition : rootId)
                << ",#" << (relation == ExtraProductRelation::ParentOfAssembly ? rootId : definition)
                << ",$);\n";
        break;
    case ExtraProductRelation::DirectGeometry:
        records << '#' << extra << "=SHAPE_DEFINITION_REPRESENTATION(#" << pds << ",#"
                << geometryRepresentation << ");\n";
        break;
    case ExtraProductRelation::ShapeAspect:
        records << '#' << extra << "=SHAPE_ASPECT('Ambiguous extra geometry','',#" << pds << ",.T.);\n";
        break;
    case ExtraProductRelation::IndirectRepresentation:
        records << '#' << extra << "=PROPERTY_DEFINITION('Indirect extra geometry','',#" << definition
                << ");\n#" << extra + 1 << "=PROPERTY_DEFINITION_REPRESENTATION(#" << extra << ",#"
                << geometryRepresentation << ");\n";
        break;
    case ExtraProductRelation::OtherProductRelationship:
        records << '#' << extra << "=PRODUCT_DEFINITION_RELATIONSHIP('extra','', '',#" << definition
                << ",#" << rootId << ");\n";
        break;
    }

    std::ifstream input(source, std::ios::binary);
    if (!input)
        throw std::runtime_error("Cannot read extra-product fixture source");
    std::string text{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    input.close();
    const auto endData = text.rfind("ENDSEC;");
    if (endData == std::string::npos)
        throw std::runtime_error("Extra-product fixture has no STEP DATA section end");
    const auto beginData = text.find("DATA;");
    if (beforeOriginalRecords && beginData == std::string::npos)
        throw std::runtime_error("Extra-product fixture has no STEP DATA section start");
    text.insert(beforeOriginalRecords ? beginData + 5 : endData, '\n' + records.str());
    std::ofstream result(output, std::ios::binary | std::ios::trunc);
    result.write(text.data(), std::streamsize(text.size()));
    if (!result)
        throw std::runtime_error("Cannot write extra-product STEP fixture");
    return {definition, pds, relation == ExtraProductRelation::IndependentEmpty ? 0 : extra};
}

} // namespace Mayo::Tests
