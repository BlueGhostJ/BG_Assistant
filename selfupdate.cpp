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
#  include <shellapi.h>
#  include <sddl.h>
#  include <tlhelp32.h>
#  include <userenv.h>
#endif

#include "selfupdate.h"
#include "elevation.h"
#include "updatecore.h"
#include "updater.h"

#include <QApplication>
#include <QCloseEvent>
#include <QCoreApplication>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QLabel>
#include <QMessageBox>
#include <QProcess>
#include <QProgressBar>
#include <QPushButton>
#include <QTimer>
#include <QVBoxLayout>
#include <QWidget>

#include <algorithm>
#include <string>
#include <vector>

#ifdef _WIN32
namespace {

const int kLaunchConfirmTimeoutMs = 30000;
const int kHandshakeTimeoutMs = 30000;
const DWORD kWaitingPollIntervalMs = 700;
const DWORD kLaunchPollIntervalMs = 100;
const DWORD kHandshakePollIntervalMs = 100;
const DWORD kElevatedPollIntervalMs = 250;

QString lastErrorText(DWORD code)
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

bool isAccessDeniedError(DWORD error)
{
    return error == ERROR_ACCESS_DENIED || error == ERROR_PRIVILEGE_NOT_HELD
           || error == ERROR_WRITE_PROTECT;
}

QString sidToString(PSID sid)
{
    if (!sid)
        return QString();
    LPWSTR text = nullptr;
    if (!ConvertSidToStringSidW(sid, &text) || !text)
        return QString();
    const QString result = QString::fromWCharArray(text);
    LocalFree(text);
    return result;
}

QString tokenUserSidString(HANDLE token)
{
    DWORD needed = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    if (needed == 0 || GetLastError() != ERROR_INSUFFICIENT_BUFFER)
        return QString();
    std::vector<BYTE> buffer(needed);
    if (!GetTokenInformation(token, TokenUser, buffer.data(), needed, &needed))
        return QString();
    const TOKEN_USER *user = reinterpret_cast<const TOKEN_USER *>(buffer.data());
    return sidToString(user->User.Sid);
}

bool tokenSessionId(HANDLE token, DWORD *sessionIdOut)
{
    if (!sessionIdOut)
        return false;
    DWORD sessionId = 0;
    DWORD returned = 0;
    if (!GetTokenInformation(token, TokenSessionId, &sessionId, sizeof(sessionId), &returned))
        return false;
    *sessionIdOut = sessionId;
    return true;
}

QString currentProcessUserSidString()
{
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
        return QString();
    const QString result = tokenUserSidString(token);
    CloseHandle(token);
    return result;
}

DWORD currentProcessSessionId()
{
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
        return 0;
    DWORD sessionId = 0;
    tokenSessionId(token, &sessionId);
    CloseHandle(token);
    return sessionId;
}

QString quoteWindowsArgument(const QString &arg)
{
    if (arg.isEmpty())
        return QStringLiteral("\"\"");
    bool needQuotes = false;
    for (const QChar ch : arg) {
        if (ch.isSpace() || ch == QLatin1Char('"')) {
            needQuotes = true;
            break;
        }
    }
    if (!needQuotes)
        return arg;

    QString out;
    out += QLatin1Char('"');
    int backslashes = 0;
    for (const QChar ch : arg) {
        if (ch == QLatin1Char('\\')) {
            ++backslashes;
        } else if (ch == QLatin1Char('"')) {
            out += QString(backslashes * 2 + 1, QLatin1Char('\\'));
            out += QLatin1Char('"');
            backslashes = 0;
        } else {
            if (backslashes > 0) {
                out += QString(backslashes, QLatin1Char('\\'));
                backslashes = 0;
            }
            out += ch;
        }
    }
    out += QString(backslashes * 2, QLatin1Char('\\'));
    out += QLatin1Char('"');
    return out;
}

QString joinQuotedArguments(const QStringList &arguments)
{
    QStringList quoted;
    quoted.reserve(arguments.size());
    for (const QString &arg : arguments)
        quoted.append(quoteWindowsArgument(arg));
    return quoted.join(QLatin1Char(' '));
}

QString buildCommandLine(const QString &program, const QStringList &arguments)
{
    QString line = quoteWindowsArgument(program);
    for (const QString &arg : arguments)
        line += QLatin1Char(' ') + quoteWindowsArgument(arg);
    return line;
}

bool launchProcess(const QString &exePath, const QStringList &arguments, bool deElevate,
                   const QString &expectedUserSid, quint32 expectedSessionId,
                   HANDLE *processOut, QString *errorOut)
{
    if (processOut)
        *processOut = nullptr;
    if (errorOut)
        errorOut->clear();

    const QString nativeExe = QDir::toNativeSeparators(exePath);
    const std::wstring exeWide = nativeExe.toStdWString();
    const std::wstring cmdLineWide = buildCommandLine(nativeExe, arguments).toStdWString();
    std::vector<wchar_t> cmdBuffer(cmdLineWide.begin(), cmdLineWide.end());
    cmdBuffer.push_back(L'\0');

    const QString workDir = QDir::toNativeSeparators(QFileInfo(nativeExe).absolutePath());
    const std::wstring workDirWide = workDir.toStdWString();

    STARTUPINFOW startup = {};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION processInfo = {};

    if (deElevate) {
        // 当前更新器已提权：UAC 只用于文件替换，新版必须通过 Shell 进程令牌以普通用户权限启动。
        // 任何一步失败都直接按启动失败处理，禁止退回 CreateProcessW 让新版继承管理员权限。
        HWND shellWindow = GetShellWindow();
        if (!shellWindow) {
            if (errorOut)
                *errorOut = QStringLiteral("无法获取普通用户权限：找不到 Windows Shell 窗口，不能以普通用户身份启动新版本。");
            return false;
        }

        DWORD shellPid = 0;
        GetWindowThreadProcessId(shellWindow, &shellPid);
        if (shellPid == 0) {
            if (errorOut)
                *errorOut = QStringLiteral("无法获取普通用户权限：无法确定 Windows Shell 进程。");
            return false;
        }

        HANDLE shellProcess = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, shellPid);
        if (!shellProcess) {
            const DWORD error = GetLastError();
            if (errorOut) {
                *errorOut = QStringLiteral("无法获取普通用户权限：打开 Windows Shell 进程失败（%1）。")
                                .arg(lastErrorText(error));
            }
            return false;
        }

        HANDLE shellToken = nullptr;
        if (!OpenProcessToken(shellProcess, TOKEN_DUPLICATE | TOKEN_ASSIGN_PRIMARY | TOKEN_QUERY,
                              &shellToken)) {
            const DWORD error = GetLastError();
            CloseHandle(shellProcess);
            if (errorOut) {
                *errorOut = QStringLiteral("无法获取普通用户权限：读取 Windows Shell 进程令牌失败（%1）。")
                                .arg(lastErrorText(error));
            }
            return false;
        }
        CloseHandle(shellProcess);

        // Shell 进程本身若也处于提权状态，不能把管理员令牌当普通用户令牌使用。
        TOKEN_ELEVATION elevation = {};
        DWORD elevationSize = 0;
        if (!GetTokenInformation(shellToken, TokenElevation, &elevation, sizeof(elevation),
                                 &elevationSize)
            || elevation.TokenIsElevated != 0) {
            const DWORD error = GetLastError();
            CloseHandle(shellToken);
            if (errorOut) {
                *errorOut = elevation.TokenIsElevated != 0
                    ? QStringLiteral("无法获取普通用户权限：Windows Shell 进程当前以管理员权限运行。")
                    : QStringLiteral("无法获取普通用户权限：无法确认 Shell 进程令牌的权限级别（%1）。")
                          .arg(lastErrorText(error));
            }
            return false;
        }

        // 校验 Shell 令牌确实属于预期的交互式用户和交互式会话，防止误用其它会话中的进程。
        const QString shellUserSid = tokenUserSidString(shellToken);
        DWORD shellSessionId = 0;
        if (shellUserSid.isEmpty() || !tokenSessionId(shellToken, &shellSessionId)) {
            const DWORD error = GetLastError();
            CloseHandle(shellToken);
            if (errorOut) {
                *errorOut = QStringLiteral("无法获取普通用户权限：读取 Windows Shell 令牌的用户或会话信息失败（%1）。")
                                .arg(lastErrorText(error));
            }
            return false;
        }

        QString expectedSid = expectedUserSid.trimmed();
        if (expectedSid.isEmpty())
            expectedSid = currentProcessUserSidString();
        const DWORD expectedSession = expectedSessionId != 0
                                          ? static_cast<DWORD>(expectedSessionId)
                                          : currentProcessSessionId();
        if (expectedSid.isEmpty() || expectedSession == 0) {
            CloseHandle(shellToken);
            if (errorOut) {
                *errorOut = QStringLiteral("无法获取普通用户权限：无法确定预期交互式用户或会话信息。");
            }
            return false;
        }
        if (QString::compare(shellUserSid, expectedSid, Qt::CaseInsensitive) != 0) {
            CloseHandle(shellToken);
            if (errorOut) {
                *errorOut = QStringLiteral("无法获取普通用户权限：Windows Shell 进程令牌用户（%1）与预期交互式用户（%2）不一致。")
                                .arg(shellUserSid, expectedSid);
            }
            return false;
        }
        if (shellSessionId != expectedSession) {
            CloseHandle(shellToken);
            if (errorOut) {
                *errorOut = QStringLiteral("无法获取普通用户权限：Windows Shell 进程会话（%1）与预期交互式会话（%2）不一致。")
                                .arg(shellSessionId)
                                .arg(expectedSession);
            }
            return false;
        }

        HANDLE primaryToken = nullptr;
        if (!DuplicateTokenEx(shellToken, TOKEN_ALL_ACCESS, nullptr, SecurityImpersonation,
                              TokenPrimary, &primaryToken)) {
            const DWORD error = GetLastError();
            CloseHandle(shellToken);
            if (errorOut) {
                *errorOut = QStringLiteral("无法获取普通用户权限：复制普通用户令牌失败（%1）。")
                                .arg(lastErrorText(error));
            }
            return false;
        }
        CloseHandle(shellToken);

        // 使用该普通用户令牌构建环境块，避免继承提权更新器的管理员环境。
        LPVOID environmentBlock = nullptr;
        if (!CreateEnvironmentBlock(&environmentBlock, primaryToken, FALSE)) {
            const DWORD error = GetLastError();
            CloseHandle(primaryToken);
            if (errorOut) {
                *errorOut = QStringLiteral("无法获取普通用户权限：创建普通用户环境块失败（%1）。")
                                .arg(lastErrorText(error));
            }
            return false;
        }

        // 原 EXE 路径、参数与目标所在工作目录都由调用方传入，降权只改变令牌权限和环境。
        const BOOL created = CreateProcessWithTokenW(primaryToken, 0, exeWide.c_str(),
                                                     cmdBuffer.data(),
                                                     CREATE_UNICODE_ENVIRONMENT,
                                                     environmentBlock, workDirWide.c_str(),
                                                     &startup, &processInfo);
        const DWORD error = created ? ERROR_SUCCESS : GetLastError();
        DestroyEnvironmentBlock(environmentBlock);
        CloseHandle(primaryToken);
        if (!created) {
            if (errorOut) {
                *errorOut = QStringLiteral("无法以普通用户权限启动新版本（用户令牌创建进程失败：%1）。")
                                .arg(lastErrorText(error));
            }
            return false;
        }

        CloseHandle(processInfo.hThread);
        if (processOut)
            *processOut = processInfo.hProcess;
        else
            CloseHandle(processInfo.hProcess);
        return true;
    }

