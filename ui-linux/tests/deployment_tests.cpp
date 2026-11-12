#include "deployment_store.h"
#include "deployment_utils.h"
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <cstdlib>
#include <cstdio>

static void require(bool condition, const char *message)
{
    if (!condition) { std::fprintf(stderr, "%s\n", message); std::exit(1); }
}

static QByteArray read(const QString &path)
{
    QFile file(path);
    require(file.open(QIODevice::ReadOnly), "read failed");
    return file.readAll();
}

static void write(const QString &path, const QByteArray &data)
{
    QFile file(path);
    require(file.open(QIODevice::WriteOnly), "write failed");
    require(file.write(data) == data.size(), "short write");
}

static QByteArray elf(char marker, unsigned char elfClass = 2, unsigned char machine = 62, unsigned char type = 3)
{
    QByteArray data(65, '\0');
    data.replace(0, 4, QByteArray("\x7f" "ELF", 4));
    data[4] = elfClass; data[5] = 1; data[6] = 1;
    data[16] = type; data[18] = machine; data[20] = 1; data[52] = 64; data[64] = marker;
    return data;
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    require(DeploymentUtils::releaseVersion("2.6.5+bc5e38a") == QList<int>({2,6,5}), "build metadata changed release version");
    require(DeploymentUtils::releaseVersion("2.6.5-private+1234567") == QList<int>({2,6,5}), "prerelease parsing failed");
    require(DeploymentUtils::releaseVersion("2.6.bad").isEmpty(), "invalid version accepted");
    QTemporaryDir temporary;
    require(temporary.isValid(), "temp dir failed");
    const QString so = temporary.path() + "/source.so";
    const QString cli = temporary.path() + "/source-cli";
    const QString data = temporary.path() + "/install";
    const QString installedSo = data + "/cloud_redirect.so";
    const QString installedCli = data + "/cloud_redirect_cli";
    QDir().mkpath(data);
    write(installedSo, "legacy-so"); write(installedCli, "legacy-cli");
    write(so, elf('a')); write(cli, elf('b', 1));
    QString error;
    require(!installNativePair(so, cli, data, error), "32-bit CLI accepted");
    require(read(installedSo) == "legacy-so" && read(installedCli) == "legacy-cli", "invalid pair damaged previous install");
    write(cli, elf('b', 2, 183));
    require(!installNativePair(so, cli, data, error), "AArch64 CLI accepted");
    write(cli, elf('b', 2, 62, 2));
    require(installNativePair(so, cli, data, error), "valid pair failed installation");
    require(read(installedSo) == elf('a') && read(installedCli) == elf('b', 2, 62, 2), "installed pair differs");
    const QString firstRelease = QFileInfo(data + "/current").symLinkTarget();
    require(QFileInfo(installedSo).isSymbolicLink() && QFileInfo(installedCli).isSymbolicLink(), "stable aliases missing");
    write(so, elf('c')); write(cli, elf('d'));
    require(installNativePair(so, cli, data, error), "second pair failed installation");
    require(read(installedSo) == elf('c') && read(installedCli) == elf('d'), "pair update failed");
    require(read(firstRelease + "/cloud_redirect.so") == elf('a'), "previous release was overwritten");
    // An interrupted or corrupted staging directory must not become active.
    const QString activeRelease = QFileInfo(data + "/current").symLinkTarget();
    write(activeRelease + "/cloud_redirect_cli", "corrupt");
    require(!installNativePair(so, cli, data, error), "corrupt existing release accepted");
    require(QFileInfo(data + "/current").symLinkTarget() == activeRelease, "validation failure switched releases");
    std::puts("Deployment and version tests passed.");
}
