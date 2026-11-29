/****************************************************************************
** Copyright (c) 2026, Fougue SAS <https://www.fougue.pro>
** SPDX-License-Identifier: BSD-2-Clause
****************************************************************************/

#include "preview_cache.h"

#include "../base/brep_utils.h"
#include "../base/mesh_utils.h"

#include <BRep_Builder.hxx>
#include <BRep_Tool.hxx>
#include <Poly_Triangulation.hxx>
#include <Precision.hxx>
#include <Standard_Failure.hxx>
#include <TopExp_Explorer.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Compound.hxx>
#include <gp_Trsf.hxx>

#include <QtCore/QBuffer>
#include <QtCore/QCryptographicHash>
#include <QtCore/QDataStream>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QSaveFile>
#include <QtCore/QStandardPaths>

#include <algorithm>
#include <array>
#include <cmath>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <limits>
#include <mutex>
#include <new>
#include <thread>
#include <unordered_map>
#include <utility>

namespace Mayo {
namespace {

constexpr char CacheMagic[] = "MAYOPRV2";
constexpr char LegacyCacheMagic[] = "MAYOPRV1";
constexpr quint32 CacheVersion = PreviewCache::FormatVersion;
constexpr int HeaderBytes = 8 + 4 + 8 + 32;
constexpr int FooterBytes = 4 + 1; // product count and temporary-preview content kind
constexpr quint32 MaxProductCount = 100000;
constexpr quint32 MaxFaceCount = 1000000;
constexpr quint32 MaxElementCount = 8000000;
constexpr quint32 MaxInstanceCount = 1000000;
constexpr char CacheExtension[] = ".mpreview";

using PreviewPtr = PreviewCache::PreviewPtr;
using OptionalColor = std::optional<Quantity_ColorRGBA>;
using Clock = std::chrono::steady_clock;

double elapsedMs(Clock::time_point start)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

void reportDiagnostic(const PreviewCache::ReportDiagnostic& report, PreviewCache::Diagnostic::Kind kind,
                      const QString& code, const QString& reason, quint64 bytes = 0,
                      quint64 limit = 0, quint64 productId = 0)
{
    if (report) {
        // Diagnostics are optional too; a logging failure must not turn a
        // reusable display cache into a failed CAD import or terminate its thread.
        try {
            report({kind, code, reason, bytes, limit, productId});
        }
        catch (...) {
        }
    }
}

struct ShapeHasher {
    std::size_t operator()(const TopoDS_Shape& shape) const { return BRepUtils::hashCode(shape); }
};

struct ShapeEqual {
    bool operator()(const TopoDS_Shape& lhs, const TopoDS_Shape& rhs) const
    {
        return lhs.IsSame(rhs);
    }
};

bool canceled(const PreviewCache::IsCanceled& isCanceled)
{
    return isCanceled && isCanceled();
}

bool isSha256(const QString& key)
{
    if (key.size() != 64)
        return false;

    for (const QChar ch : key) {
        const ushort c = ch.unicode();
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')))
            return false;
    }

    return true;
}

void configure(QDataStream& stream)
{
    stream.setVersion(QDataStream::Qt_5_12);
    stream.setByteOrder(QDataStream::LittleEndian);
    stream.setFloatingPointPrecision(QDataStream::DoublePrecision);
}

bool finiteValue(double value)
{
    return std::isfinite(value) && !Precision::IsInfinite(value);
}

class BoundedBuffer : public QBuffer {
public:
    BoundedBuffer(QByteArray* bytes, qint64 limit) : QBuffer(bytes), m_limit(limit) {}
    bool limitExceeded() const { return m_limitExceeded; }
    qint64 attemptedSize() const { return m_attemptedSize; }

protected:
    qint64 writeData(const char* data, qint64 size) override
    {
        if (size >= 0 && this->pos() <= std::numeric_limits<qint64>::max() - size)
            m_attemptedSize = std::max(m_attemptedSize, this->pos() + size);
        if (size < 0 || size > m_limit || this->pos() > m_limit - size) {
            m_limitExceeded = true;
            return -1;
        }

        return QBuffer::writeData(data, size);
    }

private:
    qint64 m_limit;
    qint64 m_attemptedSize = 0;
    bool m_limitExceeded = false;
};

void writeColor(QDataStream& stream, const OptionalColor& color)
{
    stream << quint8(color.has_value());
    if (color) {
        const auto& rgb = color->GetRGB();
        stream << rgb.Red() << rgb.Green() << rgb.Blue() << double(color->Alpha());
    }
}

bool readFlag(QDataStream& stream, bool& flag)
{
    quint8 value = 0;
    stream >> value;
    flag = value != 0;
    return value <= 1 && stream.status() == QDataStream::Ok;
}

bool readColor(QDataStream& stream, OptionalColor& color)
{
    bool present = false;
    if (!readFlag(stream, present))
        return false;

    color.reset();
    if (!present)
        return true;

    double r = 0, g = 0, b = 0, a = 0;
    stream >> r >> g >> b >> a;
    for (double value : { r, g, b, a }) {
        if (!std::isfinite(value) || value < 0. || value > 1.)
            return false;
    }

    color = Quantity_ColorRGBA(Quantity_Color(r, g, b, Quantity_TOC_RGB), float(a));
    return stream.status() == QDataStream::Ok;
}

void writeLocation(QDataStream& stream, const TopLoc_Location& location)
{
    const auto& trsf = location.Transformation();
    for (int row = 1; row <= 3; ++row) {
        for (int col = 1; col <= 4; ++col)
            stream << trsf.Value(row, col);
    }
}

bool readLocation(QDataStream& stream, TopLoc_Location& location)
{
    std::array<double, 12> values{};
    for (double& value : values) {
        stream >> value;
        if (!finiteValue(value))
            return false;
    }

    if (stream.status() != QDataStream::Ok)
        return false;

    // Reconstruct on the validation pass as well: singular/unsupported matrices
    // must be rejected before any packet is handed to the UI.
    gp_Trsf trsf;
    trsf.SetValues(
        values[0], values[1], values[2], values[3],
        values[4], values[5], values[6], values[7],
        values[8], values[9], values[10], values[11]
    );
    for (int row = 1; row <= 3; ++row) {
        for (int col = 1; col <= 4; ++col) {
            const double original = values[(row - 1) * 4 + col - 1];
            if (std::abs(trsf.Value(row, col) - original) > 1e-10 * std::max(1., std::abs(original)))
                return false;
        }
    }
    location = TopLoc_Location(trsf);
    return true;
}

void writeBounds(QDataStream& stream, const Bnd_Box& bounds)
{
    const bool valid = !bounds.IsVoid() && !bounds.IsOpen();
    stream << quint8(valid);
    if (valid) {
        double x0, y0, z0, x1, y1, z1;
        bounds.Get(x0, y0, z0, x1, y1, z1);
        stream << x0 << y0 << z0 << x1 << y1 << z1;
    }
}

bool readBounds(QDataStream& stream, Bnd_Box& bounds)
{
    bool present = false;
    if (!readFlag(stream, present))
        return false;

    if (!present)
        return true;

    double x0 = 0, y0 = 0, z0 = 0, x1 = 0, y1 = 0, z1 = 0;
    stream >> x0 >> y0 >> z0 >> x1 >> y1 >> z1;
    for (double value : { x0, y0, z0, x1, y1, z1 }) {
        if (!finiteValue(value))
            return false;
    }

    if (x0 > x1 || y0 > y1 || z0 > z1 || stream.status() != QDataStream::Ok)
        return false;

    bounds.Update(x0, y0, z0, x1, y1, z1);
    return true;
}

gp_XYZ meshNormal(const OccHandle<Poly_Triangulation>& mesh, int index)
{
    const auto normal = MeshUtils::normal(mesh, index);
#if OCC_VERSION_HEX >= 0x070600
    return gp_XYZ(normal.x(), normal.y(), normal.z());
#else
    return normal.XYZ();
#endif
}

void setMeshNormal(const OccHandle<Poly_Triangulation>& mesh, int index, double x, double y, double z)
{
#if OCC_VERSION_HEX >= 0x070600
    MeshUtils::setNormal(mesh, index, MeshUtils::Poly_Triangulation_NormalType(float(x), float(y), float(z)));
#else
    MeshUtils::setNormal(mesh, index, gp_Vec(x, y, z));
#endif
}

bool writePreview(QDataStream& stream, const MeshPreview& preview, const PreviewCache::IsCanceled& isCanceled)
{
    if (preview.shape.IsNull() || preview.instances.empty()
            || preview.instances.size() > MaxInstanceCount || canceled(isCanceled))
    {
        return false;
    }

    stream << quint64(preview.productId);
    writeColor(stream, preview.color);
    writeBounds(stream, preview.rootBounds);
    stream << quint32(preview.instances.size());
    for (const auto& instance : preview.instances) {
        if (canceled(isCanceled))
            return false;

        writeLocation(stream, instance.location);
        writeColor(stream, instance.color);
    }

    std::vector<TopoDS_Face> faces;
    for (TopExp_Explorer it(preview.shape, TopAbs_FACE); it.More(); it.Next()) {
        if (faces.size() >= MaxFaceCount)
            return false;

        faces.push_back(TopoDS::Face(it.Current()));
    }

    if (faces.empty())
        return false;

    std::unordered_map<TopoDS_Shape, Quantity_ColorRGBA, ShapeHasher, ShapeEqual> faceColors;
    for (const auto& style : preview.faceStyles)
        faceColors.insert_or_assign(style.face, style.color);

    stream << quint32(faces.size());
    for (const TopoDS_Face& face : faces) {
        if (canceled(isCanceled))
            return false;

        TopLoc_Location location;
        const auto mesh = BRep_Tool::Triangulation(face, location);
        if (!mesh || mesh->NbNodes() < 1 || mesh->NbTriangles() < 1
                || quint32(mesh->NbNodes()) > MaxElementCount || quint32(mesh->NbTriangles()) > MaxElementCount)
        {
            return false;
        }

        OptionalColor faceColor;
        const auto colorIt = faceColors.find(face);
        if (colorIt != faceColors.end())
            faceColor = colorIt->second;

        stream << quint8(face.Orientation());
        writeLocation(stream, location);
        writeColor(stream, faceColor);
        stream << mesh->Deflection() << quint32(mesh->NbNodes()) << quint32(mesh->NbTriangles())
               << quint8(mesh->HasUVNodes()) << quint8(mesh->HasNormals());
        for (int i = 1; i <= mesh->NbNodes(); ++i) {
            if ((i % 1024 == 0) && canceled(isCanceled))
                return false;

            const gp_Pnt node = mesh->Node(i);
            stream << node.X() << node.Y() << node.Z();
            if (mesh->HasUVNodes()) {
                const gp_Pnt2d uv = mesh->UVNode(i);
                stream << uv.X() << uv.Y();
            }

            if (mesh->HasNormals()) {
                const gp_XYZ normal = meshNormal(mesh, i);
                stream << normal.X() << normal.Y() << normal.Z();
            }

            if (stream.status() != QDataStream::Ok)
                return false;
        }

        for (int i = 1; i <= mesh->NbTriangles(); ++i) {
            if ((i % 1024 == 0) && canceled(isCanceled))
                return false;

            int a, b, c;
            mesh->Triangle(i).Get(a, b, c);
            stream << quint32(a) << quint32(b) << quint32(c);
            if (stream.status() != QDataStream::Ok)
                return false;
        }
    }

    return stream.status() == QDataStream::Ok;
}

// First used with build=false for complete structural validation, then with
// build=true to decode snapshots before the loader begins external publication.
bool readPreview(
        QDataStream& stream, bool build, PreviewPtr& output,
        const PreviewCache::IsCanceled& isCanceled, quint64& retainedBytes,
        const PreviewCache::Limits& limits, PreviewCache::Diagnostic* diagnostic,
        PreviewCache::Statistics* statistics = nullptr)
{
    if (canceled(isCanceled))
        return false;

    auto preview = build ? std::make_shared<MeshPreview>() : std::shared_ptr<MeshPreview>();
    quint64 productId = 0;
    OptionalColor color;
    Bnd_Box bounds;
    stream >> productId;
    if (!readColor(stream, color) || !readBounds(stream, bounds))
        return false;

    if (preview) {
        preview->productId = productId;
        preview->color = color;
        preview->rootBounds = bounds;
    }

    quint32 instanceCount = 0;
    stream >> instanceCount;
    if (instanceCount == 0 || instanceCount > MaxInstanceCount
            || quint64(instanceCount) * 97 > quint64(stream.device()->bytesAvailable()))
    {
        return false;
    }

    quint64 packetBytes = sizeof(MeshPreview) + quint64(instanceCount) * sizeof(MeshPreview::Instance);
    quint64 packetTriangles = 0;
    if (preview)
        preview->instances.reserve(instanceCount);
    for (quint32 i = 0; i < instanceCount; ++i) {
        if (canceled(isCanceled))
            return false;

        MeshPreview::Instance instance;
        if (!readLocation(stream, instance.location) || !readColor(stream, instance.color))
            return false;

        if (preview)
            preview->instances.push_back(std::move(instance));
    }

    quint32 faceCount = 0;
    stream >> faceCount;
    if (faceCount == 0 || faceCount > MaxFaceCount
            || quint64(faceCount) * 140 > quint64(stream.device()->bytesAvailable()))
    {
        return false;
    }

    TopoDS_Compound compound;
    if (build)
        BRep_Builder().MakeCompound(compound);

    for (quint32 faceIndex = 0; faceIndex < faceCount; ++faceIndex) {
        if (canceled(isCanceled))
            return false;

        quint8 orientation = 0;
        TopLoc_Location location;
        OptionalColor faceColor;
        stream >> orientation;
        if (orientation > quint8(TopAbs_EXTERNAL)
                || !readLocation(stream, location) || !readColor(stream, faceColor))
        {
            return false;
        }

        double deflection = 0;
        quint32 nodeCount = 0, triangleCount = 0;
        bool hasUv = false, hasNormals = false;
        stream >> deflection >> nodeCount >> triangleCount;
        if (!finiteValue(deflection) || deflection < 0.
                || nodeCount < 1 || triangleCount < 1
                || nodeCount > MaxElementCount || triangleCount > MaxElementCount
                || !readFlag(stream, hasUv) || !readFlag(stream, hasNormals))
        {
            return false;
        }

        const quint64 encodedSize = quint64(nodeCount) * (24 + (hasUv ? 16 : 0) + (hasNormals ? 24 : 0))
                + quint64(triangleCount) * 12;
        if (encodedSize > quint64(stream.device()->bytesAvailable()))
            return false;

        packetBytes += quint64(nodeCount) * (24 + (hasUv ? 16 : 0) + (hasNormals ? 12 : 0))
                + quint64(triangleCount) * 12 + sizeof(TopoDS_Face) + 256
                + (faceColor ? sizeof(MeshPreview::FaceStyle) : 0);
        // Also bound decoded object overhead, not just the compact disk payload.
        if (retainedBytes + packetBytes > quint64(limits.decodedBytes)) {
            if (diagnostic) {
                diagnostic->code = QStringLiteral("decoded-size-limit");
                diagnostic->reason = QStringLiteral("Decoded preview memory exceeds the independent cache memory budget");
                diagnostic->bytes = retainedBytes + packetBytes;
                diagnostic->limitBytes = quint64(limits.decodedBytes);
                diagnostic->productId = productId;
            }
            return false;
        }
        packetTriangles += triangleCount;

        OccHandle<Poly_Triangulation> mesh;
        if (build) {
            mesh = new Poly_Triangulation(int(nodeCount), int(triangleCount), hasUv);
            mesh->Deflection(deflection);
            if (hasNormals)
                MeshUtils::allocateNormals(mesh);
        }

        for (quint32 i = 1; i <= nodeCount; ++i) {
            if ((i % 1024 == 0) && canceled(isCanceled))
                return false;

            double x = 0, y = 0, z = 0;
            stream >> x >> y >> z;
            if (!finiteValue(x) || !finiteValue(y) || !finiteValue(z))
                return false;

            if (build)
                MeshUtils::setNode(mesh, int(i), gp_Pnt(x, y, z));

            if (hasUv) {
                double u = 0, v = 0;
                stream >> u >> v;
                if (!finiteValue(u) || !finiteValue(v))
                    return false;

                if (build)
                    MeshUtils::setUvNode(mesh, int(i), u, v);
            }

            if (hasNormals) {
                double nx = 0, ny = 0, nz = 0;
                stream >> nx >> ny >> nz;
                const double norm2 = nx * nx + ny * ny + nz * nz;
                if (!std::isfinite(norm2) || norm2 < 1e-12 || norm2 > 4.)
                    return false;

                if (build)
                    setMeshNormal(mesh, int(i), nx, ny, nz);
            }

            if (stream.status() != QDataStream::Ok)
                return false;
        }

        for (quint32 i = 1; i <= triangleCount; ++i) {
            if ((i % 1024 == 0) && canceled(isCanceled))
                return false;

            quint32 a = 0, b = 0, c = 0;
            stream >> a >> b >> c;
            if (a == 0 || b == 0 || c == 0 || a > nodeCount || b > nodeCount || c > nodeCount
                    || stream.status() != QDataStream::Ok)
            {
                return false;
            }

            if (build)
                MeshUtils::setTriangle(mesh, int(i), Poly_Triangle(int(a), int(b), int(c)));
        }

        if (preview) {
            TopoDS_Face face = BRepUtils::makeFace(mesh);
            face.Location(location);
            face.Orientation(TopAbs_Orientation(orientation));
            BRep_Builder().Add(compound, face);
            if (faceColor)
                preview->faceStyles.push_back({ face, *faceColor });

            preview->triangleCount += triangleCount;
        }
    }

    retainedBytes += packetBytes;
    if (statistics) {
        ++statistics->products;
        statistics->instances += instanceCount;
        statistics->triangles += packetTriangles;
        statistics->decodedBytes = retainedBytes;
    }
    if (preview) {
        preview->shape = compound;
        preview->estimatedBytes = std::size_t(packetBytes);
        output = std::move(preview);
    }

    return stream.status() == QDataStream::Ok;
}

bool parsePayload(QIODevice& device, qint64 begin, qint64 end, quint32 count,
                  const PreviewCache::Publish& publish, const PreviewCache::IsCanceled& isCanceled,
                  const PreviewCache::Limits& limits, PreviewCache::Diagnostic* diagnostic,
                  PreviewCache::Statistics* statistics = nullptr)
{
    if (!device.seek(begin))
        return false;
    QDataStream stream(&device);
    configure(stream);
    if (count == 0 || count > MaxProductCount)
        return false;

    quint64 retainedBytes = 0;
    for (quint32 i = 0; i < count; ++i) {
        PreviewPtr preview;
        if (!readPreview(stream, bool(publish), preview, isCanceled, retainedBytes, limits,
                         diagnostic, statistics))
            return false;

        if (publish && !publish(std::move(preview)))
            return false;
    }

    return stream.status() == QDataStream::Ok && device.pos() == end && !canceled(isCanceled);
}

} // namespace

struct PreviewCache::Writer::Private {
    PreviewCache cache;
    QString key;
    IsCanceled isCanceled;
    ReportDiagnostic report;
    mutable std::mutex mutex;
    std::condition_variable changed;
    std::deque<PreviewPtr> queue;
    std::thread thread;
    Statistics stats;
    quint64 queuedBytes = 0;
    bool finishing = false;
    bool stopping = false;
    bool failed = false;
    bool done = false;
    bool committed = false;
    bool diagnosticSent = false;

