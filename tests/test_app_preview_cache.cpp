/****************************************************************************
** Copyright (c) 2026, Fougue SAS <https://www.fougue.pro>
** SPDX-License-Identifier: BSD-2-Clause
****************************************************************************/

#include "test_app.h"

#include "../src/app/preview_cache.h"
#include "../src/base/brep_utils.h"
#include "../src/base/mesh_utils.h"

#include <BRep_Tool.hxx>
#include <Poly_Triangulation.hxx>
#include <TopExp_Explorer.hxx>
#include <TopoDS.hxx>
#include <gp_Trsf.hxx>

#include <QtCore/QCryptographicHash>
#include <QtCore/QDataStream>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QTemporaryDir>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>
#include <thread>

namespace Mayo {
namespace {

struct CacheDiagnostics {
    std::mutex mutex;
    std::vector<PreviewCache::Diagnostic> values;

    PreviewCache::ReportDiagnostic callback()
    {
        return [this](const PreviewCache::Diagnostic& value) {
            std::lock_guard<std::mutex> lock(mutex);
            values.push_back(value);
        };
    }

    PreviewCache::Diagnostic last()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return values.empty() ? PreviewCache::Diagnostic{} : values.back();
    }
};

TopoDS_Shape triangleSoup(int triangles)
{
    OccHandle<Poly_Triangulation> mesh = new Poly_Triangulation(triangles * 3, triangles, false);
    mesh->Deflection(0.125);
    for (int i = 0; i < triangles; ++i) {
        MeshUtils::setNode(mesh, i * 3 + 1, gp_Pnt(i, 0, 0));
        MeshUtils::setNode(mesh, i * 3 + 2, gp_Pnt(i + 0.5, 1, 0));
        MeshUtils::setNode(mesh, i * 3 + 3, gp_Pnt(i + 1, 0, 0));
        MeshUtils::setTriangle(mesh, i + 1, Poly_Triangle(i * 3 + 1, i * 3 + 2, i * 3 + 3));
    }
    return BRepUtils::makeFace(mesh);
}

PreviewCache::PreviewPtr packet(std::uint64_t id, const TopoDS_Shape& shape, int triangles, int instances)
{
    auto value = std::make_shared<MeshPreview>();
    value->productId = id;
    value->shape = shape;
    value->triangleCount = std::size_t(triangles);
    value->estimatedBytes = sizeof(MeshPreview) + std::size_t(instances) * sizeof(MeshPreview::Instance)
            + std::size_t(triangles) * 84 + sizeof(TopoDS_Face) + 256;
    for (int i = 0; i < instances; ++i) {
        gp_Trsf placement;
        placement.SetTranslation(gp_Vec(double(id) * 1000 + i * 10, i * 2, double(id % 7)));
        value->instances.push_back({TopLoc_Location(placement), {}});
        value->rootBounds.Add(gp_Pnt(0, 0, 0).Transformed(placement));
        value->rootBounds.Add(gp_Pnt(triangles, 1, 0).Transformed(placement));
    }
    return value;
}

QString cachePath(const QString& directory, const QString& key)
{
    return QDir(directory).filePath(key + QStringLiteral(".mpreview"));
}

QByteArray readFile(const QString& path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

bool writeFile(const QString& path, const QByteArray& bytes)
{
    QFile file(path);
    return file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(bytes) == bytes.size();
}

QString contentKey(const QString& source)
{
    return QString::fromLatin1(QCryptographicHash::hash(readFile(source), QCryptographicHash::Sha256).toHex());
}

} // namespace

void TestApp::PreviewCache_streamingColdWarm_test()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const PreviewCache cache(directory.path());
    const QString key(64, QLatin1Char('d'));
    CacheDiagnostics diagnostics;
    int publications = 0;
    QVERIFY(!cache.load(key, [&](PreviewCache::PreviewPtr) { ++publications; return true; }, {}, diagnostics.callback()));
    QCOMPARE(publications, 0);
    QCOMPARE(diagnostics.last().code, QStringLiteral("not-found"));

