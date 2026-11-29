/****************************************************************************
** Copyright (c) 2016, Fougue SAS <https://www.fougue.pro>
** SPDX-License-Identifier: BSD-2-Clause
****************************************************************************/

#include "test_io.h"

#include "../src/base/application.h"
#include "../src/base/brep_utils.h"
#include "../src/base/caf_utils.h"
#include "../src/base/message_collecter.h"
#include "../src/base/io_system.h"
#include "../src/base/meta_enum.h"
#include "../src/base/occ_static_variables_rollback.h"
#include "../src/base/string_conv.h"
#include "../src/base/task_manager.h"
#include "../src/base/task_progress.h"
#include "../src/io_occ/io_occ_step.h"
#include "signal_emit_spy.h"

#include <QtTest/QtTest>
#include <QtCore/QRegularExpression>
#include <QtCore/QTemporaryDir>

#include <BRepGProp.hxx>
#include <BRepMesh_IncrementalMesh.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <BRep_Tool.hxx>
#include <GProp_GProps.hxx>
#include <Poly_Triangulation.hxx>
#include <TCollection_HAsciiString.hxx>
#include <TDF_ChildIterator.hxx>
#include <TDF_Tool.hxx>
#include <TDataStd_Name.hxx>
#include <TColStd_SequenceOfHAsciiString.hxx>
#include <TopExp_Explorer.hxx>
#include <TopoDS.hxx>
#include <XCAFDoc_Volume.hxx>
#include <gp_Ax1.hxx>

#include <fmt/format.h>
#include <gsl/util>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <string>

namespace Mayo { namespace {
enum class ThrowLocation;
enum class ExceptionType;
}}

// Needed for Q_FECTH()
Q_DECLARE_METATYPE(Mayo::IO::Format)
Q_DECLARE_METATYPE(std::string)
Q_DECLARE_METATYPE(Mayo::ThrowLocation)
Q_DECLARE_METATYPE(Mayo::ExceptionType)

namespace Mayo {

namespace {

struct OtherException {};

enum class ThrowLocation {
    Reader_readFile, Reader_transfer, Writer_writeFile, Writer_transfer
};

enum class ExceptionType {
    Std, Occt, Other
};

const char* exceptionMsg(ThrowLocation throwLocation)
{
    switch (throwLocation) {
    case ThrowLocation::Reader_transfer:  return "Exception in Reader::transfer()";
    case ThrowLocation::Reader_readFile:  return "Exception in Reader::readFile()";
    case ThrowLocation::Writer_transfer:  return "Exception in Writer::transfer()";
    case ThrowLocation::Writer_writeFile: return "Exception in Writer::writeFile()";
    }
    return "";
}

class ThrowingBase {
public:
    ThrowingBase(ThrowLocation throwLocation, ExceptionType exceptionType)
        : m_throwLocation(throwLocation), m_exceptionType(exceptionType)
    { }

protected:
    template<typename ReturnValueType>
    ReturnValueType throwExceptionIfLocation(ThrowLocation location, ReturnValueType retValue) const
    {
        if (location == m_throwLocation) {
            switch (m_exceptionType) {
            case ExceptionType::Std:   throw std::runtime_error(exceptionMsg(m_throwLocation));
            case ExceptionType::Occt:  throw Standard_Failure(exceptionMsg(m_throwLocation));
            case ExceptionType::Other: throw OtherException{};
            }
        }

        return retValue;
    }

private:
    ThrowLocation m_throwLocation;
    ExceptionType m_exceptionType;
};

template<typename ThrowingClassType>
class ThrowingFactoryBase {
public:
    ThrowingFactoryBase(IO::Format format, ThrowLocation throwLocation, ExceptionType exceptionType)
        : m_format(format), m_throwLocation(throwLocation), m_exceptionType(exceptionType)
    { }

protected:
    gsl::span<const IO::Format> base_formats() const {
        return gsl::span<const IO::Format>(&m_format, 1);
    }

    std::unique_ptr<ThrowingClassType> base_create(IO::Format format) const {
        if (format == m_format)
            return std::make_unique<ThrowingClassType>(m_throwLocation, m_exceptionType);
        return {};
    }

private:
    IO::Format m_format;
    ThrowLocation m_throwLocation;
    ExceptionType m_exceptionType;
};

class ThrowingReader : public ThrowingBase, public IO::Reader {
public:
    using ThrowingBase::ThrowingBase;

    bool readFile(const FilePath&, TaskProgress*) override {
        return throwExceptionIfLocation(ThrowLocation::Reader_readFile, true);
    }

    NCollection_Sequence<TDF_Label> transfer(DocumentPtr, TaskProgress*) override {
        return throwExceptionIfLocation(ThrowLocation::Reader_transfer, NCollection_Sequence<TDF_Label>{});
    }

    void applyProperties(const PropertyGroup*) override {
    }
};

class ThrowingWriter : public ThrowingBase, public IO::Writer {
public:
    using ThrowingBase::ThrowingBase;

    bool transfer(gsl::span<const ApplicationItem>, TaskProgress*) override {
        return throwExceptionIfLocation(ThrowLocation::Writer_transfer, true);
    }

    bool writeFile(const FilePath&, TaskProgress*) override {
        return throwExceptionIfLocation(ThrowLocation::Writer_writeFile, true);
    }

