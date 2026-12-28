#ifdef _WIN32
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef _WIN32_WINNT
#    define _WIN32_WINNT 0x0601
#  endif
#  include <windows.h>
#  include <sddl.h>
#endif

#include "updatecore.h"
#include "appconfig.h"
#include "elevation.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QRandomGenerator>
#include <QSettings>
#include <QStringList>

namespace {

bool parseParts(const QString &text, QVector<int> *parts)
{
    QString value = text.trimmed();
    if (value.startsWith(QLatin1Char('v')) || value.startsWith(QLatin1Char('V')))
        value.remove(0, 1);
    value = value.trimmed();
    if (value.isEmpty())
        return false;

    const QStringList segments = value.split(QLatin1Char('.'));
    if (segments.isEmpty() || segments.size() > 6)
        return false;

    QVector<int> result;
    result.reserve(segments.size());
    for (const QString &segment : segments) {
        if (segment.isEmpty() || segment.size() > 9)
            return false;
        for (const QChar ch : segment) {
            if (!ch.isDigit())
                return false;
        }
        bool ok = false;
        const int number = segment.toInt(&ok);
        if (!ok || number < 0)
            return false;
        result.append(number);
    }

    if (parts)
        *parts = result;
    return true;
}

} // namespace

QString AppVersion::current()
{
    return QStringLiteral(BGASSISTANT_VERSION);
}

bool AppVersion::parse(const QString &text, QVector<int> *parts)
{
    return parseParts(text, parts);
}

int AppVersion::compare(const QString &left, const QString &right)
{
    QVector<int> leftParts;
    QVector<int> rightParts;
    if (!parseParts(left, &leftParts) || !parseParts(right, &rightParts))
        return 0;

    const int count = qMax(leftParts.size(), rightParts.size());
    for (int i = 0; i < count; ++i) {
        const int l = i < leftParts.size() ? leftParts.at(i) : 0;
        const int r = i < rightParts.size() ? rightParts.at(i) : 0;
        if (l < r)
            return -1;
        if (l > r)
            return 1;
    }
    return 0;
}

bool AppVersion::isNewer(const QString &candidate, const QString &baseline)
{
    QVector<int> candidateParts;
    QVector<int> baselineParts;
    if (!parseParts(candidate, &candidateParts) || !parseParts(baseline, &baselineParts))
        return false;
    return compare(candidate, baseline) > 0;
}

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

bool UpdateConfig::setLastCheckUtc(qint64 seconds)
{
    if (!AppConfig::ensureIniDir())
        return false;
    QSettings ini(AppConfig::iniPath(), QSettings::IniFormat);
    ini.setValue(QStringLiteral("Update/LastCheck"), seconds);
    ini.sync();
    return ini.status() == QSettings::NoError;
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

#ifdef _WIN32
namespace {

std::wstring toWide(const QString &text)
{
    return QDir::toNativeSeparators(text).toStdWString();
}

QString winErrorText(DWORD code)
{
    wchar_t *buffer = nullptr;
    const DWORD length =
        FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM
                           | FORMAT_MESSAGE_IGNORE_INSERTS,
                       nullptr, code, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
                       reinterpret_cast<LPWSTR>(&buffer), 0, nullptr);
    QString text;
    if (length > 0 && buffer)
        text = QString::fromWCharArray(buffer, int(length)).trimmed();
    if (buffer)
        LocalFree(buffer);
    if (text.isEmpty())
        text = QStringLiteral("错误码 %1").arg(code);
    return text;
}

QString pathHash(const QString &normalizedPath)
{
    const QByteArray digest =
        QCryptographicHash::hash(normalizedPath.toLower().toUtf8(), QCryptographicHash::Sha256).toHex();
    return QString::fromLatin1(digest.left(24));
}

// 允许同一会话内不同完整性级别的 BG Assistant 进程（例如 UAC 提权前后）互相打开同步对象。
SECURITY_ATTRIBUTES *buildSharedSecurityAttributes(PSECURITY_DESCRIPTOR *descriptorOut)
{
    static SECURITY_ATTRIBUTES attributes = {};
    static PSECURITY_DESCRIPTOR descriptor = nullptr;
    static bool initialized = false;
    if (!initialized) {
        initialized = true;
        attributes.nLength = sizeof(attributes);
        attributes.bInheritHandle = FALSE;
        // SYSTEM / Administrators / Authenticated Users 完全控制。
        if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
                L"D:(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;AU)", SDDL_REVISION_1,
                &descriptor, nullptr)) {
            attributes.lpSecurityDescriptor = descriptor;
        }
    }
    if (descriptorOut)
        *descriptorOut = descriptor;
    return &attributes;
}