    const auto shape = triangleSoup(16);
    auto writer = cache.createWriter(key, PreviewCache::ContentKind::ConversionPreview, {}, diagnostics.callback());
    QVERIFY(writer->append(packet(1, shape, 16, 3)));
    QVERIFY(writer->append(packet(2, shape, 16, 2)));
    QVERIFY(writer->finish(key));
    QCOMPARE(diagnostics.last().code, QStringLiteral("saved"));
    const auto written = writer->statistics();
    QCOMPARE(written.contentKind, PreviewCache::ContentKind::ConversionPreview);
    QCOMPARE(written.products, quint64(2));
    QCOMPARE(written.instances, quint64(5));
    QCOMPARE(written.triangles, quint64(32));
    QVERIFY(written.fileBytes > 0);
    QVERIFY(written.writeMs <= written.writerLifetimeMs);

    bool exactData = true;
    PreviewCache::Statistics loaded;
    QVERIFY(cache.load(key, [&](PreviewCache::PreviewPtr preview) {
        ++publications;
        exactData = exactData && preview->productId == quint64(publications)
                && preview->triangleCount == 16
                && preview->instances.size() == std::size_t(publications == 1 ? 3 : 2);
        TopLoc_Location location;
        const auto face = TopoDS::Face(TopExp_Explorer(preview->shape, TopAbs_FACE).Current());
        const auto mesh = BRep_Tool::Triangulation(face, location);
        exactData = exactData && mesh && mesh->NbNodes() == 48 && mesh->NbTriangles() == 16
                && mesh->Node(2).Distance(gp_Pnt(0.5, 1, 0)) < 1e-12
                && BRep_Tool::Surface(face).IsNull() && !face.IsPartner(shape);
        const auto last = preview->instances.back().location.Transformation().TranslationPart();
        exactData = exactData && std::abs(last.X() - double(preview->productId) * 1000
                                         - double(preview->instances.size() - 1) * 10) < 1e-12;
        return true;
    }, {}, diagnostics.callback(), &loaded));
    QVERIFY(exactData);
    QCOMPARE(publications, 2);
    QCOMPARE(diagnostics.last().code, QStringLiteral("hit"));
    QCOMPARE(loaded.contentKind, PreviewCache::ContentKind::ConversionPreview);
    QCOMPARE(loaded.products, written.products);
    QCOMPARE(loaded.instances, written.instances);
    QCOMPARE(loaded.triangles, written.triangles);
    QCOMPARE(loaded.decodedBytes, written.decodedBytes);
    QCOMPARE(loaded.fileBytes, written.fileBytes);
}

void TestApp::PreviewCache_streamingConcurrentProducers_test()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    PreviewCache::Limits limits;
    limits.queuedBytes = 1024;
    const PreviewCache cache(directory.path(), limits);
    const QString key(64, QLatin1Char('3'));
    const auto shape = triangleSoup(16);
    CacheDiagnostics diagnostics;
    auto writer = cache.createWriter(key, PreviewCache::ContentKind::ConversionPreview, {}, diagnostics.callback());
    constexpr int threadCount = 4;
    constexpr int perThread = 64;
    std::atomic<bool> accepted{true};
    std::vector<std::thread> producers;
    for (int thread = 0; thread < threadCount; ++thread) {
        producers.emplace_back([&, thread] {
            for (int i = 0; i < perThread; ++i) {
                if (!writer->append(packet(thread * perThread + i + 1, shape, 16, 2))) {
                    accepted.store(false);
                    return;
                }
            }
        });
    }
    for (auto& producer : producers)
        producer.join();
    QVERIFY(accepted.load());
    QVERIFY2(writer->finish(key), qPrintable(diagnostics.last().reason));
    const auto stats = writer->statistics();
    QCOMPARE(stats.products, quint64(threadCount * perThread));
    // A packet may exceed the queue budget only on an otherwise empty queue.
    QCOMPARE(stats.peakQueuedBytes, quint64(packet(1, shape, 16, 2)->estimatedBytes));
    std::vector<bool> found(threadCount * perThread, false);
    bool uniqueIds = true;
    QVERIFY(cache.load(key, [&](PreviewCache::PreviewPtr preview) {
        const auto id = preview->productId;
        if (id < 1 || id > found.size() || found[std::size_t(id - 1)]) {
            uniqueIds = false;
            return true;
        }
        found[std::size_t(id - 1)] = true;
        return true;
    }));
    QVERIFY(uniqueIds);
    QVERIFY(std::all_of(found.cbegin(), found.cend(), [](bool value) { return value; }));
}

