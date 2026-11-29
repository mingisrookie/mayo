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
#include <limits>
#include <new>
#include <unordered_map>
#include <utility>

namespace Mayo {
namespace {

constexpr char CacheMagic[] = "MAYOPRV1";
constexpr quint32 CacheVersion = 1;
constexpr int HeaderBytes = 8 + 4 + 8 + 32;
constexpr quint32 MaxProductCount = 100000;
constexpr quint32 MaxFaceCount = 1000000;
constexpr quint32 MaxElementCount = 8000000;
constexpr quint32 MaxInstanceCount = 1000000;
constexpr char CacheExtension[] = ".mpreview";

using PreviewPtr = PreviewCache::PreviewPtr;
using OptionalColor = std::optional<Quantity_ColorRGBA>;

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
    explicit BoundedBuffer(QByteArray* bytes) : QBuffer(bytes) {}

protected:
    qint64 writeData(const char* data, qint64 size) override
    {
        if (size < 0 || this->pos() > PreviewCache::MaxFileBytes - HeaderBytes - size)
            return -1;

        return QBuffer::writeData(data, size);
    }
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
        const PreviewCache::IsCanceled& isCanceled, quint64& retainedBytes)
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
        if (retainedBytes + packetBytes > quint64(PreviewCache::MaxFileBytes))
            return false;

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
    if (preview) {
        preview->shape = compound;
        preview->estimatedBytes = std::size_t(packetBytes);
        output = std::move(preview);
    }

    return stream.status() == QDataStream::Ok;
}

bool parsePayload(
        const QByteArray& payload, const PreviewCache::Publish& publish,
        const PreviewCache::IsCanceled& isCanceled)
{
    QBuffer buffer;
    buffer.setData(payload);
    buffer.open(QIODevice::ReadOnly);
    QDataStream stream(&buffer);
    configure(stream);
    quint32 count = 0;
    stream >> count;
    if (count == 0 || count > MaxProductCount)
        return false;

    quint64 retainedBytes = 0;
    for (quint32 i = 0; i < count; ++i) {
        PreviewPtr preview;
        if (!readPreview(stream, bool(publish), preview, isCanceled, retainedBytes))
            return false;

        if (publish && !publish(std::move(preview)))
            return false;
    }

    return stream.status() == QDataStream::Ok && buffer.atEnd() && !canceled(isCanceled);
}

} // namespace

PreviewCache::PreviewCache(QString directoryOverride)
    : m_directory(directoryOverride.isEmpty() ? directory() : std::move(directoryOverride))
{
}

QString PreviewCache::directory()
{
    const QString overridePath = qEnvironmentVariable("MAYO_PREVIEW_CACHE_DIR");
    if (!overridePath.isEmpty())
        return QDir(overridePath).absolutePath();

    const QString base = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
    return base.isEmpty() ? QString() : QDir(base).filePath(QStringLiteral("mesh-preview-v1"));
}

QString PreviewCache::filePath(const QString& key) const
{
    if (m_directory.isEmpty() || !isSha256(key))
        return {};

    return QDir(m_directory).filePath(key.toLower() + QLatin1String(CacheExtension));
}