    Private(PreviewCache cacheValue, QString keyValue, ContentKind kind,
            IsCanceled cancelValue, ReportDiagnostic reportValue)
        : cache(std::move(cacheValue)), key(std::move(keyValue)),
          isCanceled(std::move(cancelValue)), report(std::move(reportValue))
    {
        stats.contentKind = kind;
    }

    void fail(Diagnostic::Kind kind, const QString& code, const QString& reason,
              quint64 bytes = 0, quint64 limit = 0, quint64 productId = 0)
    {
        bool emitDiagnostic = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            failed = true;
            stopping = true;
            queue.clear();
            queuedBytes = 0;
            emitDiagnostic = !diagnosticSent;
            diagnosticSent = true;
        }
        changed.notify_all();
        if (emitDiagnostic) {
            // An optional diagnostic must not terminate a background writer.
            try {
                reportDiagnostic(report, kind, code, reason, bytes, limit, productId);
            }
            catch (...) {
            }
        }
    }

    bool shouldStop()
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (stopping)
                return true;
        }
        if (canceled(isCanceled)) {
            this->fail(Diagnostic::Kind::Canceled, QStringLiteral("canceled"),
                       QStringLiteral("Preview cache writing was canceled; the temporary file is discarded"));
            return true;
        }
        return false;
    }

    void run()
    {
        const auto start = Clock::now();
        try {
            this->runWriter();
        }
        catch (const Standard_Failure& error) {
            this->fail(Diagnostic::Kind::Failed, QStringLiteral("occt-error"),
                       QString::fromUtf8(error.GetMessageString() ? error.GetMessageString() : "OCCT cache serialization failed"));
        }
        catch (const std::bad_alloc&) {
            this->fail(Diagnostic::Kind::Failed, QStringLiteral("out-of-memory"),
                       QStringLiteral("Unable to allocate one bounded cache packet"));
        }
        catch (const std::exception& error) {
            this->fail(Diagnostic::Kind::Failed, QStringLiteral("writer-error"), QString::fromUtf8(error.what()));
        }
        catch (...) {
            this->fail(Diagnostic::Kind::Failed, QStringLiteral("writer-error"),
                       QStringLiteral("Unexpected optional preview cache failure"));
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            stats.writerLifetimeMs = elapsedMs(start);
            done = true;
        }
        changed.notify_all();
    }

    void runWriter()
    {
        const auto openingStart = Clock::now();
        const QString path = cache.filePath(key);
        if (path.isEmpty()) {
            this->fail(Diagnostic::Kind::Skipped, QStringLiteral("invalid-cache-key"),
                       QStringLiteral("The cache directory or complete SHA-256 key is unavailable"));
            return;
        }
        if (!QDir().mkpath(cache.m_directory)) {
            this->fail(Diagnostic::Kind::Failed, QStringLiteral("directory-unavailable"),
                       QStringLiteral("Unable to create the preview cache directory"));
            return;
        }
        QSaveFile file(path);
        file.setDirectWriteFallback(false);
        if (!file.open(QIODevice::WriteOnly)) {
            this->fail(Diagnostic::Kind::Failed, QStringLiteral("file-open-failed"), file.errorString());
            return;
        }
        if (file.write(QByteArray(HeaderBytes, char(0))) != HeaderBytes) {
            this->fail(Diagnostic::Kind::Failed, QStringLiteral("write-failed"), file.errorString());
            return;
        }
        QCryptographicHash hash(QCryptographicHash::Sha256);
        {
            std::lock_guard<std::mutex> lock(mutex);
            stats.writeMs += elapsedMs(openingStart);
        }
        quint64 retainedBytes = 0;
        quint32 productCount = 0;
        while (!this->shouldStop()) {
            PreviewPtr preview;
            {
                std::unique_lock<std::mutex> lock(mutex);
                changed.wait_for(lock, std::chrono::milliseconds(25), [&] {
                    return stopping || finishing || !queue.empty();
                });
                if (stopping)
                    return;
                if (queue.empty()) {
                    if (finishing)
                        break;
                    continue;
                }
                preview = std::move(queue.front());
                queue.pop_front();
                queuedBytes -= preview->estimatedBytes;
            }
            changed.notify_all();
            const auto packetStart = Clock::now();
            if (productCount >= MaxProductCount) {
                this->fail(Diagnostic::Kind::Skipped, QStringLiteral("product-count-limit"),
                           QStringLiteral("Preview product count exceeds the cache format limit"),
                           productCount + 1, MaxProductCount, preview->productId);
                return;
            }
            const qint64 remaining = cache.m_limits.fileBytes - file.pos() - FooterBytes;
            const qint64 packetLimit = std::min(cache.m_limits.packetBytes, remaining);
            if (packetLimit <= 0) {
                this->fail(Diagnostic::Kind::Skipped, QStringLiteral("file-size-limit"),
                           QStringLiteral("Serialized preview data exceeds the disk cache file budget"),
                           quint64(file.pos() + FooterBytes), quint64(cache.m_limits.fileBytes), preview->productId);
                return;
            }
            QByteArray packet;
            BoundedBuffer output(&packet, packetLimit);
            output.open(QIODevice::WriteOnly);
            QDataStream stream(&output);
            configure(stream);
            const auto stop = [this] { return this->shouldStop(); };
            if (!writePreview(stream, *preview, stop)) {
                if (this->shouldStop())
                    return;
                const bool limitHit = output.limitExceeded();
                const bool fileLimit = remaining <= cache.m_limits.packetBytes;
                this->fail(limitHit ? Diagnostic::Kind::Skipped : Diagnostic::Kind::Failed,
                           limitHit ? (fileLimit ? QStringLiteral("file-size-limit") : QStringLiteral("packet-size-limit"))
                                    : QStringLiteral("invalid-snapshot"),
                           limitHit ? QStringLiteral("A preview packet exceeded the bounded serialization budget")
                                    : QStringLiteral("A preview snapshot has no valid mesh, too many elements, or invalid data"),
                           quint64(fileLimit ? file.pos() + output.attemptedSize() + FooterBytes : output.attemptedSize()),
                           quint64(fileLimit ? cache.m_limits.fileBytes : packetLimit), preview->productId);
                return;
            }
            output.close();
            QBuffer validation(&packet);
            validation.open(QIODevice::ReadOnly);
            QDataStream input(&validation);
            configure(input);
            Diagnostic detail{Diagnostic::Kind::Failed, QStringLiteral("invalid-snapshot"),
                              QStringLiteral("A preview packet failed validation before being written")};
            Statistics packetStats;
            PreviewPtr ignored;
            if (!readPreview(input, false, ignored, stop, retainedBytes, cache.m_limits, &detail, &packetStats)
                    || !validation.atEnd()) {
                if (!this->shouldStop())
                    this->fail(detail.kind, detail.code, detail.reason, detail.bytes, detail.limitBytes, preview->productId);
                return;
            }
            if (file.write(packet) != packet.size()) {
                this->fail(Diagnostic::Kind::Failed, QStringLiteral("write-failed"), file.errorString(),
                           quint64(file.pos()), quint64(cache.m_limits.fileBytes), preview->productId);
                return;
            }
            hash.addData(packet);
            ++productCount;
            {
                std::lock_guard<std::mutex> lock(mutex);
                stats.products = productCount;
                stats.instances += packetStats.instances;
                stats.triangles += packetStats.triangles;
                stats.decodedBytes = retainedBytes;
                stats.fileBytes = quint64(file.pos());
                stats.peakPacketBytes = std::max(stats.peakPacketBytes, quint64(packet.size()));
                stats.writeMs += elapsedMs(packetStart);
            }
        }
        if (this->shouldStop())
            return;
        if (productCount == 0) {
            this->fail(Diagnostic::Kind::Skipped, QStringLiteral("empty-preview"),
                       QStringLiteral("No valid temporary preview products were produced"));
            return;
        }
        const auto commitStart = Clock::now();
        // Version 2 puts the count at the end. Its checksum can therefore be
        // computed while streaming, without buffering or re-reading the file.
        QByteArray footer;
        QDataStream footerStream(&footer, QIODevice::WriteOnly);
        configure(footerStream);
        footerStream << productCount << quint8(stats.contentKind);
        if (file.write(footer) != footer.size()) {
            this->fail(Diagnostic::Kind::Failed, QStringLiteral("write-failed"), file.errorString());
            return;
        }
        hash.addData(footer);
        const qint64 fileSize = file.pos();
        if (!file.seek(0)) {
            this->fail(Diagnostic::Kind::Failed, QStringLiteral("write-failed"), file.errorString());
            return;
        }
        QDataStream header(&file);
        configure(header);
        header.writeRawData(CacheMagic, 8);
        header << CacheVersion << quint64(fileSize - HeaderBytes);
        const QByteArray checksum = hash.result();
        header.writeRawData(checksum.constData(), checksum.size());
        if (header.status() != QDataStream::Ok) {
            this->fail(Diagnostic::Kind::Failed, QStringLiteral("write-failed"), file.errorString());
            return;
        }
        if (this->shouldStop())
            return;
        if (!file.commit()) {
            this->fail(Diagnostic::Kind::Failed, QStringLiteral("commit-failed"), file.errorString());
            return;
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            committed = true;
            stats.fileBytes = quint64(fileSize);
            stats.writeMs += elapsedMs(commitStart);
        }
        cache.trimDirectory(path);
        reportDiagnostic(report, Diagnostic::Kind::Saved, QStringLiteral("saved"),
                         QStringLiteral("Temporary preview cache was committed atomically; final CAD is still imported normally"),
                         quint64(fileSize), quint64(cache.m_limits.fileBytes));
    }
};