HANDLE createNamedEventInternal(const std::wstring &name, BOOL manualReset, BOOL initialState)
{
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    SECURITY_ATTRIBUTES *attributes = buildSharedSecurityAttributes(&descriptor);
    return CreateEventW(attributes, manualReset, initialState, name.c_str());
}

HANDLE createNamedMutexInternal(const std::wstring &name)
{
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    SECURITY_ATTRIBUTES *attributes = buildSharedSecurityAttributes(&descriptor);
    return CreateMutexW(attributes, FALSE, name.c_str());
}

} // namespace
#endif

UpdateLaunchLock::UpdateLaunchLock() = default;

UpdateLaunchLock::~UpdateLaunchLock()
{
    release();
}

bool UpdateLaunchLock::acquire(const QString &targetExePath, QString *errorOut, int timeoutMs)
{
    if (errorOut)
        errorOut->clear();
    release();

#ifdef _WIN32
    const QString name = UpdateGate::launchMutexNameFor(targetExePath);
    const std::wstring wideName = name.toStdWString();
    HANDLE handle = createNamedMutexInternal(wideName);
    if (!handle) {
        if (errorOut)
            *errorOut = QStringLiteral("无法创建更新同步锁：%1").arg(winErrorText(GetLastError()));
        return false;
    }

    const DWORD waitResult = WaitForSingleObject(handle, timeoutMs > 0 ? DWORD(timeoutMs) : INFINITE);
    if (waitResult == WAIT_OBJECT_0 || waitResult == WAIT_ABANDONED) {
        m_handle = handle;
        return true;
    }

    const DWORD error = GetLastError();
    CloseHandle(handle);
    if (errorOut) {
        *errorOut = waitResult == WAIT_TIMEOUT
                        ? QStringLiteral("等待更新同步锁超时。")
                        : QStringLiteral("获取更新同步锁失败：%1").arg(winErrorText(error));
    }
    return false;
#else
    Q_UNUSED(targetExePath)
    Q_UNUSED(timeoutMs)
    if (errorOut)
        *errorOut = QStringLiteral("仅支持 Windows。");
    return false;
#endif
}

void UpdateLaunchLock::release()
{
#ifdef _WIN32
    if (m_handle) {
        ReleaseMutex(static_cast<HANDLE>(m_handle));
        CloseHandle(static_cast<HANDLE>(m_handle));
        m_handle = nullptr;
    }
#else
    m_handle = nullptr;
#endif
}

bool UpdateLaunchLock::isAcquired() const
{
    return m_handle != nullptr;
}

QString UpdateGate::normalizeExePath(const QString &path)
{
    QString value = path.trimmed();
    if (value.size() >= 2 && value.startsWith(QLatin1Char('"')) && value.endsWith(QLatin1Char('"')))
        value = value.mid(1, value.size() - 2);
    if (value.isEmpty())
        return QString();

#ifdef _WIN32
    const std::wstring input = toWide(value);
    wchar_t fullBuffer[32768] = {};
    const DWORD fullLength = GetFullPathNameW(input.c_str(), 32768, fullBuffer, nullptr);
    QString result;
    if (fullLength > 0 && fullLength < 32768)
        result = QString::fromWCharArray(fullBuffer, int(fullLength));
    else
        result = QDir::cleanPath(QDir::fromNativeSeparators(value));

    const std::wstring fullWide = result.toStdWString();
    wchar_t longBuffer[32768] = {};
    const DWORD longLength = GetLongPathNameW(fullWide.c_str(), longBuffer, 32768);
    if (longLength > 0 && longLength < 32768)
        result = QString::fromWCharArray(longBuffer, int(longLength));

    return QDir::toNativeSeparators(result);
#else
    return QDir::cleanPath(QDir::fromNativeSeparators(value));
#endif
}