    void applyProperties(const PropertyGroup*) override {
    }
};

class ThrowingFactoryReader : public ThrowingFactoryBase<ThrowingReader>, public IO::FactoryReader {
public:
    using ThrowingFactoryBase<ThrowingReader>::ThrowingFactoryBase;
    gsl::span<const IO::Format> formats() const override { return base_formats(); }
    std::unique_ptr<IO::Reader> create(IO::Format format) const override { return base_create(format); }
    std::unique_ptr<PropertyGroup> createProperties(IO::Format, PropertyGroup*) const override { return {}; }
};

class ThrowingFactoryWriter : public ThrowingFactoryBase<ThrowingWriter>, public IO::FactoryWriter {
public:
    using ThrowingFactoryBase<ThrowingWriter>::ThrowingFactoryBase;
    gsl::span<const IO::Format> formats() const override { return base_formats(); }
    std::unique_ptr<IO::Writer> create(IO::Format format) const override { return base_create(format); }
    std::unique_ptr<PropertyGroup> createProperties(IO::Format, PropertyGroup*) const override {return {}; }
};

const std::string& staticStringStore(std::string_view str)
{
    static std::vector<std::string> strStore;
    strStore.push_back(std::string{str});
    return strStore.back();
}

// Reads in a multi-file import run concurrently. Keep the lifetime observations
// synchronized, and make assertions only on the importing/test thread.
class ReaderLifetimeLog {
public:
    void record(std::string action, std::string file = {}) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_events.emplace_back(std::move(action), std::move(file));
    }

    int count(std::string_view action) const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return int(std::count_if(m_events.begin(), m_events.end(),
            [&](const auto& event) { return event.first == action; }));
    }

    bool has(std::string_view action, std::string_view file) const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return std::any_of(m_events.begin(), m_events.end(),
            [&](const auto& event) { return event.first == action && event.second == file; });
    }

private:
    mutable std::mutex m_mutex;
    std::vector<std::pair<std::string, std::string>> m_events;
};

class LifetimeReader : public IO::Reader {
public:
    explicit LifetimeReader(const std::shared_ptr<ReaderLifetimeLog>& log) : m_log(log) {}
    ~LifetimeReader() override {
        if (m_reading.load())
            m_log->record("destroyed-during-read", m_file);
        m_log->record("destroyed", m_file);
    }

    bool readFile(const FilePath& file, TaskProgress*) override {
        m_file = file.filename().string();
        m_reading.store(true);
        m_log->record("read", m_file);
        auto finished = gsl::finally([&] {
            m_reading.store(false);
            m_log->record("read-finished", m_file);
        });
        return m_file.find("read-failure") == std::string::npos;
    }

    NCollection_Sequence<TDF_Label> transfer(DocumentPtr doc, TaskProgress*) override {
        m_log->record("transfer", m_file);
        if (m_file.find("transfer-failure") != std::string::npos)
            throw std::runtime_error("synthetic reader transfer failure");
        const TDF_Label label = doc->newEntityShapeLabel();
        TDataStd_Name::Set(label, m_file.c_str());
        NCollection_Sequence<TDF_Label> result;
        result.Append(label);
        if (m_file.find("postprocess-cancel") != std::string::npos) {
            const TDF_Label second = doc->newEntityShapeLabel();
            TDataStd_Name::Set(second, m_file.c_str());
            result.Append(second);
        }
        return result;
    }

    void applyProperties(const PropertyGroup*) override {}
    bool isSelfContained() const override { return true; }
    const std::string& file() const { return m_file; }

private:
    std::shared_ptr<ReaderLifetimeLog> m_log;
    std::string m_file;
    std::atomic<bool> m_reading{false};
};

class LifetimeFactoryReader : public IO::FactoryReader {
public:
    LifetimeFactoryReader(IO::Format format, const std::shared_ptr<ReaderLifetimeLog>& log)
        : m_format(format), m_log(log) {}
    gsl::span<const IO::Format> formats() const override { return { &m_format, 1 }; }
    std::unique_ptr<IO::Reader> create(IO::Format format) const override {
        if (format == m_format)
            return std::make_unique<LifetimeReader>(m_log);
        return {};
    }
    std::unique_ptr<PropertyGroup> createProperties(IO::Format, PropertyGroup*) const override { return {}; }

private:
    IO::Format m_format;
    std::shared_ptr<ReaderLifetimeLog> m_log;
};

class ObservedStepReader : public IO::OccStepReader {
public:
    explicit ObservedStepReader(const std::shared_ptr<ReaderLifetimeLog>& log) : m_log(log) {}
    ~ObservedStepReader() override { m_log->record("destroyed"); }

private:
    std::shared_ptr<ReaderLifetimeLog> m_log;
};

class ObservedStepFactoryReader : public IO::FactoryReader {
public:
    explicit ObservedStepFactoryReader(const std::shared_ptr<ReaderLifetimeLog>& log) : m_log(log) {}
    gsl::span<const IO::Format> formats() const override { return { &m_format, 1 }; }
    std::unique_ptr<IO::Reader> create(IO::Format format) const override {
        if (format == m_format)
            return std::make_unique<ObservedStepReader>(m_log);
        return {};
    }
    std::unique_ptr<PropertyGroup> createProperties(IO::Format, PropertyGroup*) const override { return {}; }

private:
    const IO::Format m_format = IO::Format_STEP;
    std::shared_ptr<ReaderLifetimeLog> m_log;
};

