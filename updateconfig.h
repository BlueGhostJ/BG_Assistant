#ifndef UPDATECONFIG_H
#define UPDATECONFIG_H

#include <QString>
#include <QtGlobal>

// 自动更新相关的配置、临时文件路径与更新状态记录。
// 配置写在现有 BGAssistant.ini 的 [Update] 分组里，位置规则与程序其它配置一致。
struct UpdateStateRecord {
    QString target;
    QString backup;
    QString payload;
    QString sha256;
    QString phase;
    quint32 pid = 0;   // 写入该状态的更新器进程 PID
};

namespace UpdateConfig {

// 自动检查更新开关，默认开启。
bool autoCheckEnabled();
void setAutoCheckEnabled(bool enabled);

// 上次检查更新时间（UTC Unix 秒），0 表示从未检查。
qint64 lastCheckUtc();
void setLastCheckUtc(qint64 seconds);

// 是否到了自动检查的时间（默认每 24 小时一次）。
bool isAutoCheckDue();

QString updateDir();          // %LOCALAPPDATA%\BGAssistant\Update
QString payloadFilePath();    // updateDir/payload.exe
QString updaterFilePath();    // updateDir/updater.exe
QString stateFilePath();      // updateDir/update-state.ini

// 更新过程状态记录，用于更新器异常退出后的清理/恢复判断。
bool writeState(const UpdateStateRecord &state);
bool readState(UpdateStateRecord *state);
void clearState();

// 在目标 EXE 同目录生成一个当前不存在的唯一备份文件名。
QString uniqueBackupPath(const QString &targetPath);

} // namespace UpdateConfig

#endif // UPDATECONFIG_H