PreviewCache::Writer::Writer(std::unique_ptr<Private> impl) : d(std::move(impl))
{
    d->thread = std::thread([state = d.get()] { state->run(); });
}

PreviewCache::Writer::~Writer()
{
    this->discard(QStringLiteral("writer-abandoned"), QStringLiteral("Cache writer was released before commit"));
}

bool PreviewCache::Writer::append(PreviewPtr preview)
{
    if (!preview) {
        d->fail(Diagnostic::Kind::Failed, QStringLiteral("invalid-snapshot"),
                QStringLiteral("A null preview packet cannot be cached"));
        return false;
    }
    if (preview->estimatedBytes > quint64(d->cache.m_limits.decodedBytes)) {
        d->fail(Diagnostic::Kind::Skipped, QStringLiteral("decoded-size-limit"),
                QStringLiteral("A detached preview packet already exceeds the cache decoded-memory budget"),
                quint64(preview->estimatedBytes), quint64(d->cache.m_limits.decodedBytes), preview->productId);
        return false;
    }
    const auto waitStart = Clock::now();
    bool waited = false;
    try {
        std::unique_lock<std::mutex> lock(d->mutex);
        // As with the display queue, one oversized packet may use an otherwise
        // empty queue. Its retained size was checked above, and the separate
        // per-packet budget also bounds the additional serialization buffer.
        while (!d->queue.empty() && (d->queue.size() >= 64
                || d->queuedBytes + preview->estimatedBytes > quint64(d->cache.m_limits.queuedBytes))) {
            if (d->stopping || d->finishing || canceled(d->isCanceled))
                return false;
            waited = true;
            d->changed.wait_for(lock, std::chrono::milliseconds(25));
        }
        if (d->stopping || d->finishing || canceled(d->isCanceled))
            return false;
        if (waited)
            d->stats.queueWaitMs += elapsedMs(waitStart);
        d->queuedBytes += preview->estimatedBytes;
        d->stats.peakQueuedBytes = std::max(d->stats.peakQueuedBytes, d->queuedBytes);
        d->queue.push_back(std::move(preview));
        lock.unlock();
        d->changed.notify_all();
        return true;
    }
    catch (const std::bad_alloc&) {
        d->fail(Diagnostic::Kind::Failed, QStringLiteral("out-of-memory"),
                QStringLiteral("Unable to queue one optional preview packet"));
        return false;
    }
}