// A plain-value snapshot must not retain a source reader or its transfer binders.
// Include every shape label, subshape color, occurrence reference and placement.
std::string stepDocumentAttributes(const DocumentPtr& doc)
{
    std::ostringstream stream;
    stream << std::setprecision(17);
    for (TDF_ChildIterator it(doc->Main(), true); it.More(); it.Next()) {
        const TDF_Label& label = it.Value();
        TCollection_AsciiString entry;
        TDF_Tool::Entry(label, entry);
        stream << '[' << entry.ToCString() << ':' << to_stdString(CafUtils::labelAttrStdName(label));
        stream << ':' << XCaf::isShapeAssembly(label) << XCaf::isShapeReference(label)
               << XCaf::isShapeSimple(label) << XCaf::isShapeSub(label);
        if (XCaf::isShapeReference(label)) {
            TDF_Tool::Entry(XCaf::shapeReferred(label), entry);
            stream << ':' << entry.ToCString();
            const gp_Trsf trsf = XCaf::shapeReferenceLocation(label).Transformation();
            for (int row = 1; row <= 3; ++row) {
                for (int column = 1; column <= 4; ++column)
                    stream << ',' << trsf.Value(row, column);
            }
        }
        for (const auto type : {XCAFDoc_ColorGen, XCAFDoc_ColorSurf, XCAFDoc_ColorCurv}) {
            Quantity_Color color;
            const bool hasColor = doc->xcaf().colorTool()->GetColor(label, type, color);
            stream << ':' << hasColor;
            if (hasColor)
                stream << ',' << color.Red() << ',' << color.Green() << ',' << color.Blue();
        }
        for (const auto& layer : doc->xcaf().layers(label))
            stream << ":layer=" << to_stdString(doc->xcaf().layerName(layer));
        const auto material = XCaf::shapeMaterial(label);
        if (!material.IsNull()) {
            stream << ":material=" << material->GetName()->ToCString()
                   << ',' << XCaf::shapeMaterialDensity(material).value();
        }
        const auto validation = XCaf::validationProperties(label);
        if (validation.hasVolume)
            stream << ":volume=" << validation.volume.value();
        TColStd_SequenceOfHAsciiString externalRefs;
        XCAFDoc_ShapeTool::GetExternRefs(label, externalRefs);
        for (const auto& ref : externalRefs)
            stream << ":external=" << ref->ToCString();
        stream << ']';
    }
    return stream.str();
}

} // namespace

void TestIO::System_probeFormat_test()
{
    QFETCH(std::string, strFilePath);
    QFETCH(IO::Format, expectedPartFormat);

    QCOMPARE(m_ioSystem->probeFormat(strFilePath), expectedPartFormat);
}

void TestIO::System_probeFormat_test_data()
{
    QTest::addColumn<std::string>("strFilePath");
    QTest::addColumn<IO::Format>("expectedPartFormat");

    using namespace std::string_literals;
    QTest::newRow("cube.step") << "tests/inputs/cube.step"s << IO::Format_STEP;
    QTest::newRow("cube.iges") << "tests/inputs/cube.iges"s << IO::Format_IGES;
    QTest::newRow("cube.brep") << "tests/inputs/cube.brep"s << IO::Format_OCCBREP;
    QTest::newRow("bezier_curve.brep") << "tests/inputs/mayo_bezier_curve.brep"s << IO::Format_OCCBREP;
    QTest::newRow("cube.stla") << "tests/inputs/cube.stla"s << IO::Format_STL;
    QTest::newRow("cube.stlb") << "tests/inputs/cube.stlb"s << IO::Format_STL;
    QTest::newRow("cube.obj") << "tests/inputs/cube.obj"s << IO::Format_OBJ;
    QTest::newRow("cube.ply") << "tests/inputs/cube.ply"s << IO::Format_PLY;
    QTest::newRow("cube.off") << "tests/inputs/cube.off"s << IO::Format_OFF;
    QTest::newRow("cube.wrl") << "tests/inputs/cube.wrl"s << IO::Format_VRML;
    QTest::newRow("minimal.ifc") << "tests/inputs/minimal.ifc"s << IO::Format_IFC;
}

void TestIO::System_probeFormatDirect_test()
{
    char fileSample[1024];
    IO::System::FormatProbeInput input;

    auto fnSetProbeInput = [&](const FilePath& fp) {
        std::memset(fileSample, 0, std::size(fileSample));
        std::ifstream ifstr;
        ifstr.open(fp, std::ios::in | std::ios::binary);
        ifstr.read(fileSample, std::size(fileSample));

        input.filepath = fp;
        input.contentsBegin = std::string_view(fileSample, ifstr.gcount());
        input.hintFullSize = filepathFileSize(fp);
    };

    fnSetProbeInput("tests/inputs/cube.step");
    QCOMPARE(IO::probeFormat_STEP(input), IO::Format_STEP);

    fnSetProbeInput("tests/inputs/cube.iges");
    QCOMPARE(IO::probeFormat_IGES(input), IO::Format_IGES);

    fnSetProbeInput("tests/inputs/cube.brep");
    QCOMPARE(IO::probeFormat_OCCBREP(input), IO::Format_OCCBREP);

    fnSetProbeInput("tests/inputs/cube.stla");
    QCOMPARE(IO::probeFormat_STL(input), IO::Format_STL);

    fnSetProbeInput("tests/inputs/cube.stlb");
    QCOMPARE(IO::probeFormat_STL(input), IO::Format_STL);

    fnSetProbeInput("tests/inputs/cube.obj");
    QCOMPARE(IO::probeFormat_OBJ(input), IO::Format_OBJ);

    fnSetProbeInput("tests/inputs/cube.ply");
    QCOMPARE(IO::probeFormat_PLY(input), IO::Format_PLY);

    fnSetProbeInput("tests/inputs/cube.off");
    QCOMPARE(IO::probeFormat_OFF(input), IO::Format_OFF);

    fnSetProbeInput("tests/inputs/minimal.ifc");
    QCOMPARE(IO::probeFormat_IFC(input), IO::Format_IFC);
}

