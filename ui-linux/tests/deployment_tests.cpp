#include "deployment_store.h"
#include "deployment_utils.h"
#include "release_update.h"
#include <QJsonDocument>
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

static QJsonArray releases(const char *json)
{
    const QJsonDocument doc = QJsonDocument::fromJson(QByteArray(json));
    require(doc.isArray(), "fixture is not a JSON array");
    return doc.array();
}

static void releaseUpdateTests()
{
    using ReleaseUpdate::pickUpdate;
    // Shape of the GitHub releases API: newest first, but don't rely on order.
    const QJsonArray list = releases(R"([
      {"tag_name":"v2.7.0-beta","prerelease":true,"draft":false,
       "assets":[{"name":"cloudredirect-2.7.0.flatpak","browser_download_url":"https://github.com/Crapy/cloudredirect/releases/download/v2.7.0-beta/cloudredirect-2.7.0.flatpak"}]},
      {"tag_name":"v2.6.10","draft":true,"prerelease":false,
       "assets":[{"name":"cloudredirect-2.6.10.flatpak","browser_download_url":"https://github.com/Crapy/cloudredirect/releases/download/v2.6.10/cloudredirect-2.6.10.flatpak"}]},
      {"tag_name":"v2.6.9","draft":false,"prerelease":false,
       "assets":[{"name":"CloudRedirect.exe","browser_download_url":"https://github.com/Crapy/cloudredirect/releases/download/v2.6.9/CloudRedirect.exe"}]},
      {"tag_name":"v2.6.8","draft":false,"prerelease":false,
       "assets":[{"name":"cloudredirect-2.6.8.flatpak","browser_download_url":"https://github.com/Crapy/cloudredirect/releases/download/v2.6.8/cloudredirect-2.6.8.flatpak"},
                 {"name":"cloudredirect-2.6.8.flatpak.sha256","browser_download_url":"https://github.com/Crapy/cloudredirect/releases/download/v2.6.8/cloudredirect-2.6.8.flatpak.sha256"}]},
      {"tag_name":"v2.6.7","draft":false,"prerelease":false,
       "assets":[{"name":"cloudredirect-2.6.7.flatpak","browser_download_url":"https://github.com/Crapy/cloudredirect/releases/download/v2.6.7/cloudredirect-2.6.7.flatpak"}]}
    ])");

    // Draft, prerelease and bundle-less releases are skipped; the newest real one wins.
    auto r = pickUpdate(list, "2.6.7+abc1234");
    require(r.valid() && r.version == "2.6.8", "2.6.8 bundle not picked over 2.6.7");
    require(r.bundleName == "cloudredirect-2.6.8.flatpak", "wrong bundle name");
    require(r.sha256Url.endsWith("cloudredirect-2.6.8.flatpak.sha256"), "checksum asset not found");
    // Same or newer than every release: nothing to do.
    require(!pickUpdate(list, "2.6.8").valid(), "same version offered as an update");
    require(!pickUpdate(list, "2.7.1").valid(), "older release offered as an update");
    require(!pickUpdate(list, "garbage").valid(), "unparseable current version accepted");
    // A release without a checksum is still usable.
    r = pickUpdate(list, "2.6.6");
    require(r.version == "2.6.8", "newest release not preferred");
    r = pickUpdate(releases(R"([{"tag_name":"2.6.8","assets":[
        {"name":"cloudredirect-2.6.8.flatpak","browser_download_url":"https://github.com/Crapy/cloudredirect/releases/download/2.6.8/x.flatpak"}]}])"), "2.6.7");
    require(r.valid() && r.sha256Url.isEmpty(), "tag without v or missing checksum rejected");
    // The unversioned bundle name is accepted and saved under the versioned one.
    r = pickUpdate(releases(R"([{"tag_name":"v2.6.8","assets":[
        {"name":"cloudredirect.flatpak","browser_download_url":"https://github.com/Crapy/cloudredirect/releases/download/v2.6.8/cloudredirect.flatpak"}]}])"), "2.6.7");
    require(r.valid() && r.bundleName == "cloudredirect-2.6.8.flatpak", "plain bundle name rejected");
    // Downloads only from GitHub over HTTPS.
    require(!pickUpdate(releases(R"([{"tag_name":"v2.6.8","assets":[
        {"name":"cloudredirect-2.6.8.flatpak","browser_download_url":"http://github.com/x.flatpak"}]}])"), "2.6.7").valid(),
            "plain-HTTP download accepted");
    require(!pickUpdate(releases(R"([{"tag_name":"v2.6.8","assets":[
        {"name":"cloudredirect-2.6.8.flatpak","browser_download_url":"https://example.com/x.flatpak"}]}])"), "2.6.7").valid(),
            "non-GitHub download accepted");

    const QByteArray hex = "3f786850e387550fdab836ed7e6dc881de23001b3f786850e387550fdab836ed";
    require(ReleaseUpdate::parseSha256(hex) == QString::fromLatin1(hex), "bare hash rejected");
    require(ReleaseUpdate::parseSha256(hex.toUpper() + "  cloudredirect-2.6.8.flatpak\n") == QString::fromLatin1(hex),
            "sha256sum line rejected");
    require(ReleaseUpdate::parseSha256("abc").isEmpty(), "short hash accepted");
    require(ReleaseUpdate::parseSha256(QByteArray(64, 'g')).isEmpty(), "non-hex hash accepted");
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
    releaseUpdateTests();
    std::puts("Deployment, version and update tests passed.");
}
