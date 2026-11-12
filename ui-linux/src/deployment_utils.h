#pragma once

#include <QByteArray>
#include <QFile>
#include <QList>
#include <QString>

namespace DeploymentUtils {

// Validate the ELF header, not the host's architecture or the filename. A
// shared library must be ET_DYN; a CLI may be ET_EXEC or a PIE (ET_DYN).
inline bool isLinuxX64Elf(const QString &path, bool sharedLibrary)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return false;
    const QByteArray header = file.read(64);
    if (header.size() != 64 || header.left(4) != QByteArray("\x7f" "ELF", 4))
        return false;
    const auto byte = [&header](int index) -> unsigned { return static_cast<unsigned char>(header[index]); };
    const unsigned type = byte(16) | (byte(17) << 8);
    const unsigned machine = byte(18) | (byte(19) << 8);
    const unsigned version = byte(20) | (byte(21) << 8) | (byte(22) << 16) | (byte(23) << 24);
    const unsigned headerSize = byte(52) | (byte(53) << 8);
    return byte(4) == 2 && byte(5) == 1 && byte(6) == 1 && machine == 62 &&
           version == 1 && headerSize == 64 && (type == 3 || (!sharedLibrary && type == 2));
}

// Build metadata does not change release precedence. Keep the existing policy
// of comparing the release triplet independently of a prerelease suffix.
inline QList<int> releaseVersion(const QString &version)
{
    const QString base = version.section('+', 0, 0).section('-', 0, 0);
    QList<int> parts;
    for (const QString &part : base.split('.')) {
        bool valid = false;
        const int value = part.toInt(&valid);
        if (!valid || value < 0)
            return {};
        parts.append(value);
    }
    if (parts.size() != 3)
        return {};
    return parts;
}

} // namespace DeploymentUtils