bool PreviewCache::Writer::finish(const QString& revalidatedKey)
{
    if (revalidatedKey != d->key) {
        this->discard(QStringLiteral("source-changed"),
                      QStringLiteral("Source content or import settings changed before cache commit"));
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(d->mutex);
        d->finishing = true;
    }
    d->changed.notify_all();
    if (d->thread.joinable())
        d->thread.join();
    std::lock_guard<std::mutex> lock(d->mutex);
    return d->committed && !d->failed;
}

void PreviewCache::Writer::discard(const QString& code, const QString& reason)
{
    bool needsStop = false;
    {
        std::lock_guard<std::mutex> lock(d->mutex);
        needsStop = !d->done && !d->committed;
    }
    if (needsStop)
        d->fail(code == QStringLiteral("canceled") ? Diagnostic::Kind::Canceled : Diagnostic::Kind::Skipped, code, reason);
    if (d->thread.joinable())
        d->thread.join();
}

PreviewCache::Statistics PreviewCache::Writer::statistics() const
{
    std::lock_guard<std::mutex> lock(d->mutex);
    return d->stats;
}

bool PreviewCache::Writer::hasFailed() const
{
    std::lock_guard<std::mutex> lock(d->mutex);
    return d->failed;
}

PreviewCache::PreviewCache(QString directoryOverride)
    : PreviewCache(std::move(directoryOverride), Limits{})
{
}