bool UpdateGate::sameExecutablePath(const QString &left, const QString &right)
{
    const QString a = normalizeExePath(left);
    const QString b = normalizeExePath(right);
    if (a.isEmpty() || b.isEmpty())
        return false;
    return QString::compare(a, b, Qt::CaseInsensitive) == 0;
}

QString UpdateGate::gateEventNameFor(const QString &targetExe)
{
    return QStringLiteral("Local\\BGAssistant_UpdateGate_")
           + pathHash(normalizeExePath(targetExe));
}

QString UpdateGate::launchMutexNameFor(const QString &targetExe)
{
    return QStringLiteral("Local\\BGAssistant_LaunchLock_")
           + pathHash(normalizeExePath(targetExe));
}

void *UpdateGate::createUpdateGate(const QString &targetExe, QString *errorOut)
{
    if (errorOut)
        errorOut->clear();
#ifdef _WIN32
    const QString name = gateEventNameFor(targetExe);
    const std::wstring wideName = name.toStdWString();
    HANDLE handle = createNamedEventInternal(wideName, TRUE, FALSE);
    if (!handle) {
        if (errorOut)
            *errorOut = QStringLiteral("无法创建更新状态对象：%1").arg(winErrorText(GetLastError()));
        return nullptr;
    }

    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (WaitForSingleObject(handle, 0) == WAIT_OBJECT_0) {
            CloseHandle(handle);
            if (errorOut)
                *errorOut = QStringLiteral("另一个更新正在进行，请稍候再试。");
            return nullptr;
        }
    }

    if (!SetEvent(handle)) {
        const DWORD error = GetLastError();
        CloseHandle(handle);
        if (errorOut)
            *errorOut = QStringLiteral("无法进入更新状态：%1").arg(winErrorText(error));
        return nullptr;
    }
    return handle;
#else
    Q_UNUSED(targetExe)
    if (errorOut)
        *errorOut = QStringLiteral("仅支持 Windows。");
    return nullptr;
#endif
}

void *UpdateGate::openOrCreateUpdateGateByName(const QString &name, QString *errorOut)
{
    if (errorOut)
        errorOut->clear();
#ifdef _WIN32
    if (name.isEmpty()) {
        if (errorOut)
            *errorOut = QStringLiteral("更新状态对象名称为空。");
        return nullptr;
    }
    const std::wstring wideName = name.toStdWString();
    HANDLE handle = createNamedEventInternal(wideName, TRUE, FALSE);
    if (!handle) {
        if (errorOut)
            *errorOut = QStringLiteral("无法打开更新状态对象：%1").arg(winErrorText(GetLastError()));
        return nullptr;
    }
    if (!SetEvent(handle)) {
        const DWORD error = GetLastError();
        CloseHandle(handle);
        if (errorOut)
            *errorOut = QStringLiteral("无法设置更新状态：%1").arg(winErrorText(error));
        return nullptr;
    }
    return handle;
#else
    Q_UNUSED(name)
    if (errorOut)
        *errorOut = QStringLiteral("仅支持 Windows。");
    return nullptr;
#endif
}

void UpdateGate::closeUpdateGate(void *handle)
{
#ifdef _WIN32
    if (handle)
        CloseHandle(static_cast<HANDLE>(handle));
#else
    Q_UNUSED(handle)
#endif
}

bool UpdateGate::signalEventByName(const QString &eventName)
{
    if (eventName.isEmpty())
        return false;
#ifdef _WIN32
    const std::wstring wideName = eventName.toStdWString();
    HANDLE handle = OpenEventW(EVENT_MODIFY_STATE, FALSE, wideName.c_str());
    if (!handle)
        return false;
    const BOOL ok = SetEvent(handle);
    CloseHandle(handle);
    return ok != FALSE;
#else
    return false;
#endif
}

QString UpdateGate::makeUniqueEventName(const QString &prefix)
{
    const quint32 randomPart = QRandomGenerator::global()->generate();
    return QStringLiteral("Local\\BGAssistant_%1_%2_%3_%4")
        .arg(prefix)
        .arg(QCoreApplication::applicationPid())
        .arg(QDateTime::currentMSecsSinceEpoch())
        .arg(randomPart, 8, 16, QLatin1Char('0'));
}

