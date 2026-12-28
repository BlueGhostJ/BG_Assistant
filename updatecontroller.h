#ifndef UPDATECONTROLLER_H
#define UPDATECONTROLLER_H

#include <QObject>
#include <QString>
#include <functional>

#include "updatechecker.h"

class QSystemTrayIcon;
class UpdateProgressDialog;

// 普通模式下的自动更新控制器：后台检查、下载、校验、提示并请求进入更新安装阶段。
class UpdateController : public QObject
{
    Q_OBJECT

public:
    explicit UpdateController(QObject *parent = nullptr);
    ~UpdateController() override;

    void setTrayIcon(QSystemTrayIcon *tray);
    void setInstallHandler(std::function<bool(const QString &, const QString &, QString *)> handler);

    void startAutoCheckIfDue();
    void checkManually();
    void showSettingsDialog();
    void showReadyDialog();

private:
    enum class State {
        Idle,
        Checking,
        Downloading,
        Ready,
        Installing
    };

    void beginCheck(bool manual);
    void startDownload(bool manual);
    void showProgressDialog(const QString &title, const QString &message,
                            bool indeterminate, std::function<void()> cancelCallback);
    void closeProgressDialog();
    void onCheckFinished(bool ok, bool canceled, const UpdateInfo &info, const QString &error);
    void onDownloadProgress(qint64 received, qint64 total);
    void onDownloadFinished(bool ok, bool canceled, const QString &filePath,
                            const QString &sha256, const QString &error);

    State m_state = State::Idle;
    UpdateChecker *m_checker = nullptr;
    UpdateDownloader *m_downloader = nullptr;
    UpdateProgressDialog *m_progressDialog = nullptr;
    QSystemTrayIcon *m_tray = nullptr;
    std::function<bool(const QString &, const QString &, QString *)> m_installHandler;

    UpdateInfo m_info;
    QString m_payloadPath;
    QString m_payloadSha256;
    bool m_manual = false;
    bool m_promptOpen = false;
};

#endif // UPDATECONTROLLER_H