void TestIO::System_importInDocument_catchVrmlReaderSendFail_test()
{
#if OCC_VERSION_HEX >= 0x070700
    // VRML reader available starting from Opencascade >= 7.7.0
    // Relates to GitHub #268 and #269
    auto app = makeOccHandle<Application>();
    DocumentPtr doc = app->newDocument();
    MessageCollecter msgCollect;
    msgCollect.only(MessageType::Error);
    const bool okImport = m_ioSystem->importInDocument(
        IO::System::ArgsImport()
        .setTargetDocument(doc)
        .setFilepath("tests/inputs/#268_ambient-intensity-outofrange.wrl")
        .setMessenger(&msgCollect)
    );
    QVERIFY(!okImport);
    QCOMPARE(msgCollect.messageCount(MessageType::Error), 1);
    // Should be message "Error in VrmlAPI_CafReader: IrrelevantNumberoccurred at line (...)"
    QVERIFY(msgCollect.messages()[0].text.find("VrmlAPI_CafReader") != std::string::npos);
#endif
}

void TestIO::System_importInDocumentReaderException_test()
{
    QFETCH(ThrowLocation, throwLocation);
    QFETCH(ExceptionType, exceptionType);

    IO::System ioSystem;
    IO::addPredefinedFormatProbes(&ioSystem);
    ioSystem.addFactoryReader(
        std::make_unique<ThrowingFactoryReader>(IO::Format::Format_OCCBREP, throwLocation, exceptionType)
    );

    auto app = makeOccHandle<Application>();
    MessageCollecter msgCollect;
    msgCollect.only(MessageType::Error);

    bool importOk = false;
    try {
        importOk = ioSystem.importInDocument(
            IO::System::ArgsImport()
            .setTargetDocument(app->newDocument())
            .setFilepath("test.brep")
            .setMessenger(&msgCollect)
        );
    }
    catch (...) {
        QFAIL("IO::System::importInDocument() must not throw");
    }

    QVERIFY(!importOk);
    QCOMPARE(msgCollect.messageCount(MessageType::Error), 1);
    if (exceptionType != ExceptionType::Other)
        QVERIFY(msgCollect.messages()[0].text.find(exceptionMsg(throwLocation)) != std::string::npos);
}

void TestIO::System_importInDocumentReaderException_test_data()
{
    QTest::addColumn<ThrowLocation>("throwLocation");
    QTest::addColumn<ExceptionType>("exceptionType");

    auto c_str = [](std::string_view lhs, std::string_view rhs) {
        return staticStringStore(std::string{lhs}.append(rhs)).c_str();
    };
    for (const auto& [value, name] : MetaEnum::entries<ExceptionType>()) {
        QTest::newRow(c_str("readFile_Exception", name)) << ThrowLocation::Reader_readFile << value;
        QTest::newRow(c_str("transfer_Exception", name)) << ThrowLocation::Reader_transfer << value;
    }
}

void TestIO::System_exportItemsWriterException_test()
{
    QFETCH(ThrowLocation, throwLocation);
    QFETCH(ExceptionType, exceptionType);

    IO::System ioSystem;
    IO::addPredefinedFormatProbes(&ioSystem);
    ioSystem.addFactoryWriter(
        std::make_unique<ThrowingFactoryWriter>(IO::Format::Format_OCCBREP, throwLocation, exceptionType)
    );

    auto app = makeOccHandle<Application>();
    MessageCollecter msgCollect;
    msgCollect.only(MessageType::Error);

    bool exportOk = false;
    try {
        exportOk = ioSystem.exportItems(
            IO::System::ArgsExport()
            .setTargetFile(FilePath{"test.brep"})
            .setTargetFormat(IO::Format::Format_OCCBREP)
            .setItem(ApplicationItem(app->newDocument()))
            .setMessenger(&msgCollect)
        );
    }
    catch (...) {
        QFAIL("IO::System::exportItems() must not throw");
    }

    QVERIFY(!exportOk);
    QCOMPARE(msgCollect.messageCount(MessageType::Error), 1);
    if (exceptionType != ExceptionType::Other)
        QVERIFY(msgCollect.messages()[0].text.find(exceptionMsg(throwLocation)) != std::string::npos);
}

void TestIO::System_exportItemsWriterException_test_data()
{
    QTest::addColumn<ThrowLocation>("throwLocation");
    QTest::addColumn<ExceptionType>("exceptionType");

    auto c_str = [](std::string_view lhs, std::string_view rhs) {
        return staticStringStore(std::string{lhs}.append(rhs)).c_str();
    };
    for (const auto& [value, name] : MetaEnum::entries<ExceptionType>()) {
        QTest::newRow(c_str("writeFile_Exception", name)) << ThrowLocation::Writer_writeFile << value;
        QTest::newRow(c_str("transfer_Exception", name)) << ThrowLocation::Writer_transfer << value;
    }
}

