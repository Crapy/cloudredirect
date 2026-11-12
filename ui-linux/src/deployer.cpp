#include "deployer.h"
#include "utils.h"
#include "deployment_utils.h"
#include "deployment_store.h"
#include <QProcess>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTimer>
#include <QRegularExpression>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QCoreApplication>
#include <QTextStream>
#include <QProcessEnvironment>
#include <QSaveFile>
#include <QCryptographicHash>
#include <unistd.h>

static QString getSoVersion(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return QString();

    QByteArray data = f.readAll();
    f.close();
    if (data.size() < 20)
        return QString();

    const char* p = data.constData();
    const char* end = p + data.size() - 20;
    
    for (; p < end; ++p) {
        if (p[0] >= '0' && p[0] <= '9' &&
            p[1] == '.' &&
            p[2] >= '0' && p[2] <= '9' &&
            p[3] == '.' &&
            p[4] >= '0' && p[4] <= '9' &&
            p[5] == '+') {
            const char* start = p;
            const char* q = p + 6;
            int hexCount = 0;
            while (q < data.constData() + data.size() && 
                   ((*q >= '0' && *q <= '9') || (*q >= 'a' && *q <= 'f'))) {
                ++hexCount;
                ++q;
            }
            if (hexCount == 7) {
                if (q + 6 <= data.constData() + data.size() && 
                    strncmp(q, "-dirty", 6) == 0) {
                    q += 6;
                }
                return QString::fromLatin1(start, q - start);
            }
            if (strncmp(p + 6, "unknown", 7) == 0) {
                return QString::fromLatin1(start, 13);
            }
        }
    }

    return QString();
}

Deployer::Deployer(QObject *parent)
    : QObject(parent)
{
    checkPrerequisites();
    auto *timer = new QTimer(this);
    timer->setInterval(10000);
    connect(timer, &QTimer::timeout, this, &Deployer::refreshRuntimeStatus);
    timer->start();
}

bool Deployer::slssteamInstalled() const { return m_slssteamInstalled; }
bool Deployer::headcrabInstalled() const { return m_headcrabInstalled; }
bool Deployer::alreadyDeployed() const { return m_alreadyDeployed; }
bool Deployer::updateAvailable() const { return m_updateAvailable; }
bool Deployer::slsCloudBlocked() const { return m_slsCloudBlocked; }
QString Deployer::statusMessage() const { return m_statusMessage; }
QString Deployer::bundledVersion() const { return m_bundledVersion; }
QString Deployer::deployedVersion() const { return m_deployedVersion; }
QString Deployer::runtimeState() const { return m_runtimeState; }
QString Deployer::runtimeLabel() const
{
    if (m_runtimeState == "ready") return "Ready";
    if (m_runtimeState == "loaded") return "Loaded, not ready";
    if (m_runtimeState == "incompatible") return "Incompatible";
    if (m_runtimeState == "installed") return "Installed, not loaded";
    return "Not installed";
}

