#ifndef UPDATECHECKER_H
#define UPDATECHECKER_H

#include <QByteArray>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QString>

class QFile;
class QNetworkAccessManager;
class QNetworkReply;
class QTimer;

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

#endif // UPDATECHECKER_H