PreviewCache::PreviewCache(QString directoryOverride, Limits limits)
    : m_directory(directoryOverride.isEmpty() ? directory() : std::move(directoryOverride)), m_limits(limits)
{
    m_limits.fileBytes = std::clamp(m_limits.fileBytes, qint64(HeaderBytes + FooterBytes), MaxFileBytes);
    m_limits.directoryBytes = std::clamp(m_limits.directoryBytes, m_limits.fileBytes, MaxDirectoryBytes);
    m_limits.decodedBytes = std::clamp(m_limits.decodedBytes, qint64(1), MaxDecodedBytes);
    m_limits.packetBytes = std::clamp(m_limits.packetBytes, qint64(1), MaxPacketBytes);
    m_limits.queuedBytes = std::clamp(m_limits.queuedBytes, qint64(1), MaxQueuedBytes);
}

const char* PreviewCache::contentKindName(ContentKind kind)
{
    return kind == ContentKind::ConversionPreview ? "conversion-preview" : "final-mesh-preview";
}

QString PreviewCache::directory()
{
    const QString overridePath = qEnvironmentVariable("MAYO_PREVIEW_CACHE_DIR");
    if (!overridePath.isEmpty())
        return QDir(overridePath).absolutePath();
    const QString base = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
    // Keep the directory so valid legacy entries can still be read. Their
    // content key already includes import settings, OCCT and application version.
    return base.isEmpty() ? QString() : QDir(base).filePath(QStringLiteral("mesh-preview-v1"));
}