void TestApp::PreviewCache_streamingLargeAssembly_test()
{
    // Synthetic data only. Match a large assembly's product/triangle scale and
    // exercise 9,503 placements without distributing any user's CAD geometry.
    constexpr int products = 963;
    constexpr int instances = 9503;
    constexpr int triangles = 1757559;
    constexpr int perProduct = triangles / products;
    const auto smaller = triangleSoup(perProduct);
    const auto larger = triangleSoup(perProduct + 1);
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString key(64, QLatin1Char('e'));
    const PreviewCache cache(directory.path());
    CacheDiagnostics diagnostics;
    auto writer = cache.createWriter(key, PreviewCache::ContentKind::ConversionPreview, {}, diagnostics.callback());
    for (int i = 0; i < products; ++i) {
        const bool large = i < triangles % products;
        QVERIFY(writer->append(packet(i + 1, large ? larger : smaller,
            perProduct + int(large), instances / products + int(i < instances % products))));
    }
    QVERIFY2(writer->finish(key), qPrintable(diagnostics.last().reason));
    const auto written = writer->statistics();
    QVERIFY2(written.fileBytes > 128 * 1024 * 1024, "The regression must cross the old silent 128 MiB rejection limit");
    QVERIFY(written.fileBytes <= quint64(PreviewCache::MaxFileBytes));
    QVERIFY(written.decodedBytes <= quint64(PreviewCache::MaxDecodedBytes));
    QVERIFY(written.peakQueuedBytes <= quint64(PreviewCache::MaxQueuedBytes));
    QVERIFY(written.peakPacketBytes < 1024 * 1024);
    QCOMPARE(written.products, quint64(products));
    QCOMPARE(written.instances, quint64(instances));
    QCOMPARE(written.triangles, quint64(triangles));
    QCOMPARE(written.fileBytes, quint64(QFileInfo(cachePath(directory.path(), key)).size()));

    quint64 readProducts = 0, readInstances = 0, readTriangles = 0;
    bool placementsPreserved = true;
    PreviewCache::Statistics loaded;
    QVERIFY(cache.load(key, [&](PreviewCache::PreviewPtr preview) {
        ++readProducts;
        readInstances += preview->instances.size();
        readTriangles += preview->triangleCount;
        placementsPreserved = placementsPreserved && preview->productId == readProducts;
        for (std::size_t i = 0; i < preview->instances.size(); ++i) {
            const auto translation = preview->instances[i].location.Transformation().TranslationPart();
            placementsPreserved = placementsPreserved
                    && std::abs(translation.X() - double(readProducts) * 1000 - double(i) * 10) < 1e-12
                    && std::abs(translation.Y() - double(i) * 2) < 1e-12
                    && std::abs(translation.Z() - double(readProducts % 7)) < 1e-12;
        }
        return true;
    }, {}, diagnostics.callback(), &loaded));
    QVERIFY(placementsPreserved);
    QCOMPARE(readProducts, quint64(products));
    QCOMPARE(readInstances, quint64(instances));
    QCOMPARE(readTriangles, quint64(triangles));
    QCOMPARE(loaded.decodedBytes, written.decodedBytes);
    QCOMPARE(loaded.contentKind, PreviewCache::ContentKind::ConversionPreview);
    QCOMPARE(diagnostics.last().code, QStringLiteral("hit"));
    qInfo("Synthetic cache: %llu bytes, %llu decoded, peak queue %llu, peak packet %llu, write %.1f ms, checksum %.1f ms, validate %.1f ms, decode %.1f ms",
          static_cast<unsigned long long>(written.fileBytes), static_cast<unsigned long long>(written.decodedBytes),
          static_cast<unsigned long long>(written.peakQueuedBytes), static_cast<unsigned long long>(written.peakPacketBytes),
          written.writeMs, loaded.checksumMs, loaded.validationMs, loaded.decodeMs);
}

