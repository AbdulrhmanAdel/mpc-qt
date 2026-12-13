#include "ziparchive.h"

#include <QtEndian>
#include <zlib.h>

namespace {
constexpr qsizetype endSize = 22, centralSize = 46, localSize = 30;

quint16 u16(const QByteArray &d, qsizetype at) { return qFromLittleEndian<quint16>(d.constData() + at); }
quint32 u32(const QByteArray &d, qsizetype at) { return qFromLittleEndian<quint32>(d.constData() + at); }
}

QList<ZipArchive::Entry> ZipArchive::entries(const QByteArray &zip)
{
    // The end record is last, followed only by an optional comment (< 64 KiB)
    qsizetype end = zip.size() - endSize;
    const qsizetype lowest = qMax<qsizetype>(0, end - 0xffff);
    while (end >= lowest && u32(zip, end) != 0x06054b50)
        end--;
    if (end < lowest)
        return {};

    QList<Entry> list;
    const int count = u16(zip, end + 10);
    qsizetype at = u32(zip, end + 16);
    for (int i = 0; i < count; i++) {
        if (at + centralSize > zip.size() || u32(zip, at) != 0x02014b50)
            return {};
        Entry e;
        e.flags = u16(zip, at + 8);
        e.method = u16(zip, at + 10);
        e.compressedSize = u32(zip, at + 20);
        e.size = u32(zip, at + 24);
        e.headerOffset = u32(zip, at + 42);
        const int nameLength = u16(zip, at + 28);
        e.name = QString::fromUtf8(zip.mid(at + centralSize, nameLength));
        at += centralSize + nameLength + u16(zip, at + 30) + u16(zip, at + 32);
        if (!e.name.endsWith('/'))
            list << e;
    }
    return list;
}

QByteArray ZipArchive::extract(const QByteArray &zip, const Entry &entry, quint32 maxSize)
{
    const qsizetype header = entry.headerOffset;
    if ((entry.flags & 1) || entry.size == 0 || entry.size > maxSize
            || header + localSize > zip.size() || u32(zip, header) != 0x04034b50)
        return {};
    const qsizetype start = header + localSize + u16(zip, header + 26) + u16(zip, header + 28);
    if (start + qsizetype(entry.compressedSize) > zip.size())
        return {};

    if (entry.method == 0)   // stored
        return entry.compressedSize == entry.size ? zip.mid(start, entry.size) : QByteArray();
    if (entry.method != 8)   // deflate
        return {};

    QByteArray out(entry.size, Qt::Uninitialized);
    z_stream stream = {};
    if (inflateInit2(&stream, -MAX_WBITS) != Z_OK)
        return {};
    stream.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(zip.constData() + start));
    stream.avail_in = entry.compressedSize;
    stream.next_out = reinterpret_cast<Bytef *>(out.data());
    stream.avail_out = entry.size;
    const int result = inflate(&stream, Z_FINISH);
    const bool complete = result == Z_STREAM_END && stream.total_out == entry.size;
    inflateEnd(&stream);
    return complete ? out : QByteArray();
}