QString PreviewCache::filePath(const QString& key) const
{
    if (m_directory.isEmpty() || !isSha256(key))
        return {};
    return QDir(m_directory).filePath(key.toLower() + QLatin1String(CacheExtension));
}

std::unique_ptr<PreviewCache::Writer> PreviewCache::createWriter(
        const QString& key, ContentKind kind, IsCanceled isCanceled, ReportDiagnostic report) const
{
    return std::unique_ptr<Writer>(new Writer(std::make_unique<Writer::Private>(
        *this, key, kind, std::move(isCanceled), std::move(report))));
}

bool PreviewCache::load(const QString& key, const Publish& publish, const IsCanceled& isCanceled,
                        const ReportDiagnostic& report, Statistics* statistics) const
{
    Statistics stats;
    const auto finishStats = [&] { if (statistics) *statistics = stats; };
    const auto reject = [&](Diagnostic::Kind kind, const QString& code, const QString& reason,
                            quint64 bytes = 0, quint64 limit = 0, quint64 productId = 0) {
        finishStats();
        reportDiagnostic(report, kind, code, reason, bytes, limit, productId);
        return false;
    };
    const QString path = this->filePath(key);
    if (path.isEmpty() || !publish)
        return reject(Diagnostic::Kind::Skipped, QStringLiteral("invalid-cache-key"),
                      QStringLiteral("The cache directory, SHA-256 key or preview publisher is unavailable"));
    if (canceled(isCanceled))
        return reject(Diagnostic::Kind::Canceled, QStringLiteral("canceled"), QStringLiteral("Cache read was canceled"));

    std::vector<PreviewPtr> decoded;
    try {
        QFile file(path);
        if (!file.exists())
            return reject(Diagnostic::Kind::Miss, QStringLiteral("not-found"), QStringLiteral("No preview cache exists for this source content and settings"));
        if (!file.open(QIODevice::ReadOnly))
            return reject(Diagnostic::Kind::Failed, QStringLiteral("file-open-failed"), file.errorString());
        stats.fileBytes = quint64(file.size());
        if (file.size() < HeaderBytes || file.size() > m_limits.fileBytes)
            return reject(Diagnostic::Kind::Failed, QStringLiteral("file-size-limit"),
                          QStringLiteral("Cache file is truncated or exceeds the disk file budget"), stats.fileBytes, quint64(m_limits.fileBytes));
        QDataStream header(&file);
        configure(header);
        std::array<char, 8> magic{};
        quint32 version = 0;
        quint64 payloadSize = 0;
        std::array<char, 32> expectedHash{};
        if (header.readRawData(magic.data(), int(magic.size())) != int(magic.size()))
            return reject(Diagnostic::Kind::Failed, QStringLiteral("header-invalid"), QStringLiteral("Cache header is truncated"));
        header >> version >> payloadSize;
        const bool legacy = version == 1 && QByteArray(magic.data(), 8) == QByteArray(LegacyCacheMagic, 8);
        const bool current = version == CacheVersion && QByteArray(magic.data(), 8) == QByteArray(CacheMagic, 8);
        if (header.readRawData(expectedHash.data(), int(expectedHash.size())) != int(expectedHash.size())
                || (!legacy && !current) || payloadSize != quint64(file.size() - HeaderBytes)
                || header.status() != QDataStream::Ok)
            return reject(Diagnostic::Kind::Failed, QStringLiteral("header-invalid"), QStringLiteral("Cache format, version or payload size is invalid"));

        const auto checksumStart = Clock::now();
        QCryptographicHash hash(QCryptographicHash::Sha256);
        while (!file.atEnd()) {
            if (canceled(isCanceled))
                return reject(Diagnostic::Kind::Canceled, QStringLiteral("canceled"), QStringLiteral("Cache checksum validation was canceled"));
            const QByteArray chunk = file.read(1024 * 1024);
            if (chunk.isEmpty() && file.error() != QFileDevice::NoError)
                return reject(Diagnostic::Kind::Failed, QStringLiteral("read-failed"), file.errorString());
            hash.addData(chunk);
        }
        stats.checksumMs = elapsedMs(checksumStart);
        if (hash.result() != QByteArray(expectedHash.data(), int(expectedHash.size())))
            return reject(Diagnostic::Kind::Failed, QStringLiteral("checksum-mismatch"), QStringLiteral("Cache payload checksum does not match"));

        quint32 count = 0;
        qint64 dataBegin = HeaderBytes;
        qint64 dataEnd = file.size();
        if (legacy) {
            file.seek(HeaderBytes);
            QDataStream countStream(&file);
            configure(countStream);
            countStream >> count;
            dataBegin += 4;
        }
        else {
            if (file.size() < HeaderBytes + FooterBytes || !file.seek(file.size() - FooterBytes))
                return reject(Diagnostic::Kind::Failed, QStringLiteral("footer-invalid"), QStringLiteral("Cache product count is missing"));
            QDataStream footer(&file);
            configure(footer);
            quint8 kind = 0;
            footer >> count >> kind;
            if ((kind != quint8(ContentKind::ConversionPreview) && kind != quint8(ContentKind::FinalSnapshot))
                    || footer.status() != QDataStream::Ok)
                return reject(Diagnostic::Kind::Failed, QStringLiteral("footer-invalid"), QStringLiteral("Cache preview kind is invalid"));
            stats.contentKind = ContentKind(kind);
            dataEnd -= FooterBytes;
        }
        Diagnostic detail{Diagnostic::Kind::Failed, QStringLiteral("payload-invalid"),
                          QStringLiteral("Cache geometry, indices, placements or numeric values are invalid")};
        const auto validationStart = Clock::now();
        if (!parsePayload(file, dataBegin, dataEnd, count, {}, isCanceled, m_limits, &detail, &stats)) {
            if (canceled(isCanceled))
                return reject(Diagnostic::Kind::Canceled, QStringLiteral("canceled"), QStringLiteral("Cache validation was canceled"));
            return reject(detail.kind, detail.code, detail.reason, detail.bytes, detail.limitBytes, detail.productId);
        }
        stats.validationMs = elapsedMs(validationStart);
        // The input file is streamed, while decoded packets have a separate
        // cumulative memory budget. Keep atomic publication on allocation/OCCT
        // failure: no product reaches the UI until this complete decode succeeds.
        const auto decodeStart = Clock::now();
        decoded.reserve(count);
        if (!parsePayload(file, dataBegin, dataEnd, count, [&](PreviewPtr preview) {
                decoded.push_back(std::move(preview));
                return true;
            }, isCanceled, m_limits, &detail)) {
            if (canceled(isCanceled))
                return reject(Diagnostic::Kind::Canceled, QStringLiteral("canceled"), QStringLiteral("Cache decoding was canceled"));
            return reject(detail.kind, detail.code, detail.reason, detail.bytes, detail.limitBytes, detail.productId);
        }
        stats.decodeMs = elapsedMs(decodeStart);
    }
    catch (const Standard_Failure& error) {
        return reject(Diagnostic::Kind::Failed, QStringLiteral("occt-error"),
                      QString::fromUtf8(error.GetMessageString() ? error.GetMessageString() : "OCCT cache decoding failed"));
    }
    catch (const std::bad_alloc&) {
        return reject(Diagnostic::Kind::Failed, QStringLiteral("out-of-memory"), QStringLiteral("Unable to allocate the bounded decoded preview"));
    }
    const auto publishStart = Clock::now();
    for (PreviewPtr& preview : decoded) {
        if (canceled(isCanceled) || !publish(std::move(preview)))
            return reject(Diagnostic::Kind::Canceled, QStringLiteral("publication-canceled"), QStringLiteral("Cached preview publication was canceled"));
    }
    stats.publishMs = elapsedMs(publishStart);
    finishStats();
    reportDiagnostic(report, Diagnostic::Kind::Hit, QStringLiteral("hit"),
                     QStringLiteral("Validated temporary preview loaded; final CAD is still imported normally"), stats.fileBytes, quint64(m_limits.fileBytes));
    return true;
}