    // 原有普通权限目录下的正常启动流程保持不变。
    const BOOL created = CreateProcessW(exeWide.c_str(), cmdBuffer.data(), nullptr, nullptr, FALSE,
                                        0, nullptr, workDirWide.c_str(), &startup, &processInfo);
    if (!created) {
        const DWORD error = GetLastError();
        if (errorOut)
            *errorOut = QStringLiteral("启动进程失败：%1").arg(lastErrorText(error));
        return false;
    }

    CloseHandle(processInfo.hThread);
    if (processOut)
        *processOut = processInfo.hProcess;
    else
        CloseHandle(processInfo.hProcess);
    return true;
}

struct ProcessEntry {
    DWORD pid = 0;
    QString imagePath;
    bool uncertain = false;
};

// 按完整映像路径收集与 targetPath 相同的进程；无法确认映像路径但进程名相同的按保守策略标记为 uncertain。
bool collectBlockingProcesses(const QString &targetPath, QList<ProcessEntry> *entries, QString *errorOut)
{
    entries->clear();
    errorOut->clear();

    const QString normalizedTarget = UpdateGate::normalizeExePath(targetPath);
    const QString targetName = QFileInfo(normalizedTarget).fileName();

    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        *errorOut = QStringLiteral("无法创建进程快照：%1").arg(lastErrorText(GetLastError()));
        return false;
    }

    PROCESSENTRY32W entry = {};
    entry.dwSize = sizeof(entry);
    BOOL ok = Process32FirstW(snapshot, &entry);
    if (!ok) {
        const DWORD err = GetLastError();
        CloseHandle(snapshot);
        entries->clear();
        if (err == ERROR_NO_MORE_FILES)
            return true;   // 正常结束：快照中没有进程
        *errorOut = QStringLiteral("枚举进程失败（Process32FirstW）：%1").arg(lastErrorText(err));
        return false;
    }

    const DWORD selfPid = GetCurrentProcessId();
    DWORD nextError = ERROR_SUCCESS;
    while (ok) {
        const DWORD pid = entry.th32ProcessID;
        if (pid != 0 && pid != 4 && pid != selfPid) {
            HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (!process) {
                const DWORD err = GetLastError();
                if (err != ERROR_INVALID_PARAMETER) {
                    const QString exeName = QString::fromWCharArray(entry.szExeFile);
                    if (exeName.compare(targetName, Qt::CaseInsensitive) == 0) {
                        ProcessEntry item;
                        item.pid = pid;
                        item.uncertain = true;
                        entries->append(item);
                    }
                }
            } else {
                wchar_t imageBuffer[32768] = {};
                DWORD size = DWORD(32768);
                if (QueryFullProcessImageNameW(process, 0, imageBuffer, &size)) {
                    const QString imagePath = QString::fromWCharArray(imageBuffer, int(size));
                    if (UpdateGate::sameExecutablePath(imagePath, normalizedTarget)) {
                        ProcessEntry item;
                        item.pid = pid;
                        item.imagePath = imagePath;
                        entries->append(item);
                    }
                } else {
                    const DWORD err = GetLastError();
                    if (err != ERROR_INVALID_PARAMETER) {
                        const QString exeName = QString::fromWCharArray(entry.szExeFile);
                        if (exeName.compare(targetName, Qt::CaseInsensitive) == 0) {
                            ProcessEntry item;
                            item.pid = pid;
                            item.uncertain = true;
                            entries->append(item);
                        }
                    }
                }
                CloseHandle(process);
            }
        }

        entry.dwSize = sizeof(entry);
        ok = Process32NextW(snapshot, &entry);
        if (!ok)
            nextError = GetLastError();   // 循环结束立即读取错误码，避免后续 API 覆盖
    }

    if (!ok && nextError != ERROR_NO_MORE_FILES) {
        // 枚举中途失败时丢弃已扫描到的部分结果，不能当作完整进程列表继续替换。
        CloseHandle(snapshot);
        entries->clear();
        *errorOut = QStringLiteral("枚举进程未完成（Process32NextW）：%1")
                        .arg(lastErrorText(nextError));
        return false;
    }
    CloseHandle(snapshot);

    std::sort(entries->begin(), entries->end(), [](const ProcessEntry &a, const ProcessEntry &b) {
        return a.pid < b.pid;
    });
    return true;
}

bool isHex64(const QString &text)
{
    if (text.size() != 64)
        return false;
    for (const QChar ch : text) {
        const QChar c = ch.toLower();
        if (!((c >= QLatin1Char('0') && c <= QLatin1Char('9'))
              || (c >= QLatin1Char('a') && c <= QLatin1Char('f'))))
            return false;
    }
    return true;
}

bool isUpdaterProcessAlive(DWORD pid)
{
    if (pid == 0)
        return false;
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
    if (!process)
        return GetLastError() == ERROR_ACCESS_DENIED;
    bool alive = false;
    if (WaitForSingleObject(process, 0) == WAIT_TIMEOUT) {
        alive = true;
        wchar_t imageBuffer[32768] = {};
        DWORD size = DWORD(32768);
        if (QueryFullProcessImageNameW(process, 0, imageBuffer, &size)) {
            const QString imagePath = QString::fromWCharArray(imageBuffer, int(size));
            alive = UpdateGate::sameExecutablePath(imagePath, UpdateConfig::updaterFilePath());
        }
    }
    CloseHandle(process);
    return alive;
}

} // namespace
#endif // _WIN32

