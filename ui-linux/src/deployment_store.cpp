#include "deployment_store.h"
#include "deployment_utils.h"
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLockFile>
#include <QSaveFile>
#include <QUuid>
#include <cerrno>
#include <cstring>
#include <cstdio>
#include <unistd.h>

namespace {
QString digest(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return {};
    QCryptographicHash hash(QCryptographicHash::Sha256);
    if (!hash.addData(&file)) return {};
    return QString::fromLatin1(hash.result().toHex());
}

bool symlinkAt(const QString &target, const QString &path)
{
    return ::symlink(QFile::encodeName(target).constData(), QFile::encodeName(path).constData()) == 0;
}

bool atomicRename(const QString &from, const QString &to)
{
    return ::rename(QFile::encodeName(from).constData(), QFile::encodeName(to).constData()) == 0;
}
}

bool installNativePair(const QString &sourceSo, const QString &sourceCli,
                       const QString &dataDirectory, QString &error)
{
    if (!DeploymentUtils::isLinuxX64Elf(sourceSo, true) ||
        !DeploymentUtils::isLinuxX64Elf(sourceCli, false)) {
        error = "Both cloud_redirect.so and cloud_redirect_cli must be Linux x86-64 ELF binaries.";
        return false;
    }
    if (!QDir::isAbsolutePath(dataDirectory) || !QDir().mkpath(dataDirectory + "/releases")) {
        error = "Cannot create the CloudRedirect installation directory.";
        return false;
    }
    QLockFile lock(dataDirectory + "/deploy.lock");
    if (!lock.tryLock(0)) {
        error = "Another CloudRedirect deployment is running.";
        return false;
    }
    const QString soHash = digest(sourceSo);
    const QString cliHash = digest(sourceCli);
    if (soHash.isEmpty() || cliHash.isEmpty()) {
        error = "Cannot read both bundled native binaries.";
        return false;
    }
    const QString releaseName = soHash.left(16) + "-" + cliHash.left(16);
    const QString releaseDir = dataDirectory + "/releases/" + releaseName;
    const QStringList names = {"cloud_redirect.so", "cloud_redirect_cli"};
    const QStringList sources = {sourceSo, sourceCli};
    const QStringList hashes = {soHash, cliHash};
    if (QFileInfo::exists(releaseDir)) {
        if (digest(releaseDir + "/" + names[0]) != soHash ||
            digest(releaseDir + "/" + names[1]) != cliHash) {
            error = "Existing release files failed checksum validation; deployment was not changed.";
            return false;
        }
    } else {
        const QString stageDir = dataDirectory + "/releases/.stage-" + QUuid::createUuid().toString(QUuid::WithoutBraces);
        if (!QDir().mkpath(stageDir)) {
            error = "Cannot create a deployment staging directory.";
            return false;
        }
        bool staged = true;
        for (int i = 0; i < names.size(); ++i) {
            const QString path = stageDir + "/" + names[i];
            if (!QFile::copy(sources[i], path) || digest(path) != hashes[i] ||
                !QFile::setPermissions(path, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner |
                                            QFileDevice::ReadGroup | QFileDevice::ExeGroup |
                                            QFileDevice::ReadOther | QFileDevice::ExeOther)) {
                staged = false;
                break;
            }
        }
        if (!staged || !QDir().rename(stageDir, releaseDir)) {
            QDir(stageDir).removeRecursively();
            error = "Could not stage both native binaries; the previous installation is unchanged.";
            return false;
        }
    }

    const QString current = dataDirectory + "/current";
    const QFileInfo currentInfo(current);
    if (currentInfo.exists() && !currentInfo.isSymbolicLink()) {
        error = "The installation's current path is not a symlink; refusing to replace it.";
        return false;
    }
    const QString previous = currentInfo.isSymbolicLink() ? currentInfo.symLinkTarget() : QString();
    const QString backupDir = dataDirectory + "/deployment-backups/" +
        QDateTime::currentDateTimeUtc().toString("yyyyMMdd-HHmmss-zzz") + "-" +
        QUuid::createUuid().toString(QUuid::WithoutBraces).left(8);
    if (!QDir().mkpath(backupDir)) {
        error = "Cannot create a deployment backup; the previous installation is unchanged.";
        return false;
    }
    QSaveFile record(backupDir + "/previous-current.txt");
    if (!record.open(QIODevice::WriteOnly) || record.write(previous.toUtf8()) < 0 || !record.commit()) {
        error = "Cannot record the previous release; deployment was not changed.";
        return false;
    }

    // First deployment migrates legacy regular files to aliases. Steam must
    // already be stopped by the caller; failures restore every moved file.
    QStringList migrated;
    QStringList created;
    auto restoreAliases = [&]() {
        for (const QString &name : created) QFile::remove(dataDirectory + "/" + name);
        for (const QString &name : migrated) QFile::rename(backupDir + "/" + name, dataDirectory + "/" + name);
    };
    for (const QString &name : names) {
        const QString path = dataDirectory + "/" + name;
        const QFileInfo info(path);
        if (info.isSymbolicLink() && info.symLinkTarget() == dataDirectory + "/current/" + name)
            continue;
        if (info.exists() || info.isSymbolicLink()) {
            if (!QFile::rename(path, backupDir + "/" + name)) {
                restoreAliases();
                error = "Cannot back up existing native binaries; deployment was rolled back.";
                return false;
            }
            migrated.append(name);
        }
        if (!symlinkAt("current/" + name, path)) {
            restoreAliases();
            error = "Cannot create native binary aliases; deployment was rolled back.";
            return false;
        }
        created.append(name);
    }

    // Use the same rollback metadata as the command-line installer, so an
    // installation performed through the UI can also be restored from a tty.
    QJsonObject metadata;
    metadata["previous_current"] = previous;
    metadata["legacy"] = QJsonArray::fromStringList(migrated);
    metadata["created_aliases"] = QJsonArray::fromStringList(created);
    metadata["launcher"] = QJsonValue::Null;
    QSaveFile rollbackRecord(backupDir + "/deployment.json");
    const QByteArray rollbackJson = QJsonDocument(metadata).toJson();
    if (!rollbackRecord.open(QIODevice::WriteOnly) ||
        rollbackRecord.write(rollbackJson) != rollbackJson.size() || !rollbackRecord.commit()) {
        restoreAliases();
        error = "Cannot save rollback metadata; the previous installation was restored.";
        return false;
    }

    const QString next = dataDirectory + "/.current-" + QUuid::createUuid().toString(QUuid::WithoutBraces);
    if (!symlinkAt("releases/" + releaseName, next) || !atomicRename(next, current)) {
        QFile::remove(next);
        restoreAliases();
        error = "Cannot activate the release; the previous installation was restored.";
        return false;
    }
    return true;
}
