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

#include "updategate.h"
#include "elevation.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QProcess>
#include <QRandomGenerator>
#include <QString>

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
