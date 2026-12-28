#include "updateconfig.h"
#include "appconfig.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSettings>

namespace {

const qint64 kCheckIntervalSeconds = 24 * 3600;

} // namespace

bool UpdateConfig::autoCheckEnabled()
{
    QSettings ini(AppConfig::iniPath(), QSettings::IniFormat);
    return ini.value(QStringLiteral("Update/AutoCheck"), true).toBool();
}

void UpdateConfig::setAutoCheckEnabled(bool enabled)
{
    AppConfig::ensureIniDir();
    QSettings ini(AppConfig::iniPath(), QSettings::IniFormat);
    ini.setValue(QStringLiteral("Update/AutoCheck"), enabled);
}

qint64 UpdateConfig::lastCheckUtc()
{
    QSettings ini(AppConfig::iniPath(), QSettings::IniFormat);
    return ini.value(QStringLiteral("Update/LastCheck"), qint64(0)).toLongLong();
}

void UpdateConfig::setLastCheckUtc(qint64 seconds)
{
    AppConfig::ensureIniDir();
    QSettings ini(AppConfig::iniPath(), QSettings::IniFormat);
    ini.setValue(QStringLiteral("Update/LastCheck"), seconds);
}

bool UpdateConfig::isAutoCheckDue()
{
    if (!autoCheckEnabled())
        return false;

    const qint64 last = lastCheckUtc();
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    if (last <= 0)
        return true;
    // 系统时间被回拨时也允许重新检查，避免时间异常导致长时间不检查。
    if (last > now)
        return true;
    return (now - last) >= kCheckIntervalSeconds;
}

QString UpdateConfig::updateDir()
{
    return AppConfig::updateDir();
}

QString UpdateConfig::payloadFilePath()
{
    return QDir(updateDir()).filePath(QStringLiteral("payload.exe"));
}

QString UpdateConfig::updaterFilePath()
{
    return QDir(updateDir()).filePath(QStringLiteral("updater.exe"));
}

QString UpdateConfig::stateFilePath()
{
    return QDir(updateDir()).filePath(QStringLiteral("update-state.ini"));
}

bool UpdateConfig::writeState(const UpdateStateRecord &state)
{
    if (!QDir().mkpath(updateDir()))
        return false;

    QSettings ini(stateFilePath(), QSettings::IniFormat);
    ini.beginGroup(QStringLiteral("UpdateState"));
    ini.setValue(QStringLiteral("Target"), state.target);
    ini.setValue(QStringLiteral("Backup"), state.backup);
    ini.setValue(QStringLiteral("Payload"), state.payload);
    ini.setValue(QStringLiteral("Sha256"), state.sha256);
    ini.setValue(QStringLiteral("Phase"), state.phase);
    ini.setValue(QStringLiteral("Pid"), static_cast<uint>(state.pid));
    ini.endGroup();
    ini.sync();
    return ini.status() == QSettings::NoError;
}

bool UpdateConfig::readState(UpdateStateRecord *state)
{
    if (!state)
        return false;
    if (!QFileInfo::exists(stateFilePath()))
        return false;

    QSettings ini(stateFilePath(), QSettings::IniFormat);
    ini.beginGroup(QStringLiteral("UpdateState"));
    state->target = ini.value(QStringLiteral("Target")).toString();
    state->backup = ini.value(QStringLiteral("Backup")).toString();
    state->payload = ini.value(QStringLiteral("Payload")).toString();
    state->sha256 = ini.value(QStringLiteral("Sha256")).toString();
    state->phase = ini.value(QStringLiteral("Phase")).toString();
    state->pid = ini.value(QStringLiteral("Pid"), 0).toUInt();
    ini.endGroup();
    return !state->target.isEmpty();
}

void UpdateConfig::clearState()
{
    QFile::remove(stateFilePath());
}

QString UpdateConfig::uniqueBackupPath(const QString &targetPath)
{
    const QString stamp = QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss"));
    const QString base = targetPath + QStringLiteral(".bak-") + stamp + QStringLiteral("-")
                         + QString::number(QCoreApplication::applicationPid());
    QString candidate = QDir::toNativeSeparators(base);
    int suffix = 1;
    while (QFileInfo::exists(candidate)) {
        candidate = QDir::toNativeSeparators(base + QStringLiteral("-") + QString::number(suffix));
        ++suffix;
    }
    return candidate;
}