void TestIO::System_importInDocumentMultipleFilesReadFailure_test()
{
    const auto timestamp = std::chrono::steady_clock::now().time_since_epoch().count();
    FilePath invalidFilePath;
    std::ofstream invalidFile;

    for (int attempt = 0; attempt < 100 && !invalidFile.is_open(); ++attempt) {
        const std::string fileName = fmt::format("mayo-invalid-import-{}-{}.brep", timestamp, attempt);
        const FilePath candidate = std::filesystem::temp_directory_path() / fileName;
        if (filepathExists(candidate))
            continue;

        invalidFile.open(candidate, std::ios::binary | std::ios::out);
        if (invalidFile.is_open())
            invalidFilePath = candidate;
    }

    QVERIFY(invalidFile.is_open());
    auto cleanupTempFile = gsl::finally([&] {
        std::error_code ec;
        std::filesystem::remove(invalidFilePath, ec);
    });

    invalidFile << "This is not a BREP file";
    invalidFile.close();
    QVERIFY(invalidFile.good());

    auto app = makeOccHandle<Application>();
    DocumentPtr doc = app->newDocument();

    const FilePath filepaths[] = { invalidFilePath, "tests/inputs/face_trsf_scale_almost_1.stl" };
    const bool importOk = m_ioSystem->importInDocument(
        IO::System::ArgsImport().setTargetDocument(doc).setFilepaths(filepaths)
    );

    QVERIFY(!importOk);
    QVERIFY(doc->entityCount() > 0);
}

void TestIO::System_importDeferredPublication_test()
{
    const auto app = makeOccHandle<Application>();
    const auto doc = app->newDocument();
    NCollection_Sequence<TDF_Label> pending;
    std::vector<IO::System::ImportStage> stages;
    bool transferred = false;
    bool postProcessed = false;
    const bool ok = m_ioSystem->importInDocument(IO::System::ArgsImport()
        .setTargetDocument(doc).setFilepath("tests/inputs/cube.brep")
        .setStageFinished([&](IO::System::ImportStage stage, double ms) {
            QVERIFY(ms >= 0.);
            stages.push_back(stage);
        })
        .setTransferCompleted([&](const NCollection_Sequence<TDF_Label>& labels, const IO::Reader&) {
            QVERIFY(!labels.IsEmpty());
            QCOMPARE(doc->entityCount(), 0);
            transferred = true;
        })
        .setEntityPostProcessRequiredIf([](IO::Format) { return true; })
        .setEntityPostProcess([&](TDF_Label, TaskProgress*) {
            QVERIFY(transferred);
            QCOMPARE(doc->entityCount(), 0);
            postProcessed = true;
        })
        .setPublishEntities([&](const NCollection_Sequence<TDF_Label>& labels) {
            QVERIFY(postProcessed);
            QCOMPARE(doc->entityCount(), 0);
            pending = labels;
        }));
    QVERIFY(ok);
    QCOMPARE(doc->entityCount(), 0);
    QVERIFY(!pending.IsEmpty());
    const std::vector<IO::System::ImportStage> expected{
        IO::System::ImportStage::Read, IO::System::ImportStage::Transfer,
        IO::System::ImportStage::PostProcess, IO::System::ImportStage::Publish
    };
    QVERIFY(stages == expected);
    doc->addEntityTreeNodeSequence(pending);
    QCOMPARE(doc->entityCount(), pending.Length());
    app->closeDocument(doc);
}

void TestIO::System_importCancelBeforePublication_test()
{
    const auto app = makeOccHandle<Application>();
    const auto doc = app->newDocument();
    TaskManager tasks;
    bool ok = true;
    bool postProcessed = false;
    bool published = false;
    const TaskId task = tasks.newTask([&](TaskProgress* progress) {
        ok = m_ioSystem->importInDocument(IO::System::ArgsImport()
            .setTargetDocument(doc).setFilepath("tests/inputs/cube.brep")
            .setTaskProgress(progress)
            .setTransferCompleted([&](const NCollection_Sequence<TDF_Label>&, const IO::Reader&) {
                // exec() runs on the owning thread, so this safely requests cancellation
                // exactly between transfer and post-processing.
                tasks.requestAbort(progress->taskId());
            })
            .setEntityPostProcessRequiredIf([](IO::Format) { return true; })
            .setEntityPostProcess([&](TDF_Label, TaskProgress*) { postProcessed = true; })
            .setPublishEntities([&](const NCollection_Sequence<TDF_Label>&) { published = true; }));
    });
    tasks.exec(task);
    QVERIFY(!ok);
    QVERIFY(!postProcessed);
    QVERIFY(!published);
    QCOMPARE(doc->entityCount(), 0);
    app->closeDocument(doc);
}

void TestIO::System_importPostProcessFailure_test()
{
    const auto app = makeOccHandle<Application>();
    const auto doc = app->newDocument();
    bool published = false;
    MessageCollecter messages;
    const bool ok = m_ioSystem->importInDocument(IO::System::ArgsImport()
        .setTargetDocument(doc).setFilepath("tests/inputs/cube.brep").setMessenger(&messages)
        .setEntityPostProcessRequiredIf([](IO::Format) { return true; })
        .setEntityPostProcess([](TDF_Label, TaskProgress*) {
            throw std::runtime_error("synthetic post-process failure");
        })
        .setPublishEntities([&](const NCollection_Sequence<TDF_Label>&) { published = true; }));
    QVERIFY(!ok);
    QVERIFY(!published);
    QCOMPARE(doc->entityCount(), 0);
    QVERIFY(messages.asString("\n", MessageType::Error).find("synthetic post-process failure") != std::string::npos);
    app->closeDocument(doc);
}