namespace {

struct SelfUpdateOptions {
    QString targetPath;
    QString payloadPath;
    QString sha256;
    QString gateName;
    QString startupEventName;
    QString readyEventName;
    QString commitEventName;
    QString cancelEventName;
    QString commitAckEventName;
    QString transactionId;
    QString oldVersion;
    QString expectedUserSid;
    quint32 expectedSessionId = 0;
    unsigned long parentPid = 0;
    bool elevated = false;
};

QString waitingMessageText()
{
    // 产品要求原样显示的等待提示。
    return QStringLiteral("正在等待 BG Assistant 相关功能退出。请正常结束当前操作，遮屏功能需要先解锁。");
}

bool optionValue(const QStringList &arguments, const QString &option, QString *valueOut)
{
    const QString withEquals = option + QLatin1Char('=');
    for (int i = 1; i < arguments.size(); ++i) {
        const QString &arg = arguments.at(i);
        if (arg == option) {
            if (i + 1 >= arguments.size())
                return false;
            *valueOut = arguments.at(i + 1);
            return true;
        }
        if (arg.startsWith(withEquals)) {
            *valueOut = arg.mid(withEquals.size());
            return true;
        }
    }
    return false;
}

bool parseSelfUpdateArguments(const QStringList &arguments, SelfUpdateOptions *options, QString *errorOut)
{
    SelfUpdateOptions result;
    if (errorOut)
        errorOut->clear();

    for (int i = 1; i < arguments.size(); ++i) {
        const QString &arg = arguments.at(i);
        if (!arg.startsWith(QStringLiteral("--")))
            continue;

        QString key = arg;
        QString inlineValue;
        bool hasInlineValue = false;
        const int equalsIndex = arg.indexOf(QLatin1Char('='));
        if (equalsIndex > 0) {
            key = arg.left(equalsIndex);
            inlineValue = arg.mid(equalsIndex + 1);
            hasInlineValue = true;
        }

        auto requireValue = [&](QString *out) -> bool {
            if (hasInlineValue) {
                *out = inlineValue;
                return true;
            }
            if (i + 1 >= arguments.size()) {
                if (errorOut)
                    *errorOut = QStringLiteral("参数 %1 缺少取值。").arg(key);
                return false;
            }
            *out = arguments.at(++i);
            return true;
        };

        if (key == QStringLiteral("--self-update")) {
            continue;
        }
        if (key == QStringLiteral("--elevated")) {
            result.elevated = true;
            continue;
        }
        if (key == QStringLiteral("--target")) {
            if (!requireValue(&result.targetPath))
                return false;
        } else if (key == QStringLiteral("--payload")) {
            if (!requireValue(&result.payloadPath))
                return false;
        } else if (key == QStringLiteral("--sha256")) {
            if (!requireValue(&result.sha256))
                return false;
        } else if (key == QStringLiteral("--parent-pid")) {
            QString value;
            if (!requireValue(&value))
                return false;
            bool ok = false;
            const qulonglong pid = value.toULongLong(&ok);
            if (!ok) {
                if (errorOut)
                    *errorOut = QStringLiteral("参数 --parent-pid 无效：%1").arg(value);
                return false;
            }
            result.parentPid = static_cast<unsigned long>(pid);
        } else if (key == QStringLiteral("--gate-name")) {
            if (!requireValue(&result.gateName))
                return false;
        } else if (key == QStringLiteral("--startup-event")) {
            if (!requireValue(&result.startupEventName))
                return false;
        } else if (key == QStringLiteral("--ready-event")) {
            if (!requireValue(&result.readyEventName))
                return false;
        } else if (key == QStringLiteral("--commit-event")) {
            if (!requireValue(&result.commitEventName))
                return false;
        } else if (key == QStringLiteral("--cancel-event")) {
            if (!requireValue(&result.cancelEventName))
                return false;
        } else if (key == QStringLiteral("--commit-ack-event")) {
            if (!requireValue(&result.commitAckEventName))
                return false;
        } else if (key == QStringLiteral("--transaction-id")) {
            if (!requireValue(&result.transactionId))
                return false;
            result.transactionId = result.transactionId.trimmed();
        } else if (key == QStringLiteral("--old-version")) {
            if (!requireValue(&result.oldVersion))
                return false;
            result.oldVersion = result.oldVersion.trimmed();
        } else if (key == QStringLiteral("--expected-user-sid")) {
            if (!requireValue(&result.expectedUserSid))
                return false;
            result.expectedUserSid = result.expectedUserSid.trimmed();
        } else if (key == QStringLiteral("--expected-session-id")) {
            QString value;
            if (!requireValue(&value))
                return false;
            bool ok = false;
            const qulonglong sessionId = value.toULongLong(&ok);
            if (!ok) {
                if (errorOut)
                    *errorOut = QStringLiteral("参数 --expected-session-id 无效：%1").arg(value);
                return false;
            }
            result.expectedSessionId = static_cast<quint32>(sessionId);
        }
        // 忽略未知参数，保证向后兼容。
    }

    result.targetPath = UpdateGate::normalizeExePath(result.targetPath);
    if (result.targetPath.isEmpty() || !QFileInfo(result.targetPath).isAbsolute()) {
        if (errorOut)
            *errorOut = QStringLiteral("缺少有效的 --target 参数（原程序完整路径）。");
        return false;
    }
    result.payloadPath = UpdateGate::normalizeExePath(result.payloadPath);
    if (result.payloadPath.isEmpty() || !QFileInfo::exists(result.payloadPath)
        || !QFileInfo(result.payloadPath).isFile()) {
        if (errorOut)
            *errorOut = QStringLiteral("找不到待安装的更新文件：%1").arg(result.payloadPath);
        return false;
    }
    if (!result.sha256.isEmpty()) {
        if (!isHex64(result.sha256)) {
            if (errorOut)
                *errorOut = QStringLiteral("参数 --sha256 不是有效的 SHA-256 摘要。");
            return false;
        }
        result.sha256 = result.sha256.toLower();
    }
    if (result.gateName.isEmpty())
        result.gateName = UpdateGate::gateEventNameFor(result.targetPath);
    if (result.transactionId.isEmpty())
        result.transactionId = UpdateGate::makeUniqueEventName(QStringLiteral("Txn"));
    if (result.oldVersion.isEmpty())
        result.oldVersion = QStringLiteral("unknown");
    // 更新器只能打开主程序预先创建的同步对象，不再自行创建任何握手事件/更新门。
    if (result.readyEventName.isEmpty() || result.commitEventName.isEmpty()
        || result.cancelEventName.isEmpty() || result.commitAckEventName.isEmpty()
        || result.startupEventName.isEmpty()) {
        if (errorOut)
            *errorOut = QStringLiteral("缺少更新握手所需的事件参数。");
        return false;
    }
    const QString eventPrefix = result.transactionId + QLatin1Char('_');
    if (!result.readyEventName.startsWith(eventPrefix)
        || !result.commitEventName.startsWith(eventPrefix)
        || !result.cancelEventName.startsWith(eventPrefix)
        || !result.commitAckEventName.startsWith(eventPrefix)
        || !result.startupEventName.startsWith(eventPrefix)) {
        if (errorOut)
            *errorOut = QStringLiteral("更新握手事件名称与更新事务 ID 不匹配。");
        return false;
    }

    *options = result;
    return true;
}

QStringList buildSelfUpdateArguments(const SelfUpdateOptions &options, bool elevated)
{
    QStringList args;
    args << QStringLiteral("--self-update")
         << QStringLiteral("--target") << QDir::toNativeSeparators(options.targetPath)
         << QStringLiteral("--payload") << QDir::toNativeSeparators(options.payloadPath)
         << QStringLiteral("--parent-pid") << QString::number(options.parentPid)
         << QStringLiteral("--gate-name") << options.gateName
         << QStringLiteral("--startup-event") << options.startupEventName
         << QStringLiteral("--ready-event") << options.readyEventName
         << QStringLiteral("--commit-event") << options.commitEventName
         << QStringLiteral("--cancel-event") << options.cancelEventName
         << QStringLiteral("--commit-ack-event") << options.commitAckEventName
         << QStringLiteral("--transaction-id") << options.transactionId
         << QStringLiteral("--old-version") << options.oldVersion;
    if (!options.sha256.isEmpty())
        args << QStringLiteral("--sha256") << options.sha256;
    if (!options.expectedUserSid.isEmpty())
        args << QStringLiteral("--expected-user-sid") << options.expectedUserSid;
    if (options.expectedSessionId != 0)
        args << QStringLiteral("--expected-session-id") << QString::number(options.expectedSessionId);
    if (elevated)
        args << QStringLiteral("--elevated");
    return args;
}

} // namespace

namespace SelfUpdate {

#ifdef _WIN32
namespace {

class SelfUpdater : public QWidget
{
public:
    explicit SelfUpdater(const SelfUpdateOptions &options, QWidget *parent = nullptr)
        : QWidget(parent)
        , m_options(options)
    {
        setWindowTitle(QStringLiteral("BG Assistant 更新"));
        resize(620, 280);
        setWindowFlag(Qt::WindowContextHelpButtonHint, false);

        auto *layout = new QVBoxLayout(this);

        m_statusLabel = new QLabel(waitingMessageText(), this);
        m_statusLabel->setWordWrap(true);
        layout->addWidget(m_statusLabel);

        m_detailLabel = new QLabel(this);
        m_detailLabel->setWordWrap(true);
        m_detailLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
        layout->addWidget(m_detailLabel);

        m_progress = new QProgressBar(this);
        m_progress->setRange(0, 0);
        m_progress->setTextVisible(false);
        layout->addWidget(m_progress);

        auto *buttonLayout = new QHBoxLayout;
        buttonLayout->addStretch(1);
        m_cancelButton = new QPushButton(QStringLiteral("取消更新"), this);
        m_cancelButton->setEnabled(false);
        buttonLayout->addWidget(m_cancelButton);
        layout->addLayout(buttonLayout);

        connect(m_cancelButton, &QPushButton::clicked, this, [this]() { cancelUpdate(); });

        m_timer = new QTimer(this);
        connect(m_timer, &QTimer::timeout, this, [this]() { onTimer(); });
    }

    ~SelfUpdater() override
    {
        if (m_childProcess) {
            CloseHandle(m_childProcess);
            m_childProcess = nullptr;
        }
        if (m_elevatedProcess) {
            CloseHandle(m_elevatedProcess);
            m_elevatedProcess = nullptr;
        }
        closeAllSyncHandles();
    }

    bool initialize(QString *errorOut)
    {
        if (m_options.targetPath.isEmpty() || !QFileInfo::exists(m_options.targetPath)) {
            if (errorOut)
                *errorOut = QStringLiteral("找不到原程序文件：%1").arg(m_options.targetPath);
            return false;
        }

        // 只打开主程序预先创建的同步对象，不允许更新器自行创建更新门或握手事件。
        m_gate = UpdateGate::openUpdateGateByName(m_options.gateName, errorOut);
        if (!m_gate)
            return false;

        const auto openEvent = [&](const QString &name, HANDLE *out) -> bool {
            *out = static_cast<HANDLE>(UpdateGate::openNamedEvent(name, errorOut));
            return *out != nullptr;
        };
        if (!openEvent(m_options.readyEventName, &m_readyEvent)
            || !openEvent(m_options.commitEventName, &m_commitEvent)
            || !openEvent(m_options.cancelEventName, &m_cancelEvent)
            || !openEvent(m_options.commitAckEventName, &m_commitAckEvent)
            || !openEvent(m_options.startupEventName, &m_startupEvent)) {
            closeAllSyncHandles();
            return false;
        }

        // 主程序若已发出取消，不得再宣告 READY。
        if (WaitForSingleObject(m_cancelEvent, 0) == WAIT_OBJECT_0) {
            if (errorOut)
                *errorOut = QStringLiteral("主程序已取消本次更新。");
            closeAllSyncHandles();
            return false;
        }

        if (!SetEvent(m_readyEvent)) {
            if (errorOut) {
                *errorOut = QStringLiteral("无法发送更新就绪信号：%1")
                                .arg(lastErrorText(GetLastError()));
            }
            closeAllSyncHandles();
            return false;
        }
        return true;
    }

