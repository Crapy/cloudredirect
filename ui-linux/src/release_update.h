#pragma once

// Self-update for the Flatpak app: pick a newer bundle from this project's
// GitHub releases. Pure functions, so they can be unit-tested.

#include "deployment_utils.h"

#include <QByteArray>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QRegularExpression>
#include <QString>

namespace ReleaseUpdate {

// The app only ever updates from this repository's releases.
inline const char *const kReleasesApi = "https://api.github.com/repos/Crapy/cloudredirect/releases";
inline const char *const kAppId = "org.cloudredirect.CloudRedirect";

struct Release {
    QString version;     // X.Y.Z, from the tag
    QString bundleName;  // the asset's file name
    QString bundleUrl;   // https://github.com/... download URL
    QString sha256Url;   // empty when the release has no <bundle>.sha256
    bool valid() const { return !bundleUrl.isEmpty(); }
};

inline bool isNewer(const QList<int> &a, const QList<int> &b)
{
    for (int i = 0; i < 3; ++i) {
        if (a[i] != b[i]) return a[i] > b[i];
    }
    return false;
}

// Downloads must come from GitHub itself (it redirects to its asset CDN).
inline bool isGitHubDownload(const QString &url)
{
    return url.startsWith(QLatin1String("https://github.com/"));
}

// The newest published release (not a draft or prerelease) that is strictly
// newer than currentVersion and carries an app bundle. Its asset is
// cloudredirect-X.Y.Z.flatpak (or cloudredirect.flatpak),
// optionally with a matching .sha256 asset.
inline Release pickUpdate(const QJsonArray &releases, const QString &currentVersion)
{
    const QList<int> current = DeploymentUtils::releaseVersion(currentVersion);
    if (current.size() != 3) return {};

    Release best;
    QList<int> bestVersion;
    for (const QJsonValue &value : releases) {
        const QJsonObject release = value.toObject();
        if (release.value("draft").toBool() || release.value("prerelease").toBool())
            continue;
        QString tag = release.value("tag_name").toString().trimmed();
        if (tag.startsWith('v') || tag.startsWith('V')) tag.remove(0, 1);
        if (tag.contains('-') || tag.contains('+')) continue;  // not a plain X.Y.Z
        const QList<int> version = DeploymentUtils::releaseVersion(tag);
        if (version.size() != 3 || !isNewer(version, current)) continue;
        if (!bestVersion.isEmpty() && !isNewer(version, bestVersion)) continue;

        const QString versioned = QString("cloudredirect-%1.%2.%3.flatpak")
                                      .arg(version[0]).arg(version[1]).arg(version[2]);
        const QString plain = QStringLiteral("cloudredirect.flatpak");
        Release candidate;
        candidate.version = QString("%1.%2.%3").arg(version[0]).arg(version[1]).arg(version[2]);
        QString plainUrl, plainSha, versionedSha;
        for (const QJsonValue &assetValue : release.value("assets").toArray()) {
            const QJsonObject asset = assetValue.toObject();
            const QString name = asset.value("name").toString();
            const QString url = asset.value("browser_download_url").toString();
            if (!isGitHubDownload(url)) continue;
            if (name.compare(versioned, Qt::CaseInsensitive) == 0) {
                candidate.bundleName = versioned;
                candidate.bundleUrl = url;
            } else if (name.compare(versioned + ".sha256", Qt::CaseInsensitive) == 0) {
                versionedSha = url;
            } else if (name.compare(plain, Qt::CaseInsensitive) == 0) {
                plainUrl = url;
            } else if (name.compare(plain + ".sha256", Qt::CaseInsensitive) == 0) {
                plainSha = url;
            }
        }
        if (candidate.valid()) {
            candidate.sha256Url = versionedSha;
        } else if (!plainUrl.isEmpty()) {
            candidate.bundleName = versioned;  // saved under the versioned name
            candidate.bundleUrl = plainUrl;
            candidate.sha256Url = plainSha;
        } else {
            continue;
        }
        best = candidate;
        bestVersion = version;
    }
    return best;
}

// The hash in a .sha256 file ("<hex>" or "<hex>  <name>"), lowercased, or
// empty when the file does not start with 64 hex digits.
inline QString parseSha256(const QByteArray &text)
{
    const QString first = QString::fromLatin1(text).trimmed().section(QRegularExpression("\\s+"), 0, 0).toLower();
    if (first.size() != 64) return {};
    for (const QChar c : first) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return {};
    }
    return first;
}

} // namespace ReleaseUpdate