void TestIO::System_importReaderLifetime_test_data()
{
    QTest::addColumn<int>("scenario");
    QTest::addColumn<bool>("multipleFiles");
    QTest::addColumn<bool>("stepFormat");
    for (const bool multiple : {false, true}) {
        const char* prefix = multiple ? "multi" : "single";
        for (int scenario : {0, 1, 2, 3, 4, 6}) {
            const char* cases[] = {"success", "read-failure", "transfer-failure", "cancel-callback",
                                  "throw-callback", "cancel-before-transfer", "cancel-postprocess"};
            const std::string name = fmt::format("{}-step-{}", prefix, cases[scenario]);
            QTest::newRow(name.c_str()) << scenario << multiple << true;
        }
        const std::string name = fmt::format("{}-other-format-keeps-lifetime", prefix);
        QTest::newRow(name.c_str()) << 0 << multiple << false;
    }
    QTest::newRow("single-step-cancel-before-transfer") << 5 << false << true;
}

void TestIO::System_importReaderLifetime_test()
{
    QFETCH(int, scenario);
    QFETCH(bool, multipleFiles);
    QFETCH(bool, stepFormat);
    const auto log = std::make_shared<ReaderLifetimeLog>();
    const IO::Format format = stepFormat ? IO::Format_STEP : IO::Format_OCCBREP;
    const char* extension = stepFormat ? ".step" : ".brep";
    IO::System io;
    io.addFactoryReader(std::make_unique<LifetimeFactoryReader>(format, log));
    std::vector<FilePath> files;
    const char* first = scenario == 1 ? "read-failure" : scenario == 2 ? "transfer-failure"
            : scenario == 6 ? "postprocess-cancel" : "first";
    files.emplace_back(std::string(first) + extension);
    if (multipleFiles) {
        files.emplace_back(std::string(scenario == 6 ? "postprocess-cancel-second" : "second") + extension);
        files.emplace_back(std::string(scenario == 6 ? "postprocess-cancel-third" : "third") + extension);
    }

    const auto app = makeOccHandle<Application>();
    const auto doc = app->newDocument();
    auto closeDocument = gsl::finally([&] { app->closeDocument(doc); });
    MessageCollecter messages;
    TaskManager tasks;
    bool imported = false;
    bool callbackThrew = false;
    int transferStages = 0;
    int completed = 0;
    int postProcessed = 0;
    int published = 0;
    const TaskId task = tasks.newTask([&](TaskProgress* progress) {
        try {
            imported = io.importInDocument(IO::System::ArgsImport()
                .setTargetDocument(doc).setFilepaths(files).setMessenger(&messages).setTaskProgress(progress)
                .setStageFinished([&](IO::System::ImportStage stage, double) {
                    if (stage == IO::System::ImportStage::Read && scenario == 5) {
                        // This data row is single-file, so Read runs on this
                        // TaskManager's owning thread, not a child read worker.
                        tasks.requestAbort(progress->taskId());
                    }
                    if (stage == IO::System::ImportStage::Transfer) {
                        ++transferStages;
                        if (stepFormat)
                            QVERIFY(log->count("destroyed") >= transferStages);
                        else
                            QCOMPARE(log->count("destroyed"), 0);
                    }
                })
                .setTransferCompleted([&](const NCollection_Sequence<TDF_Label>& labels, const IO::Reader& reader) {
                    const auto* observed = dynamic_cast<const LifetimeReader*>(&reader);
                    QVERIFY(observed != nullptr);
                    QVERIFY(!log->has("destroyed", observed->file()));
                    QVERIFY(reader.isSelfContained());
                    QCOMPARE(labels.Length(), scenario == 6 ? 2 : 1);
                    ++completed;
                    if (scenario == 3)
                        tasks.requestAbort(progress->taskId());
                    if (scenario == 4)
                        throw std::runtime_error("synthetic completion callback failure");
                })
                .setEntityPostProcessRequiredIf([](IO::Format) { return true; })
                .setEntityPostProcess([&](TDF_Label label, TaskProgress*) {
                    const std::string file = to_stdString(CafUtils::labelAttrStdName(label));
                    QCOMPARE(log->has("destroyed", file), stepFormat);
                    ++postProcessed;
                    if (scenario == 6)
                        tasks.requestAbort(progress->taskId());
                })
                .setPublishEntities([&](const NCollection_Sequence<TDF_Label>& labels) {
                    QCOMPARE(labels.Length(), 1);
                    const std::string file = to_stdString(CafUtils::labelAttrStdName(labels.First()));
                    QCOMPARE(log->has("destroyed", file), stepFormat);
                    ++published;
                }));
        }
        catch (const std::runtime_error& error) {
            callbackThrew = true;
            QCOMPARE(std::string(error.what()), std::string("synthetic completion callback failure"));
        }
    });
    tasks.exec(task);

    QCOMPARE(imported, scenario == 0);
    QCOMPARE(callbackThrew, scenario == 4);
    QCOMPARE(log->count("read"), int(files.size()));
    QCOMPARE(log->count("read-finished"), int(files.size()));
    QCOMPARE(log->count("destroyed"), int(files.size()));
    QCOMPARE(log->count("destroyed-during-read"), 0);
    for (const FilePath& file : files)
        QVERIFY(log->has("destroyed", file.filename().string()));
    const int expectedCompleted = scenario == 5 ? 0 : (scenario >= 3) ? 1
            : int(files.size()) - (scenario == 1 || scenario == 2 ? 1 : 0);
    QCOMPARE(completed, expectedCompleted);
    QCOMPARE(postProcessed, scenario == 6 ? 1 : scenario >= 3 ? 0 : expectedCompleted);
    QCOMPARE(published, scenario == 6 ? 0 : postProcessed);
    QCOMPARE(transferStages, scenario >= 3 && scenario != 5 ? 1 : int(files.size()));
}