void Deployer::checkPrerequisites()
{
    QString home = realHomePath();

    QString slsDir = xdgDataHome() + "/SLSsteam";
    m_slssteamInstalled = QFile::exists(slsDir + "/SLSsteam.so");

    m_slsCloudBlocked = true;
    if (m_slssteamInstalled) {
        QStringList configPaths = {
            xdgConfigHome() + "/SLSsteam/config.yaml",
            home + "/.var/app/com.valvesoftware.Steam/.config/SLSsteam/config.yaml",
        };
        for (const auto &configPath : configPaths) {
            QFile f(configPath);
            if (!f.open(QIODevice::ReadOnly | QIODevice::Text))
                continue;
            QTextStream in(&f);
            while (!in.atEnd()) {
                QString line = in.readLine();
                QString trimmed = line.trimmed();
                if (trimmed.startsWith("DisableCloud")) {
                    int colonIdx = trimmed.indexOf(':');
                    if (colonIdx >= 0) {
                        QString value = trimmed.mid(colonIdx + 1).trimmed();
                        int commentIdx = value.indexOf('#');
                        if (commentIdx >= 0) value = value.left(commentIdx).trimmed();
                        if (value.compare("no", Qt::CaseInsensitive) == 0 ||
                            value.compare("false", Qt::CaseInsensitive) == 0 ||
                            value == "0") {
                            m_slsCloudBlocked = false;
                        }
                    }
                    break;
                }
            }
            f.close();
            break;
        }
    }

    QString crDir = crDataDir();
    m_soDeployPath = crDir + "/cloud_redirect.so";
    m_cliDeployPath = crDir + "/cloud_redirect_cli";

    m_soSourcePath.clear();
    m_cliSourcePath.clear();
    QString appDir = QCoreApplication::applicationDirPath();
    QString bundledSo = QProcessEnvironment::systemEnvironment().value("CR_BUNDLED_SO");
    QString bundledCli = QProcessEnvironment::systemEnvironment().value("CR_BUNDLED_CLI");

    if (!bundledSo.isEmpty() && QFile::exists(bundledSo))
        m_soSourcePath = bundledSo;
    else if (QFile::exists(appDir + "/cloud_redirect.so"))
        m_soSourcePath = appDir + "/cloud_redirect.so";
    else if (QFile::exists("/app/share/cloud_redirect/cloud_redirect.so"))
        m_soSourcePath = "/app/share/cloud_redirect/cloud_redirect.so";
    else if (QFile::exists(xdgDataHome() + "/cloud_redirect/cloud_redirect.so"))
        m_soSourcePath = xdgDataHome() + "/cloud_redirect/cloud_redirect.so";

    if (!bundledCli.isEmpty() && QFile::exists(bundledCli))
        m_cliSourcePath = bundledCli;
    else if (QFile::exists(appDir + "/cloud_redirect_cli"))
        m_cliSourcePath = appDir + "/cloud_redirect_cli";
    else if (QFile::exists("/app/share/cloud_redirect/cloud_redirect_cli"))
        m_cliSourcePath = "/app/share/cloud_redirect/cloud_redirect_cli";
    else if (QFile::exists(xdgDataHome() + "/cloud_redirect/cloud_redirect_cli"))
        m_cliSourcePath = xdgDataHome() + "/cloud_redirect/cloud_redirect_cli";

    m_alreadyDeployed = QFile::exists(m_soDeployPath) && QFile::exists(m_cliDeployPath);

    m_headcrabInstalled = false;
    QString steamSh;
    QString shPath1 = home + "/.local/share/Steam/steam.sh";
    QString shPath2 = home + "/.steam/steam/steam.sh";
    QString shPath3 = home + "/.var/app/com.valvesoftware.Steam/.local/share/Steam/steam.sh";
    if (QFile::exists(shPath1))
        steamSh = shPath1;
    else if (QFile::exists(shPath2))
        steamSh = shPath2;
    else if (QFile::exists(shPath3))
        steamSh = shPath3;

    if (!steamSh.isEmpty()) {
        QFile f(steamSh);
        if (f.open(QIODevice::ReadOnly | QIODevice::Text)) {
            QString content = f.readAll();
            f.close();
            if (content.contains("LD_AUDIT") && content.contains("SLSsteam.so"))
                m_headcrabInstalled = true;
        }
    }

    m_updateAvailable = false;
    m_bundledVersion = getSoVersion(m_soSourcePath);
    m_deployedVersion = getSoVersion(m_soDeployPath);
    
    if (m_alreadyDeployed && !m_soSourcePath.isEmpty() && !m_cliSourcePath.isEmpty()) {
        const QStringList sources = {m_soSourcePath, m_cliSourcePath};
        const QStringList destinations = {m_soDeployPath, m_cliDeployPath};
        for (int i = 0; i < sources.size(); ++i) {
            QFile source(sources[i]), destination(destinations[i]);
            if (source.open(QIODevice::ReadOnly) && destination.open(QIODevice::ReadOnly) &&
                QCryptographicHash::hash(source.readAll(), QCryptographicHash::Sha256) !=
                QCryptographicHash::hash(destination.readAll(), QCryptographicHash::Sha256))
                m_updateAvailable = true;
        }
    }

    refreshRuntimeStatus();
    emit checkCompleted();
}