    void begin()
    {
        // 先进入握手阶段，只有收到主程序 COMMIT 后才开始等待旧进程和执行替换。
        m_phase = Phase::Handshaking;
        setCancelAvailable(false);
        m_handshakeTimer.start();
        m_timer->setInterval(int(kHandshakePollIntervalMs));
        m_timer->start();
        QTimer::singleShot(0, this, [this]() { onTimer(); });
    }

protected:
    void closeEvent(QCloseEvent *event) override
    {
        if (m_finished) {
            QWidget::closeEvent(event);
            return;
        }
        event->ignore();
        if (m_cancelAllowed)
            cancelUpdate();
    }

private:
    enum class Phase {
        Handshaking,
        Waiting,
        Launching,
        Elevating,
        Finished
    };

    enum class ReplaceOutcome {
        Replaced,
        NeedElevation,
        Failed,
        FailedBroken
    };

    void setCancelAvailable(bool available)
    {
        m_cancelAllowed = available;
        if (m_cancelButton)
            m_cancelButton->setEnabled(available);
    }

    void closeGate()
    {
        if (m_gate) {
            UpdateGate::closeUpdateGate(m_gate);
            m_gate = nullptr;
        }
    }

    static void closeEventHandle(HANDLE &handle)
    {
        if (handle) {
            CloseHandle(handle);
            handle = nullptr;
        }
    }

    void closeHandshakeEvents()
    {
        closeEventHandle(m_readyEvent);
        closeEventHandle(m_commitEvent);
        closeEventHandle(m_cancelEvent);
        closeEventHandle(m_commitAckEvent);
    }

    void closeStartupEvent()
    {
        closeEventHandle(m_startupEvent);
    }

    void closeAllSyncHandles()
    {
        closeHandshakeEvents();
        closeStartupEvent();
        closeGate();
    }

    void cleanupPayloadFiles()
    {
        const QString payload = UpdateConfig::payloadFilePath();
        if (QFileInfo::exists(payload))
            QFile::remove(payload);
        if (QFileInfo::exists(payload + QStringLiteral(".part")))
            QFile::remove(payload + QStringLiteral(".part"));
    }

    void onTimer()
    {
        if (m_finished)
            return;
        switch (m_phase) {
        case Phase::Handshaking:
            pollHandshake();
            break;
        case Phase::Waiting:
            pollWaiting();
            break;
        case Phase::Launching:
            pollLaunching();
            break;
        case Phase::Elevating:
            pollElevating();
            break;
        case Phase::Finished:
            break;
        }
    }

    void pollHandshake()
    {
        if (m_finished)
            return;
        if (WaitForSingleObject(m_cancelEvent, 0) == WAIT_OBJECT_0) {
            rejectHandshake(QStringLiteral("收到主程序取消信号，退出更新模式"));
            return;
        }
        if (WaitForSingleObject(m_commitEvent, 0) == WAIT_OBJECT_0) {
            if (WaitForSingleObject(m_gate, 0) != WAIT_OBJECT_0) {
                rejectHandshake(QStringLiteral("更新门未启用，拒绝执行更新"));
                return;
            }
            if (!SetEvent(m_commitAckEvent)) {
                rejectHandshake(QStringLiteral("无法确认更新提交：%1")
                                    .arg(lastErrorText(GetLastError())));
                return;
            }
            // 主程序已正式提交更新任务：进入等待旧进程阶段并显示等待窗口。
            m_phase = Phase::Waiting;
            m_statusLabel->setText(waitingMessageText());
            m_detailLabel->clear();
            setCancelAvailable(true);
            m_timer->setInterval(int(kWaitingPollIntervalMs));
            show();
            raise();
            activateWindow();
            QTimer::singleShot(0, this, [this]() { onTimer(); });
            return;
        }
        if (m_handshakeTimer.elapsed() >= kHandshakeTimeoutMs)
            rejectHandshake(QStringLiteral("等待主程序提交更新超时"));
    }

    void abortForMainCancel()
    {
        qWarning() << "BG Assistant 更新: 收到主程序取消信号，终止更新流程";
        m_timer->stop();
        m_finished = true;
        m_phase = Phase::Finished;
        closeAllSyncHandles();
        // 主程序仍在运行（启动安装失败后继续运行），不要额外重启旧版本。
        QCoreApplication::exit(2);
    }

    void rejectHandshake(const QString &reason)
    {
        qWarning() << "BG Assistant 更新: 握手未通过，退出更新模式:" << reason;
        m_timer->stop();
        m_finished = true;
        m_phase = Phase::Finished;
        closeAllSyncHandles();
        QCoreApplication::exit(2);
    }

    void showWaitingEntries(const QList<ProcessEntry> &entries)
    {
        QStringList lines;
        const int maxShown = 12;
        for (int i = 0; i < entries.size(); ++i) {
            if (i >= maxShown) {
                lines.append(QStringLiteral("… 等共 %1 个进程").arg(entries.size()));
                break;
            }
            const ProcessEntry &item = entries.at(i);
            if (item.uncertain) {
                lines.append(QStringLiteral("PID %1：无法确认映像路径（按保守策略等待）")
                                 .arg(item.pid));
            } else {
                lines.append(QStringLiteral("PID %1：%2")
                                 .arg(item.pid)
                                 .arg(QDir::toNativeSeparators(item.imagePath)));
            }
        }
        m_statusLabel->setText(waitingMessageText());
        m_detailLabel->setText(QStringLiteral("检测到 %1 个 BG Assistant 进程正在运行：\n%2")
                                   .arg(entries.size())
                                   .arg(lines.join(QLatin1Char('\n'))));
    }

    void resumeWaiting(const QString &detail)
    {
        if (m_finished)
            return;
        m_phase = Phase::Waiting;
        m_statusLabel->setText(waitingMessageText());
        m_detailLabel->setText(detail);
        setCancelAvailable(true);
        m_progress->setRange(0, 0);
        m_timer->setInterval(int(kWaitingPollIntervalMs));
        m_timer->start();
    }

    void pollWaiting()
    {
        if (m_cancelEvent && WaitForSingleObject(m_cancelEvent, 0) == WAIT_OBJECT_0) {
            abortForMainCancel();
            return;
        }
        QList<ProcessEntry> entries;
        QString scanError;
        if (!collectBlockingProcesses(m_options.targetPath, &entries, &scanError)) {
            m_statusLabel->setText(
                QStringLiteral("无法枚举系统进程，正在重试…\n请正常结束相关功能，或取消更新。"));
            m_detailLabel->setText(scanError);
            return;
        }
        if (!entries.isEmpty()) {
            showWaitingEntries(entries);
            return;
        }

        m_timer->stop();
        attemptInstall();
    }

    void attemptInstall()
    {
        if (m_finished)
            return;

        m_phase = Phase::Waiting;
        setCancelAvailable(false);
        m_statusLabel->setText(QStringLiteral("正在准备安装更新…"));
        m_detailLabel->setText(QStringLiteral("正在确认没有同路径的 BG Assistant 进程运行。"));

        UpdateLaunchLock launchLock;
        QString lockError;
        if (!launchLock.acquire(m_options.targetPath, &lockError, 5000)) {
            resumeWaiting(QStringLiteral("等待其它操作退出更新同步锁：%1").arg(lockError));
            return;
        }

        QList<ProcessEntry> entries;
        QString scanError;
        if (!collectBlockingProcesses(m_options.targetPath, &entries, &scanError)) {
            launchLock.release();
            resumeWaiting(QStringLiteral("重新扫描进程失败：%1").arg(scanError));
            return;
        }
        if (!entries.isEmpty()) {
            launchLock.release();
            showWaitingEntries(entries);
            setCancelAvailable(true);
            m_timer->setInterval(int(kWaitingPollIntervalMs));
            m_timer->start();
            return;
        }

        QString backupPath;
        QString replaceError;
        const ReplaceOutcome outcome = performReplace(&backupPath, &replaceError);
        launchLock.release();

        if (outcome == ReplaceOutcome::Replaced) {
            startNewVersion(backupPath);
            return;
        }
        if (outcome == ReplaceOutcome::NeedElevation && !m_options.elevated) {
            requestElevation();
            return;
        }
        if (outcome == ReplaceOutcome::FailedBroken) {
            m_finished = true;
            m_phase = Phase::Finished;
            m_timer->stop();
            closeStartupEvent();
            closeGate();
            close();
            QMessageBox::critical(
                nullptr, QStringLiteral("BG Assistant 更新"),
                QStringLiteral("替换程序文件失败，且无法自动恢复原程序。\n\n%1").arg(replaceError));
            QCoreApplication::exit(2);
            return;
        }

        if (outcome == ReplaceOutcome::NeedElevation && m_options.elevated) {
            failBeforeModification(
                QStringLiteral("即使以管理员身份也无法写入程序目录：%1").arg(replaceError));
        } else {
            failBeforeModification(replaceError);
        }
    }