void TestIO::System_importStepReaderReleased_test_data()
{
    QTest::addColumn<bool>("externalFiles");
    QTest::addColumn<bool>("partialPreview");
    QTest::addColumn<bool>("richProperties");
    QTest::newRow("ordinary-self-contained") << false << false << true;
    QTest::newRow("progressive-self-contained") << false << true << false;
    QTest::newRow("progressive-rich-properties") << false << true << true;
    QTest::newRow("ordinary-external-dependency") << true << false << true;
    QTest::newRow("progressive-external-fallback") << true << true << true;
}

void TestIO::System_importStepReaderReleased_test()
{
#if OCC_VERSION_HEX < 0x070800
    QSKIP("Progressive STEP fixtures require OCCT 7.8 or later");
#else
    QFETCH(bool, externalFiles);
    QFETCH(bool, partialPreview);
    QFETCH(bool, richProperties);
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const FilePath path = directory.filePath("reader-lifetime.step").toStdString();
    const std::string externalPrefix = directory.filePath("lifetime-component-").toStdString();
    const auto app = makeOccHandle<Application>();
    const auto fixture = app->newDocument();
    const auto doc = app->newDocument();
    auto closeDocuments = gsl::finally([&] {
        app->closeDocument(doc);
        app->closeDocument(fixture);
    });
    {
        const auto shapes = fixture->xcaf().shapeTool();
        const auto colors = fixture->xcaf().colorTool();
        const TopoDS_Shape box = BRepPrimAPI_MakeBox(7., 11., 17.);
        const TDF_Label part = shapes->AddShape(box, false);
        TDataStd_Name::Set(part, "Persistent colored part");
        colors->SetColor(part, Quantity_NOC_RED, XCAFDoc_ColorSurf);
        const TDF_Label face = shapes->AddSubShape(part, TopExp_Explorer(box, TopAbs_FACE).Current());
        QVERIFY(!face.IsNull());
        colors->SetColor(face, Quantity_NOC_YELLOW, XCAFDoc_ColorSurf);
        fixture->xcaf().layerTool()->SetLayer(part, TCollection_ExtendedString("Persistent layer"));
        if (richProperties) {
            fixture->xcaf().materialTool()->SetMaterial(part,
                new TCollection_HAsciiString("Persistent material"), new TCollection_HAsciiString("Test fixture"),
                7.8, new TCollection_HAsciiString("density"), new TCollection_HAsciiString("g/cm^3"));
            XCAFDoc_Volume::Set(part, 7. * 11. * 17.);
        }
        const TDF_Label assembly = shapes->AddShape(BRepUtils::makeEmptyCompound(), false);
        TDataStd_Name::Set(assembly, "Reader lifetime assembly");
        for (int i = 0; i != 3; ++i) {
            gp_Trsf placement;
            placement.SetRotation(gp_Ax1(gp_Pnt(), gp_Dir(0., 0., 1.)), .37 * i);
            placement.SetTranslationPart(gp_Vec(40. * i, 15. * i, -3. * i));
            const TDF_Label component = shapes->AddComponent(assembly, part, TopLoc_Location(placement));
            const std::string name = "Repeated occurrence " + std::to_string(i);
            TDataStd_Name::Set(component, name.c_str());
            if (i == 2)
                colors->SetColor(component, Quantity_NOC_ORANGE, XCAFDoc_ColorSurf);
        }
        // A second distinct product is required by the conservative partial
        // conversion plan; repeated placements alone are not separate products.
        const TDF_Label secondPart = shapes->AddShape(BRepPrimAPI_MakeBox(2., 3., 5.), false);
        TDataStd_Name::Set(secondPart, "Second distinct product");
        colors->SetColor(secondPart, Quantity_NOC_BLUE1, XCAFDoc_ColorSurf);
        gp_Trsf secondPlacement;
        secondPlacement.SetTranslation(gp_Vec(-20., 10., 2.));
        shapes->AddComponent(assembly, secondPart, TopLoc_Location(secondPlacement));
        shapes->UpdateAssemblies();
        STEPCAFControl_Writer writer;
        IO::OccStaticVariablesRollback variables;
        variables.change("write.step.schema", "AP214IS");
        variables.change("write.step.unit", "MM");
        writer.SetColorMode(true);
        writer.SetNameMode(true);
        writer.SetLayerMode(true);
        writer.SetPropsMode(richProperties);
        writer.SetMaterialMode(richProperties);
        QVERIFY(writer.Transfer(fixture, STEPControl_AsIs, externalFiles ? externalPrefix.c_str() : nullptr));
        QCOMPARE(writer.Write(path.string().c_str()), IFSelect_RetDone);
    }

    const auto log = std::make_shared<ReaderLifetimeLog>();
    IO::System io;
    io.addFactoryReader(std::make_unique<ObservedStepFactoryReader>(log));
    std::string attributes;
    NCollection_Sequence<TDF_Label> transferredLabels;
    std::vector<IO::Reader::PartialShape> previews;
    std::string diagnostics;
    bool postProcessed = false;
    bool selfContained = false;
    IO::Reader::PartialShapeCallback previewCallback;
    if (partialPreview) {
        previewCallback = [&](IO::Reader::PartialShape&& part) {
            previews.push_back(std::move(part));
            return true;
        };
    }
    const bool imported = io.importInDocument(IO::System::ArgsImport()
        .setTargetDocument(doc).setFilepath(path).setPartialShape(std::move(previewCallback))
        .setTransferDiagnostic([&](MessageType, std::string_view message) {
            diagnostics.append(message).append("\n");
        })
        .setTransferCompleted([&](const NCollection_Sequence<TDF_Label>& labels, const IO::Reader& reader) {
            QCOMPARE(log->count("destroyed"), 0);
            selfContained = reader.isSelfContained();
            QCOMPARE(selfContained, !externalFiles);
            QCOMPARE(labels.Length(), 1);
            transferredLabels = labels;
            const auto components = XCaf::shapeComponents(labels.First());
            QCOMPARE(components.Length(), 4);
            const TDF_Label part = XCaf::shapeReferred(components.First());
            QVERIFY(!part.IsNull());
            for (int i = 1; i <= 3; ++i) {
                const auto& component = components.Value(i);
                QVERIFY(XCaf::isShapeReference(component));
                QVERIFY(XCaf::shapeReferred(component) == part);
            }
            QVERIFY(XCaf::isShapeReference(components.Value(4)));
            QVERIFY(XCaf::shapeReferred(components.Value(4)) != part);
            QVERIFY(!XCaf::shapeReferenceLocation(components.Value(2)).IsIdentity());
            QVERIFY(!XCaf::shapeReferenceLocation(components.Value(3)).IsIdentity());
            Quantity_Color color;
            QVERIFY(doc->xcaf().colorTool()->GetColor(part, XCAFDoc_ColorSurf, color));
            QVERIFY(color.IsEqual(Quantity_Color(Quantity_NOC_RED)));
            bool hasYellowFace = false;
            for (const auto& sub : XCaf::shapeSubs(part)) {
                if (doc->xcaf().colorTool()->GetColor(sub, XCAFDoc_ColorSurf, color)
                        && color.IsEqual(Quantity_Color(Quantity_NOC_YELLOW)))
                    hasYellowFace = true;
            }
            QVERIFY(hasYellowFace);
            attributes = stepDocumentAttributes(doc);
            QVERIFY(attributes.find("Persistent colored part") != std::string::npos);
            QVERIFY(attributes.find("Persistent layer") != std::string::npos);
            if (richProperties) {
                QVERIFY(attributes.find("Persistent material") != std::string::npos);
                QVERIFY(attributes.find(":volume=") != std::string::npos);
            }
            if (externalFiles)
                QVERIFY(attributes.find(":external=") != std::string::npos);
        })
        .setEntityPostProcessRequiredIf([](IO::Format) { return true; })
        .setEntityPostProcess([&](TDF_Label label, TaskProgress*) {
            // The real STEPCAF reader and all its external-file sessions have
            // been destroyed before exercising the retained XDE geometry.
            QCOMPARE(log->count("destroyed"), 1);
            QCOMPARE(stepDocumentAttributes(doc), attributes);
            const TopoDS_Shape shape = XCaf::shape(label);
            QVERIFY(!shape.IsNull());
            GProp_GProps mass;
            BRepGProp::VolumeProperties(shape, mass);
            QVERIFY(std::abs(mass.Mass() - (3. * 7. * 11. * 17. + 2. * 3. * 5.)) < 1.e-7);
            BRepMesh_IncrementalMesh mesh(shape, .1, false, .3, false);
            QVERIFY(mesh.IsDone());
            int faces = 0;
            for (TopExp_Explorer it(shape, TopAbs_FACE); it.More(); it.Next()) {
                TopLoc_Location location;
                const auto triangles = BRep_Tool::Triangulation(TopoDS::Face(it.Current()), location);
                QVERIFY(!triangles.IsNull());
                QVERIFY(triangles->NbTriangles() > 0);
                ++faces;
            }
            QCOMPARE(faces, 24);
            QCOMPARE(stepDocumentAttributes(doc), attributes);
            postProcessed = true;
        }));
    QVERIFY(imported);
    QVERIFY(postProcessed);
    QCOMPARE(doc->entityCount(), transferredLabels.Length());
    QCOMPARE(log->count("destroyed"), 1);
    QCOMPARE(stepDocumentAttributes(doc), attributes);
    if (partialPreview && !externalFiles && (!richProperties || !previews.empty())) {
        QVERIFY2(previews.size() == 2, diagnostics.c_str());
        QVERIFY(diagnostics.find("[STEP preview fallback]") == std::string::npos);
        const auto repeated = std::count_if(previews.begin(), previews.end(),
            [](const auto& preview) { return preview.instances.size() == 3; });
        const auto single = std::count_if(previews.begin(), previews.end(),
            [](const auto& preview) { return preview.instances.size() == 1; });
        QCOMPARE(int(repeated), 1);
        QCOMPARE(int(single), 1);
        // Queued detached previews are independently usable after source-reader
        // retirement, just as the loader's preview worker/cache packets are.
        for (const auto& preview : previews) {
            BRepMesh_IncrementalMesh mesh(preview.shape, .2, false, .3, false);
            QVERIFY(mesh.IsDone());
        }
    }
    else {
        QVERIFY(previews.empty());
        if (partialPreview) {
            QVERIFY(diagnostics.find("[STEP preview fallback]") != std::string::npos);
            if (!externalFiles && richProperties) {
                // STEPCAF's encoding of validation/material properties differs
                // across OCCT releases. A supported encoding must emit complete
                // previews above; a shape-aspect fallback must identify the
                // actual source entity and still preserve every final attribute.
                const QRegularExpression reason(
                    R"(\[STEP preview fallback\] product-shape-aspect: STEP #[1-9][0-9]*:)"
                );
                QVERIFY2(reason.match(QString::fromStdString(diagnostics)).hasMatch(), diagnostics.c_str());
            }
        }
    }
#endif
}

} // namespace Mayo