bool PreviewCache::load(const QString& key, const Publish& publish, const IsCanceled& isCanceled) const
{
    const QString path = this->filePath(key);
    if (path.isEmpty() || !publish || canceled(isCanceled))
        return false;

    std::vector<PreviewPtr> decoded;
    try {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly) || file.size() < HeaderBytes || file.size() > MaxFileBytes)
            return false;

        const QByteArray bytes = file.read(MaxFileBytes + 1);
        if (bytes.size() > MaxFileBytes || bytes.size() != file.size() || canceled(isCanceled))
            return false;

        QDataStream header(bytes);
        configure(header);
        std::array<char, 8> magic{};
        quint32 version = 0;
        quint64 payloadSize = 0;
        std::array<char, 32> checksum{};
        if (header.readRawData(magic.data(), int(magic.size())) != int(magic.size()))
            return false;

        header >> version >> payloadSize;
        if (header.readRawData(checksum.data(), int(checksum.size())) != int(checksum.size())
                || QByteArray(magic.data(), int(magic.size())) != QByteArray(CacheMagic, 8)
                || version != CacheVersion || payloadSize != quint64(bytes.size() - HeaderBytes)
                || header.status() != QDataStream::Ok)
        {
            return false;
        }

        const QByteArray payload = QByteArray::fromRawData(bytes.constData() + HeaderBytes, int(payloadSize));
        if (QCryptographicHash::hash(payload, QCryptographicHash::Sha256)
                != QByteArray(checksum.data(), int(checksum.size())))
        {
            return false;
        }

        // A valid checksum alone is insufficient: validate all indices, sizes,
        // placements and floating point values before publishing any geometry.
        if (!parsePayload(payload, {}, isCanceled))
            return false;

        // Decode fully before publication as well: allocation/OCCT failures must
        // be ordinary cache misses, with no earlier packets already in the UI.
        // parsePayload bounds the cumulative retained snapshot memory to 128 MiB.
        if (!parsePayload(payload, [&](PreviewPtr preview) {
                decoded.push_back(std::move(preview));
                return true;
            }, isCanceled))
        {
            return false;
        }
    }
    catch (const Standard_Failure&) {
        return false;
    }
    catch (const std::bad_alloc&) {
        return false;
    }

    // File bytes and decode temporaries have been released before the publisher
    // takes ownership. Callback failures are controlled cancellation; exceptions
    // belong to the caller's queue/UI lifecycle, not to cache decoding.
    for (PreviewPtr& preview : decoded) {
        if (canceled(isCanceled) || !publish(std::move(preview)))
            return false;
    }

    return true;
}

bool PreviewCache::save(
        const QString& key, const std::vector<PreviewPtr>& previews, const IsCanceled& isCanceled) const
{
    const QString path = this->filePath(key);
    if (path.isEmpty() || previews.empty() || previews.size() > MaxProductCount || canceled(isCanceled))
        return false;

    try {
        QByteArray payload;
        BoundedBuffer buffer(&payload);
        buffer.open(QIODevice::WriteOnly);
        QDataStream stream(&buffer);
        configure(stream);
        stream << quint32(previews.size());
        for (const PreviewPtr& preview : previews) {
            if (!preview || !writePreview(stream, *preview, isCanceled))
                return false;
        }

        buffer.close();
        if (payload.size() + HeaderBytes > MaxFileBytes || !parsePayload(payload, {}, isCanceled))
            return false;

        if (!QDir().mkpath(m_directory) || canceled(isCanceled))
            return false;

        QSaveFile file(path);
        file.setDirectWriteFallback(false);
        if (!file.open(QIODevice::WriteOnly))
            return false;

        QDataStream output(&file);
        configure(output);
        output.writeRawData(CacheMagic, 8);
        output << CacheVersion << quint64(payload.size());
        const QByteArray checksum = QCryptographicHash::hash(payload, QCryptographicHash::Sha256);
        output.writeRawData(checksum.constData(), checksum.size());
        if (output.writeRawData(payload.constData(), payload.size()) != payload.size()
                || output.status() != QDataStream::Ok || canceled(isCanceled))
        {
            file.cancelWriting();
            return false;
        }

        if (!file.commit())
            return false;

        this->trimDirectory(path);
        return true;
    }
    catch (const Standard_Failure&) {
        return false;
    }
    catch (const std::bad_alloc&) {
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
        if (total <= MaxDirectoryBytes)
            break;

        if (isSha256(file.completeBaseName()) && file.absoluteFilePath() != preserveAbsolutePath
                && QFile::remove(file.absoluteFilePath()))
        {
            total -= file.size();
        }
    }
}

} // namespace Mayo
