#ifndef ZIPARCHIVE_H
#define ZIPARCHIVE_H
// Just enough of the zip format to read downloaded subtitle archives from
// memory (stored and deflated entries; no zip64, no encryption).

#include <QByteArray>
#include <QList>
#include <QString>

namespace ZipArchive {

struct Entry {
    QString name;               // as stored; never use it as a path to write to
    quint16 flags = 0;
    quint16 method = 0;
    quint32 compressedSize = 0;
    quint32 size = 0;
    quint32 headerOffset = 0;
};

// The files in the archive; empty if it is not a readable zip
QList<Entry> entries(const QByteArray &zip);
// Contents of one entry; empty if unsupported, damaged or larger than maxSize
QByteArray extract(const QByteArray &zip, const Entry &entry, quint32 maxSize);

}

#endif // ZIPARCHIVE_H
