#ifndef UPDATEGATE_H
#define UPDATEGATE_H

#include <QString>
#include <QStringList>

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

// 普通模式入口：创建/置位更新门事件。返回的事件句柄交给 closeUpdateGate 释放。
// 若另一个更新已在进行，返回 nullptr 并回填 errorOut。
void *createUpdateGate(const QString &targetExe, QString *errorOut = nullptr);

// 更新器模式使用：按名称打开或创建更新门事件，并确保其处于置位状态。
void *openOrCreateUpdateGateByName(const QString &name, QString *errorOut = nullptr);
void closeUpdateGate(void *handle);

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

#endif // UPDATEGATE_H