void TestApp::PreviewCache_streamingSourceChange_test()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString source = QDir(directory.path()).filePath(QStringLiteral("synthetic.step"));
    QVERIFY(writeFile(source, "ISO-10303-21;\nDATA;\n/* synthetic original */\nENDSEC;\nEND-ISO-10303-21;\n"));
    const QString key = contentKey(source);
    const PreviewCache cache(directory.path());
    const auto shape = triangleSoup(12);
    QVERIFY(cache.save(key, {packet(1, shape, 12, 2)}));
    const QByteArray previous = readFile(cachePath(directory.path(), key));
    QVERIFY(!previous.isEmpty());

    CacheDiagnostics diagnostics;
    auto writer = cache.createWriter(key, PreviewCache::ContentKind::ConversionPreview, {}, diagnostics.callback());
    QVERIFY(writer->append(packet(2, shape, 12, 4)));
    QVERIFY(writeFile(source, "ISO-10303-21;\nDATA;\n/* synthetic changed */\nENDSEC;\nEND-ISO-10303-21;\n"));
    const QString revalidated = contentKey(source);
    QVERIFY(revalidated != key);
    QVERIFY(!writer->finish(revalidated));
    QCOMPARE(diagnostics.last().code, QStringLiteral("source-changed"));
    QCOMPARE(readFile(cachePath(directory.path(), key)), previous);
    QVERIFY(!QFileInfo::exists(cachePath(directory.path(), revalidated)));
    QCOMPARE(QDir(directory.path()).entryList(QDir::Files | QDir::Hidden).size(), 2);
    bool oldPreserved = false;
    QVERIFY(cache.load(key, [&](PreviewCache::PreviewPtr preview) { oldPreserved = preview->productId == 1; return true; }));
    QVERIFY(oldPreserved);
}

void TestApp::PreviewCache_streamingCancelAndAbandon_test()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const PreviewCache cache(directory.path());
    const QString key(64, QLatin1Char('f'));
    const auto shape = triangleSoup(64);
    QVERIFY(cache.save(key, {packet(1, shape, 64, 1)}));
    const QByteArray previous = readFile(cachePath(directory.path(), key));
    std::atomic<bool> abort{false};
    CacheDiagnostics diagnostics;
    auto writer = cache.createWriter(key, PreviewCache::ContentKind::ConversionPreview,
        [&] { return abort.load(); }, diagnostics.callback());
    QVERIFY(writer->append(packet(2, shape, 64, 2)));
    QTRY_VERIFY_WITH_TIMEOUT(writer->statistics().products == 1, 3000);
    abort.store(true);
    QVERIFY(!writer->finish(key));
    QCOMPARE(diagnostics.last().code, QStringLiteral("canceled"));
    QCOMPARE(readFile(cachePath(directory.path(), key)), previous);

    writer = cache.createWriter(key, PreviewCache::ContentKind::ConversionPreview, {}, diagnostics.callback());
    QVERIFY(writer->append(packet(3, shape, 64, 3)));
    QTRY_VERIFY_WITH_TIMEOUT(writer->statistics().products == 1, 3000);
    writer.reset();
    QCOMPARE(diagnostics.last().code, QStringLiteral("writer-abandoned"));
    QCOMPARE(readFile(cachePath(directory.path(), key)), previous);
    QCOMPARE(QDir(directory.path()).entryList(QDir::Files | QDir::Hidden).size(), 1);
}

