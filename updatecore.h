#ifndef UPDATECORE_H
#define UPDATECORE_H

#include <QString>
#include <QStringList>
#include <QVector>
#include <QtGlobal>

// ===== 版本号 =====
#ifndef BGASSISTANT_VERSION
#error "BGASSISTANT_VERSION 由 CMakeLists.txt 的 project(BGAssistant VERSION ...) 注入，请使用 CMake 构建"
#endif

namespace AppVersion {

// 当前程序版本（例如 "1.1"）。
QString current();

// 解析版本号。兼容 "1.1"、"1.1.0"、"v1.1" 这类写法，只接受数字分段。
// 解析成功返回 true，parts 非空时回填各段数字。
bool parse(const QString &text, QVector<int> *parts = nullptr);

// 数字版本比较：left > right 返回 1，相等返回 0，left < right 返回 -1。
// 任一版本号无效时返回 0（调用方应先用 parse 判断有效性）。
int compare(const QString &left, const QString &right);

// candidate 是否为合法的、严格高于 baseline 的版本。
// 任一版本号无效时一律返回 false（无效版本号不能触发更新）。
bool isNewer(const QString &candidate, const QString &baseline);

} // namespace AppVersion

// ===== 自动更新配置 / 临时文件 / 状态记录 =====
// 自动更新相关的配置、临时文件路径与更新状态记录。
// 配置写在现有 BGAssistant.ini 的 [Update] 分组里，位置规则与程序其它配置一致。
struct UpdateStateRecord {
    QString transactionId;
    QString target;
    QString backup;
    QString payload;
    QString sha256;
    QString newVersion;
    QString oldVersion;
    QString phase;
    quint32 pid = 0;   // 写入该状态的更新器进程 PID
};

namespace UpdateConfig {

// 自动检查更新开关，默认开启。
bool autoCheckEnabled();
void setAutoCheckEnabled(bool enabled);

// 上次成功检查更新时间（UTC Unix 秒），0 表示从未成功检查。
qint64 lastCheckUtc();
// 写入成功检查时间；返回是否确实写入成功（失败时由调用方记录日志）。
bool setLastCheckUtc(qint64 seconds);

// 是否到了自动检查的时间（默认每 24 小时一次）。
bool isAutoCheckDue();

QString updateDir();          // %LOCALAPPDATA%\BGAssistant\Update
QString payloadFilePath();    // updateDir/payload.exe
QString updaterFilePath();    // updateDir/updater.exe
QString stateFilePath();      // updateDir/update-state.ini

// 更新过程状态记录，用于更新器异常退出后的清理/恢复判断。
// 写入后需调用 verifyState() 重新读取校验，确认事务信息确实持久化。
bool writeState(const UpdateStateRecord &state, QString *errorOut = nullptr);
bool readState(UpdateStateRecord *state);
bool verifyState(const UpdateStateRecord &expected, QString *errorOut = nullptr);
void clearState();

// 在目标 EXE 同目录生成一个当前不存在的唯一备份文件名。
QString uniqueBackupPath(const QString &targetPath);

} // namespace UpdateConfig

// ===== 更新互斥 =====
// 更新互斥：基于当前 EXE 完整路径命名的事件/互斥体。
//  · 更新门事件：置位表示“正在更新”，普通实例检测到后禁止再启动新的功能子进程；
//  · 启动锁：功能子进程启动与更新器最终扫描/替换之间串行化，消除“刚扫描完又冒出子进程”的竞态。
class UpdateLaunchLock
{
public:
    UpdateLaunchLock();
    ~UpdateLaunchLock();
    UpdateLaunchLock(const UpdateLaunchLock &) = delete;
    UpdateLaunchLock &operator=(const UpdateLaunchLock &) = delete;

    bool acquire(const QString &targetExePath, QString *errorOut = nullptr, int timeoutMs = 5000);
    void release();
    bool isAcquired() const;

private:
    void *m_handle = nullptr;
};

namespace UpdateGate {

// Windows 路径规范化（绝对路径、长路径、统一分隔符），比较时忽略大小写。
QString normalizeExePath(const QString &path);
bool sameExecutablePath(const QString &left, const QString &right);

QString gateEventNameFor(const QString &targetExe);
QString launchMutexNameFor(const QString &targetExe);

// 普通模式入口：创建本次更新的更新门事件（初始未置位，由主程序收到 READY 后置位）。
// 返回的事件句柄交给 closeUpdateGate 释放。若另一个更新已在进行，返回 nullptr 并回填 errorOut。
void *createUpdateGate(const QString &targetExe, QString *errorOut = nullptr);
bool setUpdateGate(void *handle, bool signaled, QString *errorOut = nullptr);
void closeUpdateGate(void *handle);

// 更新器模式使用：按名称打开主程序已经创建的更新门事件；不存在时失败，绝不自行创建。
void *openUpdateGateByName(const QString &name, QString *errorOut = nullptr);

// 打开主程序已经创建的命名事件（READY/COMMIT/CANCEL/ACK/启动确认）；不存在时失败，绝不自行创建。
void *openNamedEvent(const QString &name, QString *errorOut = nullptr);

// 通知一个命名事件（新版启动确认事件等）。
bool signalEventByName(const QString &eventName);

// 生成唯一的本地命名事件名（Local\BGAssistant_<prefix>_<pid>_<随机数>）。
QString makeUniqueEventName(const QString &prefix);

// 以当前用户可跨完整性级别访问的安全描述符创建命名事件（供 UAC 提权后的新旧进程握手使用）。
void *createNamedEvent(const QString &name, bool manualReset, bool initialState,
                       QString *errorOut = nullptr);

// 启动一个 BGAssistant 功能子进程（superLock / RouteManager / PortProxyManager / ChromeMultiOpen）。
// 启动前在启动锁内检查更新门事件；更新进行中返回 false 并回填 errorOut。
bool launchSelfFeature(const QStringList &extraArgs, bool requireAdmin, QString *errorOut = nullptr);

} // namespace UpdateGate

#endif // UPDATECORE_H
