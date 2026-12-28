#ifndef SELFUPDATE_H
#define SELFUPDATE_H

#include <QString>
#include <QStringList>

// 单 EXE 双模式中的更新模式（--self-update）以及普通模式下的安装启动入口。
namespace SelfUpdate {

// 更新模式入口：main.cpp 在普通功能分支之前调用。内部会运行 QApplication 事件循环并返回退出码。
int run(const QStringList &arguments);

// 普通模式调用：校验 payload、复制为 updater.exe、创建更新门并启动更新模式，
// 等待更新器接管更新门后返回。成功返回 true。
bool launchInstaller(const QString &payloadPath, const QString &expectedSha256, QString *errorOut = nullptr);

// 从普通模式命令行里提取 --startup-event 的值（没有则返回空串）。
QString startupEventNameFromArgs(const QStringList &arguments);
// 从新版启动命令行里提取 --startup-deadline-ms 的值（没有则返回 0）。
qint64 startupDeadlineMsFromArgs(const QStringList &arguments);

// 普通模式启动时清理更新器异常退出遗留的状态/备份/临时文件。
void recoverStaleUpdate(const QString &currentExePath);

} // namespace SelfUpdate

#endif // SELFUPDATE_H