void TestApp::PreviewCache_streamingLimits_test_data()
{
    QTest::addColumn<QString>("limit");
    QTest::newRow("single-packet-budget") << QStringLiteral("packet-size-limit");
    QTest::newRow("disk-file-budget") << QStringLiteral("file-size-limit");
    QTest::newRow("decoded-memory-budget") << QStringLiteral("decoded-size-limit");
}

void TestApp::PreviewCache_streamingLimits_test()
{
    QFETCH(QString, limit);
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    PreviewCache::Limits limits;
    if (limit == QStringLiteral("packet-size-limit")) limits.packetBytes = 80;
    if (limit == QStringLiteral("file-size-limit")) limits.fileBytes = 200;
    if (limit == QStringLiteral("decoded-size-limit")) limits.decodedBytes = 100;
    const PreviewCache cache(directory.path(), limits);
    const QString key(64, QLatin1Char('1'));
    CacheDiagnostics diagnostics;
    auto writer = cache.createWriter(key, PreviewCache::ContentKind::ConversionPreview, {}, diagnostics.callback());
    const bool accepted = writer->append(packet(17, triangleSoup(32), 32, 3));
    if (limit != QStringLiteral("decoded-size-limit"))
        QVERIFY(accepted);
    QVERIFY(!writer->finish(key));
    const auto detail = diagnostics.last();
    QCOMPARE(detail.code, limit);
    QCOMPARE(detail.productId, quint64(17));
    QVERIFY(detail.bytes > detail.limitBytes);
    QVERIFY(detail.limitBytes > 0);
    QVERIFY(!detail.reason.isEmpty());
    QVERIFY(!QFileInfo::exists(cachePath(directory.path(), key)));
    QVERIFY(QDir(directory.path()).entryList(QDir::Files | QDir::Hidden).isEmpty());
}

void TestApp::PreviewCache_legacyRead_test()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const PreviewCache cache(directory.path());
    const QString key(64, QLatin1Char('2'));
    QVERIFY(cache.save(key, {packet(3, triangleSoup(8), 8, 2)}));
    const QString path = cachePath(directory.path(), key);
    const QByteArray current = readFile(path);
    constexpr int headerBytes = 52;
    constexpr int footerBytes = 5;
    QVERIFY(current.size() > headerBytes + footerBytes);
    QByteArray payload;
    QDataStream products(&payload, QIODevice::WriteOnly);
    products.setVersion(QDataStream::Qt_5_12);
    products.setByteOrder(QDataStream::LittleEndian);
    products << quint32(1);
    payload.append(current.mid(headerBytes, current.size() - headerBytes - footerBytes));
    QByteArray legacy;
    QDataStream header(&legacy, QIODevice::WriteOnly);
    header.setVersion(QDataStream::Qt_5_12);
    header.setByteOrder(QDataStream::LittleEndian);
    QCOMPARE(header.writeRawData("MAYOPRV1", 8), 8);
    header << quint32(1) << quint64(payload.size());
    const auto checksum = QCryptographicHash::hash(payload, QCryptographicHash::Sha256);
    QCOMPARE(header.writeRawData(checksum.constData(), checksum.size()), checksum.size());
    legacy.append(payload);
    QVERIFY(writeFile(path, legacy));
    PreviewCache::Statistics stats;
    int publications = 0;
    QVERIFY(cache.load(key, [&](PreviewCache::PreviewPtr preview) {
        ++publications;
        return preview->productId == 3 && preview->triangleCount == 8 && preview->instances.size() == 2;
    }, {}, {}, &stats));
    QCOMPARE(publications, 1);
    QCOMPARE(stats.contentKind, PreviewCache::ContentKind::FinalSnapshot);
}

} // namespace Mayo