bool PreviewCache::save(const QString& key, const std::vector<PreviewPtr>& previews,
                        const IsCanceled& isCanceled, const ReportDiagnostic& report) const
{
    try {
        auto writer = this->createWriter(key, ContentKind::FinalSnapshot, isCanceled, report);
        for (const PreviewPtr& preview : previews) {
            if (!writer->append(preview)) {
                writer->discard(QStringLiteral("canceled"), QStringLiteral("Preview cache collection stopped before commit"));
                return false;
            }
        }
        return writer->finish(key);
    }
    catch (const std::exception& error) {
        reportDiagnostic(report, Diagnostic::Kind::Failed, QStringLiteral("writer-start-failed"), QString::fromUtf8(error.what()));
        return false;
    }
}

void PreviewCache::trimDirectory(const QString& preservePath) const
{
    const QString preserveAbsolutePath = QFileInfo(preservePath).absoluteFilePath();
    const auto files = QDir(m_directory).entryInfoList(
        { QStringLiteral("*") + QLatin1String(CacheExtension) }, QDir::Files | QDir::NoSymLinks,
        QDir::Time | QDir::Reversed
    );
    qint64 total = 0;
    for (const QFileInfo& file : files) {
        if (isSha256(file.completeBaseName()))
            total += file.size();
    }

    for (const QFileInfo& file : files) {
        if (total <= m_limits.directoryBytes)
            break;

        if (isSha256(file.completeBaseName()) && file.absoluteFilePath() != preserveAbsolutePath
                && QFile::remove(file.absoluteFilePath()))
        {
            total -= file.size();
        }
    }
}

} // namespace Mayo