    ReplaceOutcome performReplace(QString *backupPathOut, QString *errorOut)
    {
        backupPathOut->clear();
        errorOut->clear();

        const QString target = QDir::toNativeSeparators(m_options.targetPath);
        const QString payload = QDir::toNativeSeparators(m_options.payloadPath);

        if (!QFileInfo::exists(target) || !QFileInfo(target).isFile()) {
            *errorOut = QStringLiteral("找不到原程序文件：%1").arg(target);
            return ReplaceOutcome::Failed;
        }
        if (!QFileInfo::exists(payload) || !QFileInfo(payload).isFile()) {
            *errorOut = QStringLiteral("找不到待安装的新版本文件：%1").arg(payload);
            return ReplaceOutcome::Failed;
        }

        if (!m_options.sha256.isEmpty()) {
            QString hashError;
            const QString payloadHash = UpdateVerify::fileSha256(payload, &hashError);
            if (payloadHash.isEmpty()) {
                *errorOut = QStringLiteral("计算更新文件 SHA-256 失败：%1").arg(hashError);
                return ReplaceOutcome::Failed;
            }
            if (payloadHash.compare(m_options.sha256, Qt::CaseInsensitive) != 0) {
                *errorOut = QStringLiteral("更新文件 SHA-256 与预期摘要不一致，已停止安装。");
                return ReplaceOutcome::Failed;
            }
        }

        QString verifyError;
        if (!UpdateVerify::verifyPeFileForCurrentArch(payload, &verifyError)) {
            *errorOut = QStringLiteral("更新文件格式校验失败：%1").arg(verifyError);
            return ReplaceOutcome::Failed;
        }

        const qint64 payloadSize = QFileInfo(payload).size();
        if (payloadSize <= 0) {
            *errorOut = QStringLiteral("更新文件为空，无法安装。");
            return ReplaceOutcome::Failed;
        }

        // 把 payload 暂存到目标 EXE 所在目录（同一卷），保证 ReplaceFileW 满足文件替换要求。
        QString stagePath = target + QStringLiteral(".stage-") + QString::number(GetCurrentProcessId())
                            + QLatin1Char('-') + QString::number(QDateTime::currentMSecsSinceEpoch());
        int stageSuffix = 1;
        while (QFileInfo::exists(stagePath))
            stagePath = target + QStringLiteral(".stage-") + QString::number(GetCurrentProcessId())
                        + QLatin1Char('-') + QString::number(QDateTime::currentMSecsSinceEpoch())
                        + QLatin1Char('-') + QString::number(stageSuffix++);

        const std::wstring payloadWide = payload.toStdWString();
        const std::wstring stageWide = stagePath.toStdWString();
        if (!CopyFileW(payloadWide.c_str(), stageWide.c_str(), TRUE)) {
            const DWORD error = GetLastError();
            if (QFileInfo::exists(stagePath))
                DeleteFileW(stageWide.c_str());
            if (isAccessDeniedError(error)) {
                *errorOut = lastErrorText(error);
                return ReplaceOutcome::NeedElevation;
            }
            *errorOut = QStringLiteral("复制更新文件到目标目录失败：%1").arg(lastErrorText(error));
            return ReplaceOutcome::Failed;
        }

        if (QFileInfo(stagePath).size() != payloadSize) {
            DeleteFileW(stageWide.c_str());
            *errorOut = QStringLiteral("暂存到目标目录的更新文件大小不一致。");
            return ReplaceOutcome::Failed;
        }
        if (!m_options.sha256.isEmpty()) {
            QString hashError;
            const QString stageHash = UpdateVerify::fileSha256(stagePath, &hashError);
            if (stageHash.isEmpty()
                || stageHash.compare(m_options.sha256, Qt::CaseInsensitive) != 0) {
                DeleteFileW(stageWide.c_str());
                *errorOut = QStringLiteral("暂存到目标目录的更新文件 SHA-256 校验失败。");
                return ReplaceOutcome::Failed;
            }
        }

        const QString backupPath = UpdateConfig::uniqueBackupPath(target);

        // 更新事务状态是替换前的必要条件：写入并重新读取校验都成功后才允许 ReplaceFileW。
        UpdateStateRecord state;
        state.transactionId = m_options.transactionId;
        state.target = m_options.targetPath;
        state.backup = backupPath;
        state.payload = m_options.payloadPath;
        state.sha256 = m_options.sha256;
        state.newVersion = AppVersion::current();
        state.oldVersion = m_options.oldVersion;
        state.phase = QStringLiteral("Replacing");
        state.pid = static_cast<quint32>(GetCurrentProcessId());

        QString stateError;
        if (!UpdateConfig::writeState(state, &stateError)) {
            if (QFileInfo::exists(stagePath))
                DeleteFileW(stageWide.c_str());
            UpdateConfig::clearState();
            *errorOut = QStringLiteral("无法写入更新事务状态文件，已停止更新：%1。请检查配置目录权限和磁盘空间。")
                            .arg(stateError);
            return ReplaceOutcome::Failed;
        }
        if (!UpdateConfig::verifyState(state, &stateError)) {
            if (QFileInfo::exists(stagePath))
                DeleteFileW(stageWide.c_str());
            UpdateConfig::clearState();
            *errorOut = QStringLiteral("更新事务状态文件校验失败，已停止更新：%1。请检查配置目录权限和磁盘空间。")
                            .arg(stateError);
            return ReplaceOutcome::Failed;
        }

        const std::wstring targetWide = target.toStdWString();
        const std::wstring backupWide = backupPath.toStdWString();

        BOOL replaced = FALSE;
        DWORD replaceError = 0;
        for (int attempt = 0; attempt < 5; ++attempt) {
            replaced = ReplaceFileW(targetWide.c_str(), stageWide.c_str(), backupWide.c_str(),
                                    0, nullptr, nullptr);
            if (replaced)
                break;
            replaceError = GetLastError();
            if (replaceError != ERROR_SHARING_VIOLATION && replaceError != ERROR_LOCK_VIOLATION)
                break;
            Sleep(150);
        }

        if (!replaced) {
            if (QFileInfo::exists(stagePath))
                DeleteFileW(stageWide.c_str());

            const bool targetExists = QFileInfo::exists(target);
            const bool backupExists = QFileInfo::exists(backupPath);
            if (!targetExists && backupExists) {
                if (MoveFileExW(backupWide.c_str(), targetWide.c_str(),
                                MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                    UpdateConfig::clearState();
                    *errorOut = QStringLiteral("替换程序文件失败（已恢复原程序）：%1")
                                    .arg(lastErrorText(replaceError));
                    return ReplaceOutcome::Failed;
                }
                *backupPathOut = backupPath;
                *errorOut = QStringLiteral("替换程序文件失败且无法自动恢复原程序，旧版本备份保留在：%1")
                                .arg(backupPath);
                return ReplaceOutcome::FailedBroken;
            }

            if (isAccessDeniedError(replaceError)) {
                UpdateConfig::clearState();
                *errorOut = lastErrorText(replaceError);
                return ReplaceOutcome::NeedElevation;
            }

            UpdateConfig::clearState();
            *errorOut = QStringLiteral("替换程序文件失败：%1").arg(lastErrorText(replaceError));
            return ReplaceOutcome::Failed;
        }

        state.phase = QStringLiteral("Launching");
        stateError.clear();
        if (!UpdateConfig::writeState(state, &stateError)
            || !UpdateConfig::verifyState(state, &stateError)) {
            const QString stateFailure = stateError;
            // 新版尚未启动：复制一份备份来恢复原程序，原 .bak- 备份文件保留不删除。
            QString failedPath = target + QStringLiteral(".failed-")
                                 + QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss"))
                                 + QLatin1Char('-') + QString::number(GetCurrentProcessId());
            int failedSuffix = 1;
            while (QFileInfo::exists(failedPath))
                failedPath += QLatin1Char('-') + QString::number(failedSuffix++);
            const std::wstring failedWide = failedPath.toStdWString();

            QString restoreStage = target + QStringLiteral(".restore-")
                                   + QString::number(GetCurrentProcessId())
                                   + QLatin1Char('-') + QString::number(QDateTime::currentMSecsSinceEpoch());
            while (QFileInfo::exists(restoreStage))
                restoreStage += QLatin1Char('_');
            const std::wstring restoreStageWide = restoreStage.toStdWString();

            BOOL restored = FALSE;
            if (CopyFileW(backupWide.c_str(), restoreStageWide.c_str(), TRUE)) {
                restored = ReplaceFileW(targetWide.c_str(), restoreStageWide.c_str(),
                                        failedWide.c_str(), 0, nullptr, nullptr);
                if (!restored && QFileInfo::exists(restoreStage))
                    DeleteFileW(restoreStageWide.c_str());
            }
            if (restored) {
                if (QFileInfo::exists(failedPath))
                    QFile::remove(failedPath);
                // 恢复成功也保留 .bak- 备份文件和事务状态信息，等待下一次启动清理。
                *errorOut = QStringLiteral("替换程序文件后更新状态写入/校验失败，已恢复原程序（旧版本备份保留在：%1）：%2")
                                .arg(backupPath, stateFailure);
                return ReplaceOutcome::Failed;
            }

            // 无法恢复时保留旧版本备份和事务信息，绝不启动新版或删除备份。
            state.phase = QStringLiteral("Replacing");
            UpdateConfig::writeState(state, nullptr);
            *backupPathOut = backupPath;
            *errorOut = QStringLiteral("替换程序文件后更新状态写入/校验失败（%1），且无法自动恢复原程序；旧版本备份保留在：%2")
                            .arg(stateFailure, backupPath);
            return ReplaceOutcome::FailedBroken;
        }

        backupPathOut->clear();
        *backupPathOut = backupPath;
        return ReplaceOutcome::Replaced;
    }

    void requestElevation()
    {
        m_phase = Phase::Elevating;
        setCancelAvailable(false);
        m_statusLabel->setText(QStringLiteral("目标目录需要管理员权限，正在请求管理员授权…"));
        m_detailLabel->setText(
            QStringLiteral("请在弹出的 UAC 窗口中确认。取消授权不会修改旧版本，并会重新启动旧版本。"));
        m_progress->setRange(0, 0);

        const QStringList args = buildSelfUpdateArguments(m_options, true);
        const QString parameters = joinQuotedArguments(args);
        const QString exePath = QDir::toNativeSeparators(QCoreApplication::applicationFilePath());
        const std::wstring exeWide = exePath.toStdWString();
        const std::wstring paramsWide = parameters.toStdWString();
        const QString workDir = QDir::toNativeSeparators(QFileInfo(exePath).absolutePath());
        const std::wstring workDirWide = workDir.toStdWString();

        SHELLEXECUTEINFOW info = {};
        info.cbSize = sizeof(info);
        info.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI;
        info.lpVerb = L"runas";
        info.lpFile = exeWide.c_str();
        info.lpParameters = paramsWide.empty() ? nullptr : paramsWide.c_str();
        info.lpDirectory = workDirWide.c_str();
        info.nShow = SW_SHOWNORMAL;

        if (!ShellExecuteExW(&info)) {
            const DWORD error = GetLastError();
            if (error == ERROR_CANCELLED) {
                handleUacCancelled();
                return;
            }
            failBeforeModification(QStringLiteral("请求管理员权限失败：%1").arg(lastErrorText(error)));
            return;
        }
        if (!info.hProcess) {
            failBeforeModification(QStringLiteral("无法获取管理员更新进程句柄。"));
            return;
        }

        m_elevatedProcess = info.hProcess;
        hide();
        m_timer->setInterval(int(kElevatedPollIntervalMs));
        m_timer->start();
    }

    void pollElevating()
    {
        if (!m_elevatedProcess || m_finished)
            return;
        if (WaitForSingleObject(m_elevatedProcess, 0) != WAIT_OBJECT_0)
            return;

        DWORD exitCode = 0;
        GetExitCodeProcess(m_elevatedProcess, &exitCode);
        CloseHandle(m_elevatedProcess);
        m_elevatedProcess = nullptr;
        m_timer->stop();
        closeGate();
        m_finished = true;
        m_phase = Phase::Finished;

        if (exitCode == 0) {
            QCoreApplication::exit(0);
            return;
        }
        const DWORD normalized = exitCode & 0xFF;
        if (normalized >= 1 && normalized <= 5 && exitCode == normalized) {
            QCoreApplication::exit(int(normalized));
            return;
        }
        QMessageBox::warning(
            nullptr, QStringLiteral("BG Assistant 更新"),
            QStringLiteral("更新辅助进程异常退出（代码 0x%1）。\n如果程序无法正常启动，"
                           "请检查程序目录中的 .bak- 备份文件。")
                .arg(QString::number(exitCode, 16)));
        QCoreApplication::exit(1);
    }

    void startNewVersion(const QString &backupPath)
    {
        m_backupPath = backupPath;
        m_phase = Phase::Launching;
        setCancelAvailable(false);
        m_statusLabel->setText(QStringLiteral("正在启动新版本并确认初始化…"));
        m_detailLabel->setText(QStringLiteral("原版本备份：%1").arg(QDir::toNativeSeparators(backupPath)));
        m_progress->setRange(0, 0);

        if (m_startupEvent)
            ResetEvent(m_startupEvent);

        QStringList args;
        if (!m_options.startupEventName.isEmpty()) {
            args << QStringLiteral("--startup-event") << m_options.startupEventName;
            const qint64 startupDeadlineMs =
                QDateTime::currentMSecsSinceEpoch() + kLaunchConfirmTimeoutMs - 3000;
            args << QStringLiteral("--startup-deadline-ms") << QString::number(startupDeadlineMs);
        }

        QString launchError;
        HANDLE process = nullptr;
        const bool deElevate = m_options.elevated || isProcessElevated();
        if (!launchProcess(m_options.targetPath, args, deElevate,
                           m_options.expectedUserSid, m_options.expectedSessionId,
                           &process, &launchError)
            || !process) {
            if (process)
                CloseHandle(process);
            rollbackAndRestart(QStringLiteral("无法启动新版本：%1").arg(launchError));
            return;
        }

        m_childProcess = process;
        m_launchTimer.start();
        m_timer->setInterval(int(kLaunchPollIntervalMs));
        m_timer->start();
    }

    void pollLaunching()
    {
        if (m_finished)
            return;
        if (m_startupEvent && WaitForSingleObject(m_startupEvent, 0) == WAIT_OBJECT_0) {
            onLaunchConfirmed();
            return;
        }
        if (m_childProcess && WaitForSingleObject(m_childProcess, 0) == WAIT_OBJECT_0) {
            DWORD exitCode = 0;
            GetExitCodeProcess(m_childProcess, &exitCode);
            CloseHandle(m_childProcess);
            m_childProcess = nullptr;
            if (m_startupEvent && WaitForSingleObject(m_startupEvent, 0) == WAIT_OBJECT_0) {
                onLaunchConfirmed();
                return;
            }
            rollbackAndRestart(
                QStringLiteral("新版本在初始化完成前已退出（退出码 %1）。").arg(exitCode));
            return;
        }
        if (m_launchTimer.elapsed() >= kLaunchConfirmTimeoutMs) {
            m_timer->stop();
            m_finished = true;
            m_phase = Phase::Finished;
            if (m_childProcess) {
                // 不结束新进程，只关闭句柄；它可能仍在运行，不能在占用 EXE 时盲目回滚。
                CloseHandle(m_childProcess);
                m_childProcess = nullptr;
            }
            closeAllSyncHandles();
            // 标记为超时遗留，下一次启动不会自动删除备份，便于用户手动恢复。
            UpdateStateRecord timeoutState;
            timeoutState.transactionId = m_options.transactionId;
            timeoutState.target = m_options.targetPath;
            timeoutState.backup = m_backupPath;
            timeoutState.payload = m_options.payloadPath;
            timeoutState.sha256 = m_options.sha256;
            timeoutState.newVersion = AppVersion::current();
            timeoutState.oldVersion = m_options.oldVersion;
            timeoutState.phase = QStringLiteral("Timeout");
            timeoutState.pid = static_cast<quint32>(GetCurrentProcessId());
            QString timeoutStateError;
            if (!UpdateConfig::writeState(timeoutState, &timeoutStateError))
                qWarning() << "BG Assistant 更新: 写入超时状态文件失败:" << timeoutStateError;
            close();
            QMessageBox::warning(
                nullptr, QStringLiteral("BG Assistant 更新"),
                QStringLiteral("新版本启动后未能在规定时间内完成初始化确认。\n\n"
                               "为避免在程序仍占用文件时覆盖，旧版本备份已保留：\n%1\n\n"
                               "如果新版本无法正常使用，请先关闭所有 BG Assistant 进程，"
                               "再用该备份文件覆盖原程序。")
                    .arg(QDir::toNativeSeparators(m_backupPath)));
            QCoreApplication::exit(3);
        }
    }

    void onLaunchConfirmed()
    {
        m_timer->stop();
        m_finished = true;
        m_phase = Phase::Finished;

        if (m_childProcess) {
            CloseHandle(m_childProcess);
            m_childProcess = nullptr;
        }
        closeAllSyncHandles();

        if (!m_backupPath.isEmpty() && QFileInfo::exists(m_backupPath)) {
            if (!QFile::remove(m_backupPath))
                qWarning() << "BG Assistant 更新: 删除旧版本备份失败:" << m_backupPath;
        }
        UpdateConfig::clearState();
        cleanupPayloadFiles();

        m_statusLabel->setText(QStringLiteral("更新完成，新版本已启动。"));
        close();
        QCoreApplication::exit(0);
    }

    void rollbackAndRestart(const QString &reason)
    {
        m_timer->stop();
        if (m_childProcess) {
            WaitForSingleObject(m_childProcess, 50);
            CloseHandle(m_childProcess);
            m_childProcess = nullptr;
        }
        closeStartupEvent();

        const QString backup = m_backupPath;
        if (backup.isEmpty() || !QFileInfo::exists(backup)) {
            closeGate();
            m_finished = true;
            m_phase = Phase::Finished;
            close();
            QMessageBox::critical(
                nullptr, QStringLiteral("BG Assistant 更新"),
                QStringLiteral("更新失败：%1\n\n找不到旧版本备份文件，无法自动恢复。"
                               "请手动检查程序目录。").arg(reason));
            QCoreApplication::exit(2);
            return;
        }

        const QString target = QDir::toNativeSeparators(m_options.targetPath);
        const QString backupNative = QDir::toNativeSeparators(backup);
        QString failedPath = target + QStringLiteral(".failed-")
                             + QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss"))
                             + QLatin1Char('-') + QString::number(QCoreApplication::applicationPid());
        int suffix = 1;
        while (QFileInfo::exists(failedPath))
            failedPath += QLatin1Char('-') + QString::number(suffix++);

        const std::wstring targetWide = target.toStdWString();
        const std::wstring backupWide = backupNative.toStdWString();
        const std::wstring failedWide = failedPath.toStdWString();

        BOOL restored = ReplaceFileW(targetWide.c_str(), backupWide.c_str(), failedWide.c_str(),
                                     0, nullptr, nullptr);
        if (restored) {
            if (QFileInfo::exists(failedPath) && !QFile::remove(failedPath))
                qWarning() << "BG Assistant 更新: 清理失败的新版本文件失败:" << failedPath;
        } else {
            restored = MoveFileExW(backupWide.c_str(), targetWide.c_str(),
                                   MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
        }

        if (!restored) {
            const DWORD restoreError = GetLastError();
            closeGate();
            m_finished = true;
            m_phase = Phase::Finished;
            close();
            QMessageBox::critical(
                nullptr, QStringLiteral("BG Assistant 更新"),
                QStringLiteral("更新失败：%1\n\n自动恢复旧版本失败（%2）。\n"
                               "旧版本备份已保留在：\n%3\n\n"
                               "请先关闭所有 BG Assistant 进程，再用该备份文件覆盖原程序。")
                    .arg(reason, lastErrorText(restoreError), backupNative));
            QCoreApplication::exit(2);
            return;
        }

        UpdateConfig::clearState();
        cleanupPayloadFiles();
        closeGate();
        const bool restarted = restartOldVersion();
        m_finished = true;
        m_phase = Phase::Finished;
        close();

        QMessageBox::warning(
            nullptr, QStringLiteral("BG Assistant 更新"),
            QStringLiteral("更新失败：%1\n\n已恢复旧版本。%2")
                .arg(reason)
                .arg(restarted ? QStringLiteral("旧版本已重新启动。")
                               : QStringLiteral("但重新启动旧版本失败，请手动启动程序。")));
        QCoreApplication::exit(1);
    }

    void failBeforeModification(const QString &error)
    {
        m_timer->stop();
        m_finished = true;
        m_phase = Phase::Finished;
        if (m_childProcess) {
            CloseHandle(m_childProcess);
            m_childProcess = nullptr;
        }
        UpdateConfig::clearState();
        closeAllSyncHandles();
        const bool restarted = restartOldVersion();
        close();

        QMessageBox::warning(
            nullptr, QStringLiteral("BG Assistant 更新"),
            QStringLiteral("更新未完成：%1\n\n%2")
                .arg(error, restarted ? QStringLiteral("旧版本已重新启动。")
                                      : QStringLiteral("旧版本保持不变，请手动启动程序。")));
        QCoreApplication::exit(2);
    }

    void handleUacCancelled()
    {
        m_timer->stop();
        m_finished = true;
        m_phase = Phase::Finished;
        UpdateConfig::clearState();
        closeGate();
        const bool restarted = restartOldVersion();
        close();

        QMessageBox::information(
            nullptr, QStringLiteral("BG Assistant 更新"),
            QStringLiteral("已取消管理员授权，本次更新已取消。%1")
                .arg(restarted ? QStringLiteral("旧版本已重新启动。")
                               : QStringLiteral("请手动启动旧版本。")));
        QCoreApplication::exit(0);
    }

    bool restartOldVersion()
    {
        if (!QFileInfo::exists(m_options.targetPath)) {
            qWarning() << "BG Assistant 更新: 找不到旧版本程序:" << m_options.targetPath;
            return false;
        }
        QString error;
        HANDLE process = nullptr;
        const bool deElevate = m_options.elevated || isProcessElevated();
        const bool ok = launchProcess(m_options.targetPath, QStringList(), deElevate,
                                      m_options.expectedUserSid, m_options.expectedSessionId,
                                      &process, &error);
        if (process)
            CloseHandle(process);
        if (!ok)
            qWarning() << "BG Assistant 更新: 重新启动旧版本失败:" << error;
        return ok;
    }

    void cancelUpdate()
    {
        if (!m_cancelAllowed || m_finished)
            return;
        m_cancelAllowed = false;
        if (m_cancelButton)
            m_cancelButton->setEnabled(false);
        m_timer->stop();
        m_finished = true;
        m_phase = Phase::Finished;
        m_statusLabel->setText(QStringLiteral("正在取消更新并重新启动旧版本…"));
        closeGate();
        restartOldVersion();
        close();
        QCoreApplication::exit(0);
    }

    SelfUpdateOptions m_options;
    Phase m_phase = Phase::Handshaking;
    HANDLE m_gate = nullptr;
    HANDLE m_startupEvent = nullptr;
    HANDLE m_readyEvent = nullptr;
    HANDLE m_commitEvent = nullptr;
    HANDLE m_cancelEvent = nullptr;
    HANDLE m_commitAckEvent = nullptr;
    HANDLE m_childProcess = nullptr;
    HANDLE m_elevatedProcess = nullptr;
    QTimer *m_timer = nullptr;
    QElapsedTimer m_handshakeTimer;
    QElapsedTimer m_launchTimer;
    QLabel *m_statusLabel = nullptr;
    QLabel *m_detailLabel = nullptr;
    QProgressBar *m_progress = nullptr;
    QPushButton *m_cancelButton = nullptr;
    QString m_backupPath;
    bool m_cancelAllowed = false;
    bool m_finished = false;
};

} // namespace
#endif // _WIN32

int run(const QStringList &arguments)
{
#ifdef _WIN32
    // 更新模式窗口隐藏/关闭后仍由显式退出码结束进程，避免弹提示框期间提前退出。
    QApplication::setQuitOnLastWindowClosed(false);

    SelfUpdateOptions options;
    QString error;
    if (!parseSelfUpdateArguments(arguments, &options, &error)) {
        qWarning() << "BG Assistant 更新模式参数无效:" << error;
        return 2;
    }

    SelfUpdater updater(options);
    if (!updater.initialize(&error)) {
        qWarning() << "BG Assistant 无法进入更新模式:" << error;
        return 2;
    }
    updater.begin();
    return QCoreApplication::exec();
#else
    Q_UNUSED(arguments)
    return 2;
#endif
}

bool launchInstaller(const QString &payloadPath, const QString &expectedSha256, QString *errorOut)
{
#ifdef _WIN32
    if (errorOut)
        errorOut->clear();

    const QString payload = UpdateGate::normalizeExePath(payloadPath);
    if (payload.isEmpty() || !QFileInfo::exists(payload) || !QFileInfo(payload).isFile()) {
        if (errorOut)
            *errorOut = QStringLiteral("找不到已下载的更新文件：%1").arg(payloadPath);
        return false;
    }
    if (!isHex64(expectedSha256)) {
        if (errorOut)
            *errorOut = QStringLiteral("缺少有效的更新文件 SHA-256 校验值，无法安装。");
        return false;
    }

    // 启动 updater.exe 之前再次校验 payload，防止下载完成到点击安装之间文件被替换。
    QString hashError;
    const QString payloadHash = UpdateVerify::fileSha256(payload, &hashError);
    if (payloadHash.isEmpty()) {
        if (errorOut)
            *errorOut = QStringLiteral("校验更新文件失败：%1").arg(hashError);
        return false;
    }
    if (payloadHash.compare(expectedSha256, Qt::CaseInsensitive) != 0) {
        if (errorOut)
            *errorOut = QStringLiteral("更新文件 SHA-256 校验失败，文件可能已被修改，已停止更新。");
        return false;
    }
    QString verifyError;
    if (!UpdateVerify::verifyPeFileForCurrentArch(payload, &verifyError)) {
        if (errorOut)
            *errorOut = QStringLiteral("更新文件格式校验失败：%1").arg(verifyError);
        return false;
    }

    const QString target = UpdateGate::normalizeExePath(QCoreApplication::applicationFilePath());

    // 主程序先创建更新门，初始不置位；收到更新器 READY 后才置位阻止新功能子进程。
    QString gateError;
    void *gate = UpdateGate::createUpdateGate(target, &gateError);
    if (!gate) {
        if (errorOut)
            *errorOut = gateError;
        return false;
    }

    const QString updateDir = UpdateConfig::updateDir();
    const QString updaterPath = UpdateConfig::updaterFilePath();
    HANDLE readyEvent = nullptr;
    HANDLE commitEvent = nullptr;
    HANDLE cancelEvent = nullptr;
    HANDLE commitAckEvent = nullptr;
    HANDLE startupEvent = nullptr;
    HANDLE updaterProcess = nullptr;
    bool updaterFilePrepared = false;

    auto closeEventHandle = [](HANDLE &handle) {
        if (handle) {
            CloseHandle(handle);
            handle = nullptr;
        }
    };
    auto closeSyncObjects = [&]() {
        closeEventHandle(readyEvent);
        closeEventHandle(commitEvent);
        closeEventHandle(cancelEvent);
        closeEventHandle(commitAckEvent);
        closeEventHandle(startupEvent);
        if (gate) {
            UpdateGate::closeUpdateGate(gate);
            gate = nullptr;
        }
    };
    auto failBeforeStart = [&](const QString &message) -> bool {
        if (gate)
            UpdateGate::setUpdateGate(gate, false, nullptr);
        closeSyncObjects();
        if (updaterFilePrepared)
            QFile::remove(updaterPath);
        if (errorOut)
            *errorOut = message;
        return false;
    };
    auto cancelAndFail = [&](const QString &reason) -> bool {
        if (cancelEvent)
            SetEvent(cancelEvent);
        if (gate)
            UpdateGate::setUpdateGate(gate, false, nullptr);

        if (updaterProcess) {
            // 先等待更新器响应 CANCEL 并自行退出；超时后终止这个临时更新进程并再次确认退出。
            DWORD waitResult = WaitForSingleObject(updaterProcess, 5000);
            if (waitResult != WAIT_OBJECT_0) {
                TerminateProcess(updaterProcess, 1);
                waitResult = WaitForSingleObject(updaterProcess, 3000);
            }
            if (waitResult != WAIT_OBJECT_0) {
                const DWORD pid = GetProcessId(updaterProcess);
                CloseHandle(updaterProcess);
                updaterProcess = nullptr;
                closeSyncObjects();
                if (errorOut) {
                    *errorOut = reason
                        + QStringLiteral("；已发送取消信号，但更新程序仍未退出（PID %1），请稍后重试。").arg(pid);
                }
                return false;
            }
            CloseHandle(updaterProcess);
            updaterProcess = nullptr;
        }

        closeSyncObjects();
        if (updaterFilePrepared)
            QFile::remove(updaterPath);
        if (errorOut)
            *errorOut = reason;
        return false;
    };

    if (!QDir().mkpath(updateDir)) {
        return failBeforeStart(QStringLiteral("无法创建更新临时目录：%1").arg(updateDir));
    }

    const std::wstring payloadWide = QDir::toNativeSeparators(payload).toStdWString();
    const std::wstring updaterWide = QDir::toNativeSeparators(updaterPath).toStdWString();
    updaterFilePrepared = true;
    if (!CopyFileW(payloadWide.c_str(), updaterWide.c_str(), FALSE)) {
        return failBeforeStart(QStringLiteral("无法准备更新程序 updater.exe：%1")
                                   .arg(lastErrorText(GetLastError())));
    }
    const QString updaterHash = UpdateVerify::fileSha256(updaterPath, &hashError);
    if (updaterHash.isEmpty()
        || updaterHash.compare(expectedSha256, Qt::CaseInsensitive) != 0) {
        return failBeforeStart(QStringLiteral("复制更新程序后 SHA-256 校验失败。"));
    }

    const QString transactionId = UpdateGate::makeUniqueEventName(QStringLiteral("Txn"));
    const QString readyEventName = transactionId + QStringLiteral("_Ready");
    const QString commitEventName = transactionId + QStringLiteral("_Commit");
    const QString cancelEventName = transactionId + QStringLiteral("_Cancel");
    const QString commitAckEventName = transactionId + QStringLiteral("_Accept");
    const QString startupEventName = transactionId + QStringLiteral("_Startup");

    auto createSyncEvent = [](const QString &name, HANDLE *out, QString *err) -> bool {
        if (err)
            err->clear();
        *out = static_cast<HANDLE>(UpdateGate::createNamedEvent(name, true, false, err));
        return *out != nullptr;
    };
    QString eventError;
    if (!createSyncEvent(readyEventName, &readyEvent, &eventError)
        || !createSyncEvent(commitEventName, &commitEvent, &eventError)
        || !createSyncEvent(cancelEventName, &cancelEvent, &eventError)
        || !createSyncEvent(commitAckEventName, &commitAckEvent, &eventError)
        || !createSyncEvent(startupEventName, &startupEvent, &eventError)) {
        return failBeforeStart(QStringLiteral("无法创建更新握手事件：%1").arg(eventError));
    }

    const QString gateName = UpdateGate::gateEventNameFor(target);
    const QString expectedUserSid = currentProcessUserSidString();
    const DWORD expectedSessionId = currentProcessSessionId();
    QStringList args;
    args << QStringLiteral("--self-update")
         << QStringLiteral("--target") << QDir::toNativeSeparators(target)
         << QStringLiteral("--payload") << QDir::toNativeSeparators(payload)
         << QStringLiteral("--parent-pid") << QString::number(QCoreApplication::applicationPid())
         << QStringLiteral("--gate-name") << gateName
         << QStringLiteral("--startup-event") << startupEventName
         << QStringLiteral("--ready-event") << readyEventName
         << QStringLiteral("--commit-event") << commitEventName
         << QStringLiteral("--cancel-event") << cancelEventName
         << QStringLiteral("--commit-ack-event") << commitAckEventName
         << QStringLiteral("--transaction-id") << transactionId
         << QStringLiteral("--old-version") << AppVersion::current()
         << QStringLiteral("--sha256") << expectedSha256.toLower();
    if (!expectedUserSid.isEmpty())
        args << QStringLiteral("--expected-user-sid") << expectedUserSid;
    if (expectedSessionId != 0)
        args << QStringLiteral("--expected-session-id") << QString::number(expectedSessionId);

    // 使用 CreateProcessW 启动临时 updater.exe，保留进程句柄用于握手/取消确认，禁止再次使用 Detached。
    const QString updaterNative = QDir::toNativeSeparators(updaterPath);
    const std::wstring updaterExeWide = updaterNative.toStdWString();
    const std::wstring cmdLineWide = buildCommandLine(updaterNative, args).toStdWString();
    std::vector<wchar_t> cmdBuffer(cmdLineWide.begin(), cmdLineWide.end());
    cmdBuffer.push_back(L'\0');
    const std::wstring workDirWide = QDir::toNativeSeparators(updateDir).toStdWString();
    STARTUPINFOW startupInfo = {};
    startupInfo.cb = sizeof(startupInfo);
    PROCESS_INFORMATION processInfo = {};
    if (!CreateProcessW(updaterExeWide.c_str(), cmdBuffer.data(), nullptr, nullptr, FALSE, 0,
                        nullptr, workDirWide.c_str(), &startupInfo, &processInfo)) {
        return failBeforeStart(QStringLiteral("无法启动更新程序 updater.exe：%1")
                                   .arg(lastErrorText(GetLastError())));
    }
    CloseHandle(processInfo.hThread);
    updaterProcess = processInfo.hProcess;

    auto waitForSignalOrExit = [&](HANDLE signalEvent, DWORD timeoutMs, bool *processExited,
                                   DWORD *exitCodeOut, DWORD *waitErrorOut) -> bool {
        if (processExited)
            *processExited = false;
        if (exitCodeOut)
            *exitCodeOut = 0;
        if (waitErrorOut)
            *waitErrorOut = 0;
        const ULONGLONG deadline = GetTickCount64() + timeoutMs;
        while (true) {
            const ULONGLONG now = GetTickCount64();
            if (now >= deadline) {
                if (waitErrorOut)
                    *waitErrorOut = WAIT_TIMEOUT;
                return false;
            }
            HANDLE handles[2] = {signalEvent, updaterProcess};
            const DWORD remaining = static_cast<DWORD>(deadline - now);
            const DWORD waitResult = WaitForMultipleObjects(2, handles, FALSE, remaining);
            if (waitResult == WAIT_OBJECT_0)
                return true;
            if (waitResult == WAIT_OBJECT_0 + 1) {
                if (WaitForSingleObject(signalEvent, 0) == WAIT_OBJECT_0)
                    return true;
                if (processExited)
                    *processExited = true;
                if (exitCodeOut)
                    GetExitCodeProcess(updaterProcess, exitCodeOut);
                if (waitErrorOut)
                    *waitErrorOut = WAIT_OBJECT_0 + 1;
                return false;
            }
            if (waitErrorOut)
                *waitErrorOut = waitResult == WAIT_FAILED ? GetLastError() : waitResult;
            return false;
        }
    };

    bool processExited = false;
    DWORD exitCode = 0;
    DWORD waitError = 0;
    if (!waitForSignalOrExit(readyEvent, 15000, &processExited, &exitCode, &waitError)) {
        if (processExited) {
            return cancelAndFail(QStringLiteral("更新程序在发送就绪信号前已退出（退出码 %1）。").arg(exitCode));
        }
        if (waitError == WAIT_TIMEOUT) {
            return cancelAndFail(QStringLiteral("更新程序启动超时（15 秒内未收到就绪信号），已取消本次更新。"));
        }
        return cancelAndFail(QStringLiteral("等待更新程序就绪失败（%1）。").arg(lastErrorText(waitError)));
    }

    // 收到 READY：置位更新门，发送 COMMIT，并等待更新器确认接管。
    if (!UpdateGate::setUpdateGate(gate, true, &gateError)) {
        return cancelAndFail(QStringLiteral("无法启用更新门：%1").arg(gateError));
    }
    if (!SetEvent(commitEvent)) {
        const DWORD error = GetLastError();
        return cancelAndFail(QStringLiteral("无法发送更新提交信号：%1").arg(lastErrorText(error)));
    }

    processExited = false;
    exitCode = 0;
    waitError = 0;
    if (!waitForSignalOrExit(commitAckEvent, 10000, &processExited, &exitCode, &waitError)) {
        if (processExited) {
            return cancelAndFail(QStringLiteral("更新程序在确认接管前已退出（退出码 %1）。").arg(exitCode));
        }
        if (waitError == WAIT_TIMEOUT) {
            return cancelAndFail(QStringLiteral("更新程序未在期限内确认接管更新任务，已取消本次更新。"));
        }
        return cancelAndFail(QStringLiteral("等待更新程序确认接管失败（%1）。").arg(lastErrorText(waitError)));
    }

    // 正常交接：关闭主进程持有的句柄即可；更新器持有更新门句柄，事件保持置位。
    CloseHandle(updaterProcess);
    updaterProcess = nullptr;
    closeSyncObjects();
    return true;
#else
    Q_UNUSED(payloadPath)
    Q_UNUSED(expectedSha256)
    if (errorOut)
        *errorOut = QStringLiteral("仅支持 Windows。");
    return false;
#endif
}

QString startupEventNameFromArgs(const QStringList &arguments)
{
    QString name;
    if (optionValue(arguments, QStringLiteral("--startup-event"), &name))
        return name.trimmed();
    return QString();
}

qint64 startupDeadlineMsFromArgs(const QStringList &arguments)
{
    QString value;
    if (!optionValue(arguments, QStringLiteral("--startup-deadline-ms"), &value))
        return 0;
    bool ok = false;
    const qint64 deadline = value.trimmed().toLongLong(&ok);
    return ok ? deadline : 0;
}

void recoverStaleUpdate(const QString &currentExePath)
{
    UpdateStateRecord state;
    if (!UpdateConfig::readState(&state))
        return;

    const QString current = UpdateGate::normalizeExePath(currentExePath);
    if (!UpdateGate::sameExecutablePath(state.target, current))
        return;

    // 更新器仍在运行（例如新版刚启动、尚未完成握手确认）时不要清理其状态和备份。
    if (isUpdaterProcessAlive(static_cast<DWORD>(state.pid)))
        return;

    const bool backupExists = !state.backup.isEmpty() && QFileInfo::exists(state.backup);
    QString currentSha;
    if (isHex64(state.sha256))
        currentSha = UpdateVerify::fileSha256(current);
    const bool runningIsUpdatedVersion =
        backupExists && isHex64(state.sha256)
        && currentSha.compare(state.sha256, Qt::CaseInsensitive) == 0;

    if (backupExists) {
        if (state.phase == QStringLiteral("Timeout")) {
            // 启动确认超时的遗留：保留旧版本备份，不自动删除。
            qWarning() << "BG Assistant 更新: 启动确认超时遗留的旧版本备份保留在:"
                       << state.backup;
        } else if (runningIsUpdatedVersion) {
            if (!QFile::remove(state.backup))
                qWarning() << "BG Assistant 更新: 清理遗留旧版本备份失败:" << state.backup;
        } else {
            // 当前运行的不是预期的新版本（例如旧版本已恢复）：保留备份文件供手动恢复，只清理状态。
            qWarning() << "BG Assistant 更新: 检测到遗留更新状态，旧版本备份保留在:"
                       << state.backup;
        }
    }
    UpdateConfig::clearState();

    const QString payload = UpdateConfig::payloadFilePath();
    if (QFileInfo::exists(payload))
        QFile::remove(payload);
    if (QFileInfo::exists(payload + QStringLiteral(".part")))
        QFile::remove(payload + QStringLiteral(".part"));

    const QFileInfo targetInfo(current);
    QDir targetDir(targetInfo.absolutePath());
    const QStringList staleStages = targetDir.entryList(
        QStringList() << (targetInfo.fileName() + QStringLiteral(".stage-*")),
        QDir::Files | QDir::Hidden | QDir::System);
    for (const QString &name : staleStages)
        QFile::remove(targetDir.filePath(name));
}

} // namespace SelfUpdate