void Deployer::refreshRuntimeStatus()
{
    if (m_diagnosticProcess) return;
    const bool soExists = QFile::exists(m_soDeployPath);
    const bool cliExists = QFile::exists(m_cliDeployPath);
    const bool previouslyDeployed = m_alreadyDeployed;
    m_alreadyDeployed = soExists && cliExists;
    if (m_alreadyDeployed != previouslyDeployed) emit checkCompleted();
    if (!soExists && !cliExists) {
        m_runtimeState = "not_installed";
        m_statusMessage = "Install the bundled Linux x86-64 binaries, then restart Steam.";
    } else if (!DeploymentUtils::isLinuxX64Elf(m_soDeployPath, true) ||
               !DeploymentUtils::isLinuxX64Elf(m_cliDeployPath, false)) {
        m_runtimeState = "incompatible";
        m_statusMessage = "The installed native pair is missing or is not Linux x86-64. Deploy the bundled pair with Steam closed.";
    } else {
        // File existence is not evidence of loading. The CLI verifies process
        // identity, mapped library and status produced by that running process.
        if (m_runtimeState == "not_installed" || m_runtimeState == "incompatible") {
            m_runtimeState = "installed";
            m_statusMessage = "Installed; checking whether Steam has loaded CloudRedirect.";
        }
        auto *process = new QProcess(this);
        m_diagnosticProcess = process;
        connect(process, &QProcess::finished, this, [this, process](int, QProcess::ExitStatus) {
            const QJsonDocument document = QJsonDocument::fromJson(process->readAllStandardOutput());
            const QJsonObject diagnostic = document.object();
            const QString state = diagnostic.value("state").toString();
            const QStringList states = {"not_installed", "installed", "loaded", "ready", "incompatible"};
            if (diagnostic.value("schema_version").toInt() == 1 && states.contains(state)) {
                m_runtimeState = state;
                m_statusMessage = diagnostic.value("message").toString();
                if (m_statusMessage.isEmpty()) m_statusMessage = runtimeLabel();
            } else {
                m_runtimeState = "installed";
                m_statusMessage = "Installed; runtime status could not be verified. Run cloud_redirect_cli --diagnose --json on the host.";
            }
            m_diagnosticProcess = nullptr;
            process->deleteLater();
            emit runtimeStatusChanged();
            emit statusMessageChanged();
        });
        connect(process, &QProcess::errorOccurred, this, [this, process](QProcess::ProcessError error) {
            if (error != QProcess::FailedToStart || m_diagnosticProcess != process) return;
            m_runtimeState = "installed";
            m_statusMessage = "Installed; the diagnostic CLI could not start on the host.";
            m_diagnosticProcess = nullptr;
            process->deleteLater();
            emit runtimeStatusChanged();
            emit statusMessageChanged();
        });
        if (inFlatpak())
            process->start("flatpak-spawn", {"--host", "--env=HOME=" + realHomePath(),
                "--env=XDG_CONFIG_HOME=" + xdgConfigHome(), "--env=XDG_DATA_HOME=" + xdgDataHome(),
                m_cliDeployPath, "--diagnose", "--json"});
        else
            process->start(m_cliDeployPath, {"--diagnose", "--json"});
        QTimer::singleShot(5000, process, [process]() {
            if (process->state() != QProcess::NotRunning) process->kill();
        });
    }
    emit runtimeStatusChanged();
    emit statusMessageChanged();
}

bool Deployer::requireSteamStopped()
{
    QProcess process;
    const QStringList args = {"-x", "steam"};
    if (inFlatpak()) process.start("flatpak-spawn", QStringList{"--host", "pgrep"} + args);
    else process.start("pgrep", args);
    if (!process.waitForFinished(5000) || process.exitStatus() != QProcess::NormalExit || process.exitCode() > 1) {
        process.kill();
        process.waitForFinished(1000);
        m_statusMessage = "Cannot verify that Steam is closed. Run the installer from a host terminal.";
        emit statusMessageChanged();
        return false;
    }
    if (process.exitCode() == 0) {
        m_statusMessage = "Close Steam before changing the installed native binaries.";
        emit statusMessageChanged();
        return false;
    }
    return true;
}

bool Deployer::deploy()
{
    if (!requireSteamStopped()) {
        emit deployCompleted(false);
        return false;
    }
    QString error;
    if (!installNativePair(m_soSourcePath, m_cliSourcePath, crDataDir(), error)) {
        m_statusMessage = error;
        emit statusMessageChanged();
        emit deployCompleted(false);
        return false;
    }
    m_alreadyDeployed = true;
    m_updateAvailable = false;
    m_runtimeState = "installed";
    m_deployedVersion = getSoVersion(m_soDeployPath);
    m_statusMessage = "Linux x86-64 binaries installed. Restart Steam to verify loading. Existing launch settings and save data were preserved.";
    emit statusMessageChanged();
    emit runtimeStatusChanged();
    emit checkCompleted();
    emit deployCompleted(true);
    return true;
}

bool Deployer::update()
{
    return deploy();
}

bool Deployer::undeploy()
{
    if (!requireSteamStopped()) return false;
    for (const QString &path : {m_soDeployPath, m_cliDeployPath}) {
        if ((QFile::exists(path) || QFileInfo(path).isSymbolicLink()) && !QFile::remove(path)) {
            m_statusMessage = "Could not remove " + path + ". No save data was removed.";
            emit statusMessageChanged();
            return false;
        }
    }
    m_alreadyDeployed = false;
    m_runtimeState = "not_installed";
    m_statusMessage = "CloudRedirect removed. Saved data and deployment backups were retained.";
    emit statusMessageChanged();
    emit runtimeStatusChanged();
    emit checkCompleted();
    return true;
}

bool Deployer::purgeAll()
{
    if (!undeploy()) return false;

    QString configDir = crConfigDir();
    QDir configQDir(configDir);
    if (configQDir.exists()) {
        configQDir.removeRecursively();
    }

    QString dataDir = crDataDir();
    QDir dataQDir(dataDir);
    if (dataQDir.exists()) {
        dataQDir.removeRecursively();
    }

    m_statusMessage = "All CloudRedirect data has been removed.";
    emit statusMessageChanged();
    emit checkCompleted();
    return true;
}
