/****************************************************************************
** Copyright (c) 2016, Fougue SAS <https://www.fougue.pro>
** SPDX-License-Identifier: BSD-2-Clause
****************************************************************************/

#pragma once

#include "document_ptr.h"
#include "filepath.h"
#include "io_format.h"
#include "messenger_client.h"
#include "messenger.h"

#include <TopLoc_Location.hxx>
#include <TopoDS_Shape.hxx>
#include <gsl/span>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <utility>
#include <vector>

namespace Mayo {

class PropertyGroup;
class TaskProgress;

namespace IO {

// Abstract base class for readers
// Provides services for reading files in two steps:
//     - parse input file into memory(service Reader::readFile())
//     - convert data in memory into Document object(service Reader::transfer())
class Reader : public MessengerClient {
public:
    // A completed product emitted while other products are still being converted.
    // The shape is a deep geometry/topology copy, owned exclusively by the callback;
    // it contains no labels or mutable topology shared with the import document.
    // World occurrence = shape.Moved(instances[i]), including shape.Location().
    struct PartialShape {
        TopoDS_Shape shape;
        std::vector<TopLoc_Location> instances;
        std::uint64_t productId = 0;
        std::size_t completedProducts = 0;
        std::size_t totalProducts = 0;
    };
    // Called on the importing thread between product conversions. Returning false
    // cancels the transfer. Readers without partial conversion support ignore it.
    using PartialShapeCallback = std::function<bool(PartialShape&&)>;
    // Reports accepted product count before conversion, then completed products
    // immediately after geometry conversion, before making any preview copy.
    using GeometryProgressCallback = std::function<void(std::size_t completed, std::size_t total)>;
    // Synchronous transfer diagnostics bypass the normal collected import
    // messages, so a fallback is observable before a long conversion starts.
    using TransferDiagnosticCallback = std::function<void(MessageType, std::string_view)>;

    virtual ~Reader() = default;

    // Reads file at path 'fp' into memory using indicator to report progress
    // Returns 'true' on success
    virtual bool readFile(const FilePath& fp, TaskProgress* progress) = 0;

    // Converts data read during readFile() step into document 'doc' using indicator to report progress
    // Returns the list of entities added to document 'doc'
    virtual NCollection_Sequence<TDF_Label> transfer(DocumentPtr doc, TaskProgress* progress) = 0;

    // Apply properties contain in 'group' to the reader's parameter values(known in reader sub-class)
    virtual void applyProperties(const PropertyGroup* group) = 0;

    // Conservative opt-in for persistent previews: true only when no external file can
    // affect this import. Queried after transfer, when all references have been resolved.
    virtual bool isSelfContained() const { return false; }

    void setPartialShapeCallback(PartialShapeCallback fn) { m_partialShapeCallback = std::move(fn); }
    void setGeometryProgressCallback(GeometryProgressCallback fn) { m_geometryProgressCallback = std::move(fn); }
    void setTransferDiagnosticCallback(TransferDiagnosticCallback fn) { m_transferDiagnosticCallback = std::move(fn); }

protected:
    const PartialShapeCallback& partialShapeCallback() const { return m_partialShapeCallback; }
    const GeometryProgressCallback& geometryProgressCallback() const { return m_geometryProgressCallback; }
    void emitTransferDiagnostic(MessageType type, std::string_view text) const {
        if (m_transferDiagnosticCallback)
            m_transferDiagnosticCallback(type, text);
        else
            this->messenger()->emitMessage(type, text);
    }

private:
    PartialShapeCallback m_partialShapeCallback;
    GeometryProgressCallback m_geometryProgressCallback;
    TransferDiagnosticCallback m_transferDiagnosticCallback;
};

// Abstract base class for all reader factories
class FactoryReader {
public:
    virtual ~FactoryReader() = default;

    // Returns supported formats, ie the formats this factory can create readers for
    virtual gsl::span<const Format> formats() const = 0;

    // Creates and returns a Reader object that matches the given format, or nullptr if no matching reader is found
    virtual std::unique_ptr<Reader> create(Format format) const = 0;

    // Creates and returns properties that match the given format. Those properties is a generic
    // way to change parameter values of a Reader object corresponding to format(see also Reader::applyProperties())
    virtual std::unique_ptr<PropertyGroup> createProperties(Format format, PropertyGroup* parentGroup) const = 0;
};

} // namespace IO
} // namespace Mayo