void *UpdateGate::createNamedEvent(const QString &name, bool manualReset, bool initialState,
                                   QString *errorOut)
{
    if (errorOut)
        errorOut->clear();
#ifdef _WIN32
    if (name.isEmpty()) {
        if (errorOut)
            *errorOut = QStringLiteral("命名事件名称为空。");
        return nullptr;
    }
    const std::wstring wideName = name.toStdWString();
    HANDLE handle = createNamedEventInternal(wideName, manualReset ? TRUE : FALSE,
                                             initialState ? TRUE : FALSE);
    if (!handle) {
        if (errorOut)
            *errorOut = QStringLiteral("无法创建命名事件：%1").arg(winErrorText(GetLastError()));
        return nullptr;
    }
    return handle;
#else
    Q_UNUSED(name)
    Q_UNUSED(manualReset)
    Q_UNUSED(initialState)
    if (errorOut)
        *errorOut = QStringLiteral("仅支持 Windows。");
    return nullptr;
#endif
}

bool UpdateGate::launchSelfFeature(const QStringList &extraArgs, bool requireAdmin, QString *errorOut)
{
    if (errorOut)
        errorOut->clear();

#ifdef _WIN32
    const QString target = QCoreApplication::applicationFilePath();
    const QString gateName = gateEventNameFor(target);
    const QString mutexName = launchMutexNameFor(target);

    const std::wstring wideMutex = mutexName.toStdWString();
    HANDLE mutex = createNamedMutexInternal(wideMutex);
    if (!mutex) {
        if (errorOut)
            *errorOut = QStringLiteral("无法创建启动同步锁：%1").arg(winErrorText(GetLastError()));
        return false;
    }

    const DWORD waitResult = WaitForSingleObject(mutex, 5000);
    if (waitResult != WAIT_OBJECT_0 && waitResult != WAIT_ABANDONED) {
        const DWORD error = GetLastError();
        CloseHandle(mutex);
        // 拿不到锁时再检查一次更新门事件；若更新进行中给出明确原因，否则保守拒绝启动。
        const std::wstring wideGate = gateName.toStdWString();
        HANDLE gate = OpenEventW(SYNCHRONIZE, FALSE, wideGate.c_str());
        bool blocked = false;
        if (gate) {
            blocked = WaitForSingleObject(gate, 0) == WAIT_OBJECT_0;
            CloseHandle(gate);
        }
        if (errorOut) {
            if (blocked)
                *errorOut = QStringLiteral("程序正在更新，暂时无法启动新的功能窗口，请稍候重试。");
            else if (waitResult == WAIT_TIMEOUT)
                *errorOut = QStringLiteral("正在等待其它启动操作结束，请稍候重试。");
            else
                *errorOut = QStringLiteral("无法确认更新状态：%1").arg(winErrorText(error));
        }
        return false;
    }

    bool blocked = false;
    const std::wstring wideGate = gateName.toStdWString();
    HANDLE gate = OpenEventW(SYNCHRONIZE, FALSE, wideGate.c_str());
    if (gate) {
        blocked = WaitForSingleObject(gate, 0) == WAIT_OBJECT_0;
        CloseHandle(gate);
    }
    if (blocked) {
        ReleaseMutex(mutex);
        CloseHandle(mutex);
        if (errorOut)
            *errorOut = QStringLiteral("程序正在更新，暂时无法启动新的功能窗口，请稍候重试。");
        return false;
    }

    bool ok = false;
    if (requireAdmin) {
        ok = runAsAdminArgs(extraArgs, errorOut);
    } else {
        ok = QProcess::startDetached(QCoreApplication::applicationFilePath(), extraArgs);
        if (!ok && errorOut)
            *errorOut = QStringLiteral("无法启动程序子进程。");
    }

    ReleaseMutex(mutex);
    CloseHandle(mutex);
    return ok;
#else
    Q_UNUSED(extraArgs)
    Q_UNUSED(requireAdmin)
    if (errorOut)
        *errorOut = QStringLiteral("仅支持 Windows。");
    return false;
#endif
}
