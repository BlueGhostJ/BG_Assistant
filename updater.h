#ifndef UPDATER_H
#define UPDATER_H

#include <QByteArray>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QString>
#include <functional>

class QFile;
class QNetworkAccessManager;
class QNetworkReply;
class QSystemTrayIcon;
class QTimer;
class UpdateProgressDialog;

// ===== GitHub Release 检查 / EXE 下载校验 =====
struct ReleaseAsset {
    QString name;
    QString downloadUrl;
    QString digest;
    qint64 size = 0;
};

struct UpdateInfo {
    QString tagName;
    QString version;
    QString name;
    QString body;
    QString htmlUrl;
    QString preparationError;   // API 检查成功但更新准备（资产选择/摘要等）失败的原因
    QList<ReleaseAsset> assets;
    ReleaseAsset selectedAsset;
    QString expectedSha256;
    ReleaseAsset checksumAsset;
    bool hasChecksumAsset = false;
    bool newer = false;
    bool valid = false;
};

namespace UpdateVerify {
// 流式计算文件 SHA-256，返回小写十六进制字符串；失败返回空串并回填 errorOut。
QString fileSha256(const QString &filePath, QString *errorOut = nullptr);

// 校验文件是 PE 格式且机器类型与当前程序架构一致。
bool verifyPeFileForCurrentArch(const QString &filePath, QString *errorOut = nullptr);

// 当前程序架构名（x64 / x86 / arm64 / unknown）。
QString currentArchName();
} // namespace UpdateVerify

// 通过 GitHub REST API 检查最新正式 Release。
class UpdateChecker : public QObject
{
    Q_OBJECT

public:
    explicit UpdateChecker(QObject *parent = nullptr);

    void start();
    void abort();
    bool isRunning() const;

signals:
    void finished(bool ok, bool canceled, const UpdateInfo &info, const QString &error);

private:
    void onReplyFinished();
    void onTimeout();
    void finishWithError(const QString &error, bool canceled = false);

    QNetworkAccessManager *m_manager = nullptr;
    QPointer<QNetworkReply> m_reply;
    QTimer *m_timeoutTimer = nullptr;
    bool m_running = false;
    bool m_aborted = false;
};

// 下载 Release 的 Windows EXE 到用户可写临时目录，并完成大小/SHA-256/PE 架构校验。
class UpdateDownloader : public QObject
{
    Q_OBJECT

public:
    explicit UpdateDownloader(QObject *parent = nullptr);

    void start(const UpdateInfo &info, const QString &destinationPath);
    void abort();
    bool isRunning() const;

signals:
    void progress(qint64 received, qint64 total);
    void finished(bool ok, bool canceled, const QString &filePath,
                  const QString &sha256, const QString &error);

private:
    enum Stage {
        StageNone,
        StageChecksum,
        StagePayload
    };

    void beginChecksumDownload();
    void beginPayloadDownload(const QString &expectedSha256);
    void onChecksumFinished();
    void onPayloadFinished();
    void onTimeout();
    void cleanupReply();
    void cleanupPartFile();
    void finishError(const QString &error, bool canceled = false);
    void finishSuccess(const QString &sha256);

    QNetworkAccessManager *m_manager = nullptr;
    QPointer<QNetworkReply> m_reply;
    QTimer *m_timeoutTimer = nullptr;
    QFile *m_outputFile = nullptr;

    UpdateInfo m_info;
    QString m_destinationPath;
    QString m_partPath;
    QString m_expectedSha256;
    QByteArray m_checksumData;
    Stage m_stage = StageNone;
    bool m_running = false;
    bool m_aborted = false;
};

// ===== 普通模式自动更新流程与界面 =====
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

#endif // UPDATER_H
