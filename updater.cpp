#include "updater.h"
#include "updatecore.h"

#include <QAbstractButton>
#include <QByteArrayView>
#include <QCloseEvent>
#include <QDateTime>
#include <QCryptographicHash>
#include <QDebug>
#include <QDialog>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFont>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QJsonValue>
#include <QLabel>
#include <QMessageBox>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QProgressBar>
#include <QPushButton>
#include <QRegularExpression>
#include <QStringList>
#include <QSystemTrayIcon>
#include <QTextBrowser>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>

namespace {

const char kLatestReleaseUrl[] =
    "https://api.github.com/repos/BlueGhostJ/BG_Assistant/releases/latest";

QString userAgent()
{
    return QStringLiteral("BGAssistant/%1").arg(AppVersion::current());
}

QNetworkRequest makeRequest(const QUrl &url, int transferTimeoutMs)
{
    QNetworkRequest request(url);
    request.setHeader(QNetworkRequest::UserAgentHeader, userAgent());
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::NoLessSafeRedirectPolicy);
    request.setMaximumRedirectsAllowed(5);
    request.setTransferTimeout(transferTimeoutMs);
    return request;
}

QString formatBytes(qint64 bytes)
{
    if (bytes < 1024)
        return QStringLiteral("%1 B").arg(bytes);
    if (bytes < 1024 * 1024)
        return QStringLiteral("%1 KB").arg(QString::number(bytes / 1024.0, 'f', 1));
    return QStringLiteral("%1 MB").arg(QString::number(bytes / (1024.0 * 1024.0), 'f', 1));
}

enum class ProgramArch {
    X64,
    X86,
    Arm64,
    Unknown
};

ProgramArch currentArch()
{
#if defined(_M_ARM64) || defined(__aarch64__)
    return ProgramArch::Arm64;
#elif defined(_M_X64) || defined(__x86_64__)
    return ProgramArch::X64;
#elif defined(_M_IX86) || defined(__i386__)
    return ProgramArch::X86;
#else
    return ProgramArch::Unknown;
#endif
}

QString archName(ProgramArch arch)
{
    switch (arch) {
    case ProgramArch::X64:
        return QStringLiteral("x64");
    case ProgramArch::X86:
        return QStringLiteral("x86");
    case ProgramArch::Arm64:
        return QStringLiteral("arm64");
    default:
        return QStringLiteral("未知架构");
    }
}

bool hasToken(const QString &lowerText, const QString &token)
{
    int from = 0;
    while (true) {
        const int index = lowerText.indexOf(token, from);
        if (index < 0)
            return false;
        const int end = index + token.size();
        const bool leftOk = (index == 0) || !lowerText.at(index - 1).isLetterOrNumber();
        const bool rightOk = (end >= lowerText.size()) || !lowerText.at(end).isLetterOrNumber();
        if (leftOk && rightOk)
            return true;
        from = index + 1;
    }
}

ProgramArch detectArchFromName(const QString &assetName)
{
    const QString lower = assetName.toLower();
    const QStringList armTokens = {QStringLiteral("arm64"), QStringLiteral("aarch64")};
    for (const QString &token : armTokens) {
        if (hasToken(lower, token))
            return ProgramArch::Arm64;
    }

    const QStringList x64Tokens = {
        QStringLiteral("x64"), QStringLiteral("amd64"), QStringLiteral("win64"),
        QStringLiteral("64bit"), QStringLiteral("64-bit"), QStringLiteral("x86-64"),
        QStringLiteral("x86_64")
    };
    for (const QString &token : x64Tokens) {
        if (hasToken(lower, token))
            return ProgramArch::X64;
    }

    const QStringList x86Tokens = {
        QStringLiteral("x86"), QStringLiteral("win32"), QStringLiteral("i386"),
        QStringLiteral("i686"), QStringLiteral("32bit"), QStringLiteral("32-bit")
    };
    for (const QString &token : x86Tokens) {
        if (hasToken(lower, token))
            return ProgramArch::X86;
    }
    return ProgramArch::Unknown;
}

bool isBgAssistantExeName(const QString &assetName)
{
    const QString lower = assetName.toLower();
    if (!lower.endsWith(QStringLiteral(".exe")))
        return false;
    if (lower.contains(QStringLiteral("source")))
        return false;
    QString compact;
    compact.reserve(lower.size());
    for (const QChar ch : lower) {
        if (ch.isLetterOrNumber())
            compact += ch;
    }
    return compact.contains(QStringLiteral("bgassistant"));
}

QString parseDigestSha256(const QString &digest, QString *errorOut)
{
    if (errorOut)
        errorOut->clear();
    const QString value = digest.trimmed();
    if (value.isEmpty())
        return QString();

    const QString lower = value.toLower();
    if (!lower.startsWith(QStringLiteral("sha256:")))
        return QString();

    const QString hex = lower.mid(7).trimmed();
    if (hex.size() != 64) {
        if (errorOut)
            *errorOut = QStringLiteral("Release 的 sha256 摘要格式无效。");
        return QString();
    }
    for (const QChar ch : hex) {
        const QChar c = ch.toLower();
        if (!((c >= QLatin1Char('0') && c <= QLatin1Char('9'))
              || (c >= QLatin1Char('a') && c <= QLatin1Char('f')))) {
            if (errorOut)
                *errorOut = QStringLiteral("Release 的 sha256 摘要包含非法字符。");
            return QString();
        }
    }
    return hex;
}

bool looksLikeChecksumAsset(const QString &assetName)
{
    const QString lower = assetName.toLower();
    if (lower.endsWith(QStringLiteral(".exe")))
        return false;
    const QStringList tokens = {
        QStringLiteral("sha256sums"), QStringLiteral("sha256sum"),
        QStringLiteral("checksums"), QStringLiteral("checksum"),
        QStringLiteral("sha256")
    };
    for (const QString &token : tokens) {
        if (hasToken(lower, token))
            return true;
    }
    return false;
}

bool selectReleaseAsset(UpdateInfo *info, QString *errorOut)
{
    errorOut->clear();
    const ProgramArch hostArch = currentArch();
    const QString hostArchName = archName(hostArch);

    QList<ReleaseAsset> exactMatches;
    QList<ReleaseAsset> neutralMatches;
    QStringList otherArchNames;
    QStringList exeNames;

    for (const ReleaseAsset &asset : info->assets) {
        if (!isBgAssistantExeName(asset.name))
            continue;
        exeNames.append(asset.name);
        const ProgramArch assetArch = detectArchFromName(asset.name);
        if (assetArch == hostArch && hostArch != ProgramArch::Unknown)
            exactMatches.append(asset);
        else if (assetArch == ProgramArch::Unknown)
            neutralMatches.append(asset);
        else
            otherArchNames.append(asset.name);
    }

    auto joinNames = [](const QList<ReleaseAsset> &assets) {
        QStringList names;
        for (const ReleaseAsset &asset : assets)
            names.append(asset.name);
        return names.join(QStringLiteral("、"));
    };

    ReleaseAsset selected;
    if (exactMatches.size() == 1) {
        selected = exactMatches.first();
    } else if (exactMatches.size() > 1) {
        *errorOut = QStringLiteral("Release 中存在多个适用于当前架构（%1）的 Windows 可执行文件，无法确定下载哪一个：%2。")
                        .arg(hostArchName, joinNames(exactMatches));
        return false;
    } else if (neutralMatches.size() == 1) {
        selected = neutralMatches.first();
    } else if (neutralMatches.size() > 1) {
        *errorOut = QStringLiteral("Release 中存在多个未标注架构的 Windows 可执行文件，无法确定下载哪一个：%1。")
                        .arg(joinNames(neutralMatches));
        return false;
    } else if (!otherArchNames.isEmpty()) {
        *errorOut = QStringLiteral("Release 中没有与当前程序架构（%1）匹配的 Windows 可执行文件。现有资产：%2。")
                        .arg(hostArchName, otherArchNames.join(QStringLiteral("、")));
        return false;
    } else {
        *errorOut = QStringLiteral("Release 中未找到 BGAssistant 的 Windows 可执行文件（.exe）。");
        return false;
    }

    if (selected.downloadUrl.trimmed().isEmpty()) {
        *errorOut = QStringLiteral("选中的 Release 资产缺少 download_url。");
        return false;
    }
    if (selected.size <= 0) {
        *errorOut = QStringLiteral("选中的 Release 资产缺少文件大小信息，无法校验下载文件。");
        return false;
    }

    info->selectedAsset = selected;

    QString digestError;
    info->expectedSha256 = parseDigestSha256(selected.digest, &digestError);
    if (!digestError.isEmpty()) {
        *errorOut = digestError;
        return false;
    }

    if (info->expectedSha256.isEmpty()) {
        QList<ReleaseAsset> checksumCandidates;
        for (const ReleaseAsset &asset : info->assets) {
            if (asset.name.compare(selected.name, Qt::CaseInsensitive) == 0)
                continue;
            if (!asset.downloadUrl.trimmed().isEmpty() && looksLikeChecksumAsset(asset.name))
                checksumCandidates.append(asset);
        }

        if (!checksumCandidates.isEmpty()) {
            ReleaseAsset chosen;
            int exactIndex = -1;
            const QStringList exactSuffixes = {
                QStringLiteral(".sha256"), QStringLiteral(".sha256.txt"),
                QStringLiteral(".sha256sum"), QStringLiteral(".sha256sums.txt")
            };
            for (int i = 0; i < checksumCandidates.size(); ++i) {
                const QString lowerName = checksumCandidates.at(i).name.toLower();
                for (const QString &suffix : exactSuffixes) {
                    if (lowerName == selected.name.toLower() + suffix) {
                        exactIndex = i;
                        break;
                    }
                }
                if (exactIndex >= 0)
                    break;
            }

            if (exactIndex >= 0) {
                chosen = checksumCandidates.at(exactIndex);
            } else if (checksumCandidates.size() == 1) {
                chosen = checksumCandidates.first();
            } else {
                QStringList names;
                for (const ReleaseAsset &asset : checksumCandidates)
                    names.append(asset.name);
                *errorOut = QStringLiteral("Release 中存在多个 SHA-256 校验文件，无法确定使用哪一个：%1。")
                                .arg(names.join(QStringLiteral("、")));
                return false;
            }
            info->hasChecksumAsset = true;
            info->checksumAsset = chosen;
        } else {
            *errorOut = QStringLiteral("该 Release 未提供可验证的 SHA-256 摘要或校验文件，已停止更新。");
            return false;
        }
    }

    return true;
}

QString parseChecksumForAsset(const QByteArray &data, const QString &assetName,
                              const QString &checksumAssetName, QString *errorOut)
{
    errorOut->clear();
    const QString targetName = QFileInfo(assetName).fileName().toLower();

    static const QRegularExpression bsdPattern(
        QStringLiteral("^SHA256\\s*\\(\\s*(.+?)\\s*\\)\\s*=\\s*([0-9a-fA-F]{64})\\s*$"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression gnuPattern(
        QStringLiteral("^([0-9a-fA-F]{64})\\s+[*]?(.+?)\\s*$"));
    static const QRegularExpression barePattern(
        QStringLiteral("^([0-9a-fA-F]{64})$"));

    const QString text = QString::fromUtf8(data);
    const QStringList lines = text.split(QLatin1Char('\n'));
    QString bareHash;
    bool hasBareHash = false;

    for (QString line : lines) {
        line = line.trimmed();
        if (line.isEmpty() || line.startsWith(QLatin1Char('#')))
            continue;

        QRegularExpressionMatch match = bsdPattern.match(line);
        if (match.hasMatch()) {
            const QString name = QFileInfo(match.captured(1)).fileName().toLower();
            if (name == targetName)
                return match.captured(2).toLower();
            continue;
        }

        match = gnuPattern.match(line);
        if (match.hasMatch()) {
            const QString name = QFileInfo(match.captured(2)).fileName().toLower();
            if (name == targetName)
                return match.captured(1).toLower();
            continue;
        }

        match = barePattern.match(line);
        if (match.hasMatch())
        {
            if (!hasBareHash) {
                hasBareHash = true;
                bareHash = match.captured(1).toLower();
            } else if (bareHash != match.captured(1).toLower()) {
                *errorOut = QStringLiteral("校验文件中存在多个不同的 SHA-256 值，无法确定预期摘要。");
                return QString();
            }
        }
    }

    // 像 BGAssistant.exe.sha256 这种单文件校验资产，内容可能只有一行哈希值。
    const QString checksumLower = checksumAssetName.toLower();
    if (hasBareHash && checksumLower.startsWith(assetName.toLower() + QLatin1Char('.')))
        return bareHash;

    *errorOut = QStringLiteral("校验文件中未找到与 %1 匹配的 SHA-256 摘要。").arg(assetName);
    return QString();
}

QString parseDownloadErrorMessage(const QByteArray &body)
{
    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(body, &parseError);
    if (parseError.error == QJsonParseError::NoError && doc.isObject()) {
        const QString message = doc.object().value(QStringLiteral("message")).toString().trimmed();
        if (!message.isEmpty())
            return message;
    }
    return QString();
}

} // namespace

QString UpdateVerify::currentArchName()
{
    return archName(currentArch());
}

QString UpdateVerify::fileSha256(const QString &filePath, QString *errorOut)
{
    if (errorOut)
        errorOut->clear();
    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly)) {
        if (errorOut)
            *errorOut = QStringLiteral("无法读取文件：%1").arg(file.errorString());
        return QString();
    }

    QCryptographicHash hash(QCryptographicHash::Sha256);
    constexpr qint64 kBufferSize = 64 * 1024;
    QByteArray buffer;
    buffer.resize(int(kBufferSize));
    while (!file.atEnd()) {
        const qint64 read = file.read(buffer.data(), kBufferSize);
        if (read < 0) {
            if (errorOut)
                *errorOut = QStringLiteral("读取文件失败：%1").arg(file.errorString());
            return QString();
        }
        if (read > 0)
            hash.addData(QByteArrayView(buffer.constData(), qsizetype(read)));
    }
    return QString::fromLatin1(hash.result().toHex());
}

bool UpdateVerify::verifyPeFileForCurrentArch(const QString &filePath, QString *errorOut)
{
    if (errorOut)
        errorOut->clear();
#ifdef _WIN32
    const ProgramArch hostArch = currentArch();
    quint16 expectedMachine = 0;
    switch (hostArch) {
    case ProgramArch::X64:
        expectedMachine = 0x8664;
        break;
    case ProgramArch::X86:
        expectedMachine = 0x014C;
        break;
    case ProgramArch::Arm64:
        expectedMachine = 0xAA64;
        break;
    default:
        if (errorOut)
            *errorOut = QStringLiteral("无法识别当前程序架构，不能校验更新文件。");
        return false;
    }

    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly)) {
        if (errorOut)
            *errorOut = QStringLiteral("无法打开更新文件：%1").arg(file.errorString());
        return false;
    }
    if (file.size() < 64) {
        if (errorOut)
            *errorOut = QStringLiteral("更新文件过小，不是有效的 Windows 可执行文件。");
        return false;
    }

    const QByteArray dosHeader = file.read(64);
    if (dosHeader.size() < 64 || dosHeader.at(0) != 'M' || dosHeader.at(1) != 'Z') {
        if (errorOut)
            *errorOut = QStringLiteral("更新文件不是有效的 Windows PE 可执行文件（缺少 MZ 头）。");
        return false;
    }

    auto byteAt = [](const QByteArray &bytes, int index) -> quint32 {
        return static_cast<quint32>(static_cast<quint8>(bytes.at(index)));
    };
    const quint32 peOffset = byteAt(dosHeader, 0x3C) | (byteAt(dosHeader, 0x3D) << 8)
                             | (byteAt(dosHeader, 0x3E) << 16) | (byteAt(dosHeader, 0x3F) << 24);
    if (peOffset < 64 || file.size() < qint64(peOffset) + 6) {
        if (errorOut)
            *errorOut = QStringLiteral("更新文件的 PE 头偏移无效。");
        return false;
    }
    if (!file.seek(qint64(peOffset))) {
        if (errorOut)
            *errorOut = QStringLiteral("无法定位更新文件的 PE 头。");
        return false;
    }
    const QByteArray peHeader = file.read(6);
    if (peHeader.size() < 6 || peHeader.at(0) != 'P' || peHeader.at(1) != 'E'
        || peHeader.at(2) != '\0' || peHeader.at(3) != '\0') {
        if (errorOut)
            *errorOut = QStringLiteral("更新文件缺少有效的 PE 签名。");
        return false;
    }
    const quint16 machine = static_cast<quint16>(byteAt(peHeader, 4) | (byteAt(peHeader, 5) << 8));
    if (machine != expectedMachine) {
        if (errorOut) {
            *errorOut = QStringLiteral("更新文件架构与当前程序不一致（当前 %1 / 文件机器类型 0x%2）。")
                            .arg(archName(hostArch))
                            .arg(machine, 4, 16, QLatin1Char('0'));
        }
        return false;
    }
    return true;
#else
    Q_UNUSED(filePath)
    if (errorOut)
        *errorOut = QStringLiteral("仅支持 Windows。");
    return false;
#endif
}

// ---------------------------------------------------------------------------
// UpdateChecker
// ---------------------------------------------------------------------------

UpdateChecker::UpdateChecker(QObject *parent)
    : QObject(parent)
    , m_manager(new QNetworkAccessManager(this))
    , m_timeoutTimer(new QTimer(this))
{
    m_timeoutTimer->setSingleShot(true);
    connect(m_timeoutTimer, &QTimer::timeout, this, &UpdateChecker::onTimeout);
}

void UpdateChecker::start()
{
    if (m_running)
        return;
    m_running = true;
    m_aborted = false;

    const QUrl url(QString::fromLatin1(kLatestReleaseUrl));
    QNetworkRequest request = makeRequest(url, 15000);
    request.setRawHeader("Accept", "application/vnd.github+json");
    request.setRawHeader("X-GitHub-Api-Version", "2022-11-28");

    m_reply = m_manager->get(request);
    connect(m_reply.data(), &QNetworkReply::finished, this, &UpdateChecker::onReplyFinished);
    m_timeoutTimer->start(25000);
}

void UpdateChecker::abort()
{
    if (!m_running)
        return;
    m_aborted = true;
    finishWithError(QStringLiteral("已取消检查。"), true);
}

bool UpdateChecker::isRunning() const
{
    return m_running;
}

void UpdateChecker::onTimeout()
{
    finishWithError(QStringLiteral("检查更新超时，请检查网络连接后重试。"));
}

void UpdateChecker::finishWithError(const QString &error, bool canceled)
{
    if (!m_running)
        return;
    m_running = false;
    m_timeoutTimer->stop();
    if (m_reply) {
        QNetworkReply *reply = m_reply.data();
        m_reply.clear();
        reply->disconnect(this);
        reply->abort();
        reply->deleteLater();
    }
    emit finished(false, canceled, UpdateInfo(), error);
}

void UpdateChecker::onReplyFinished()
{
    if (!m_running)
        return;
    m_timeoutTimer->stop();

    QNetworkReply *reply = m_reply.data();
    m_reply.clear();
    if (!reply) {
        finishWithError(QStringLiteral("网络请求意外中断。"));
        return;
    }
    reply->disconnect(this);

    const QNetworkReply::NetworkError netError = reply->error();
    const QString netErrorString = reply->errorString();
    const int statusCode = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    const QByteArray body = reply->readAll();
    const QByteArray remaining = reply->rawHeader("X-RateLimit-Remaining");
    reply->deleteLater();

    if (m_aborted) {
        m_running = false;
        emit finished(false, true, UpdateInfo(), QStringLiteral("已取消检查。"));
        return;
    }

    if (netError != QNetworkReply::NoError && statusCode == 0) {
        finishWithError(QStringLiteral("网络请求失败：%1").arg(netErrorString));
        return;
    }

    if (statusCode != 200) {
        const QString apiMessage = parseDownloadErrorMessage(body);
        if (statusCode == 403 || statusCode == 429) {
            if (statusCode == 429 || remaining.trimmed() == "0")
                finishWithError(QStringLiteral("GitHub API 请求已达限流，请稍后重试。"));
            else
                finishWithError(QStringLiteral("GitHub API 拒绝请求（HTTP %1）%2")
                                    .arg(statusCode)
                                    .arg(apiMessage.isEmpty() ? QString() : QStringLiteral("：") + apiMessage));
            return;
        }
        if (statusCode == 404) {
            finishWithError(QStringLiteral("未找到 GitHub Release（HTTP 404）。"));
            return;
        }
        finishWithError(QStringLiteral("GitHub 返回 HTTP %1%2")
                            .arg(statusCode)
                            .arg(apiMessage.isEmpty() ? QString() : QStringLiteral("：") + apiMessage));
        return;
    }

    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(body, &parseError);
    if (parseError.error != QJsonParseError::NoError) {
        finishWithError(QStringLiteral("GitHub 返回的 JSON 无法解析：%1").arg(parseError.errorString()));
        return;
    }
    if (!doc.isObject()) {
        finishWithError(QStringLiteral("GitHub 返回的数据格式无效（不是 JSON 对象）。"));
        return;
    }

    const QJsonObject root = doc.object();
    if (root.value(QStringLiteral("draft")).toBool(false)
        || root.value(QStringLiteral("prerelease")).toBool(false)) {
        finishWithError(QStringLiteral("GitHub 最新 Release 为草稿或预发布版本，已跳过更新。"));
        return;
    }

    const QString tagName = root.value(QStringLiteral("tag_name")).toString().trimmed();
    if (tagName.isEmpty()) {
        finishWithError(QStringLiteral("Release 缺少 tag_name 字段。"));
        return;
    }
    if (!AppVersion::parse(tagName)) {
        finishWithError(QStringLiteral("Release 版本号无效：%1").arg(tagName));
        return;
    }

    UpdateInfo info;
    info.valid = true;
    info.tagName = tagName;
    QString displayVersion = tagName;
    if (displayVersion.startsWith(QLatin1Char('v')) || displayVersion.startsWith(QLatin1Char('V')))
        displayVersion.remove(0, 1);
    info.version = displayVersion.trimmed();
    info.name = root.value(QStringLiteral("name")).toString();
    info.body = root.value(QStringLiteral("body")).toString();
    info.htmlUrl = root.value(QStringLiteral("html_url")).toString();

    const QJsonValue assetsValue = root.value(QStringLiteral("assets"));
    if (!assetsValue.isArray()) {
        finishWithError(QStringLiteral("Release 缺少 assets 列表。"));
        return;
    }
    const QJsonArray assetsArray = assetsValue.toArray();
    for (const QJsonValue &value : assetsArray) {
        if (!value.isObject())
            continue;
        const QJsonObject obj = value.toObject();
        ReleaseAsset asset;
        asset.name = obj.value(QStringLiteral("name")).toString();
        asset.downloadUrl = obj.value(QStringLiteral("browser_download_url")).toString();
        asset.digest = obj.value(QStringLiteral("digest")).toString();
        asset.size = static_cast<qint64>(obj.value(QStringLiteral("size")).toDouble(0));
        if (asset.name.isEmpty() && asset.downloadUrl.isEmpty())
            continue;
        info.assets.append(asset);
    }

    info.newer = AppVersion::isNewer(info.version, AppVersion::current());
    if (!info.newer) {
        m_running = false;
        emit finished(true, false, info, QString());
        return;
    }

    QString assetError;
    if (!selectReleaseAsset(&info, &assetError)) {
        // API 请求与 Release 信息解析已经成功；资产缺失/选择歧义属于后续下载准备问题，
        // 仍应通过 finished(true, ...) 记录成功检查时间，再由控制器提示准备失败。
        info.preparationError = assetError;
        m_running = false;
        emit finished(true, false, info, QString());
        return;
    }

    m_running = false;
    emit finished(true, false, info, QString());
}

// ---------------------------------------------------------------------------
// UpdateDownloader
// ---------------------------------------------------------------------------

UpdateDownloader::UpdateDownloader(QObject *parent)
    : QObject(parent)
    , m_manager(new QNetworkAccessManager(this))
    , m_timeoutTimer(new QTimer(this))
{
    m_timeoutTimer->setSingleShot(true);
    connect(m_timeoutTimer, &QTimer::timeout, this, &UpdateDownloader::onTimeout);
}

void UpdateDownloader::start(const UpdateInfo &info, const QString &destinationPath)
{
    if (m_running)
        return;

    m_info = info;
    m_destinationPath = QDir::toNativeSeparators(destinationPath);
    m_partPath = m_destinationPath + QStringLiteral(".part");
    m_checksumData.clear();
    m_expectedSha256.clear();
    m_stage = StageNone;
    m_running = true;
    m_aborted = false;

    const QString dirPath = QFileInfo(m_destinationPath).absolutePath();
    if (!QDir().mkpath(dirPath)) {
        finishError(QStringLiteral("无法创建更新临时目录：%1").arg(dirPath));
        return;
    }
    if (QFileInfo::exists(m_partPath) && !QFile::remove(m_partPath)) {
        finishError(QStringLiteral("无法清理旧的下载临时文件：%1").arg(m_partPath));
        return;
    }
    if (QFileInfo::exists(m_destinationPath) && !QFile::remove(m_destinationPath)) {
        finishError(QStringLiteral("无法清理旧的更新文件：%1").arg(m_destinationPath));
        return;
    }

    if (!m_info.expectedSha256.isEmpty()) {
        beginPayloadDownload(m_info.expectedSha256);
        return;
    }
    if (m_info.hasChecksumAsset && !m_info.checksumAsset.downloadUrl.trimmed().isEmpty()) {
        beginChecksumDownload();
        return;
    }
    finishError(QStringLiteral("该 Release 未提供可验证的 SHA-256 摘要或校验文件，已停止下载。"));
}

void UpdateDownloader::abort()
{
    if (!m_running)
        return;
    m_aborted = true;
    finishError(QStringLiteral("已取消下载。"), true);
}

bool UpdateDownloader::isRunning() const
{
    return m_running;
}

void UpdateDownloader::cleanupReply()
{
    if (m_reply) {
        QNetworkReply *reply = m_reply.data();
        m_reply.clear();
        reply->disconnect(this);
        reply->abort();
        reply->deleteLater();
    }
}

void UpdateDownloader::cleanupPartFile()
{
    if (m_outputFile) {
        if (m_outputFile->isOpen())
            m_outputFile->close();
        m_outputFile->deleteLater();
        m_outputFile = nullptr;
    }
    if (!m_partPath.isEmpty() && QFileInfo::exists(m_partPath))
        QFile::remove(m_partPath);
}

void UpdateDownloader::finishError(const QString &error, bool canceled)
{
    if (!m_running)
        return;
    m_running = false;
    m_timeoutTimer->stop();
    cleanupReply();
    cleanupPartFile();
    m_stage = StageNone;
    m_checksumData.clear();
    emit finished(false, canceled, QString(), QString(), error);
}

void UpdateDownloader::finishSuccess(const QString &sha256)
{
    if (!m_running)
        return;
    m_running = false;
    m_timeoutTimer->stop();
    cleanupReply();
    if (m_outputFile) {
        if (m_outputFile->isOpen())
            m_outputFile->close();
        m_outputFile->deleteLater();
        m_outputFile = nullptr;
    }
    m_stage = StageNone;
    m_checksumData.clear();
    emit finished(true, false, m_destinationPath, sha256, QString());
}

void UpdateDownloader::onTimeout()
{
    finishError(QStringLiteral("下载超时，请检查网络连接后重新下载。"));
}

void UpdateDownloader::beginChecksumDownload()
{
    m_stage = StageChecksum;
    m_checksumData.clear();
    m_timeoutTimer->start(30000);

    const QUrl url(m_info.checksumAsset.downloadUrl.trimmed());
    QNetworkRequest request = makeRequest(url, 20000);
    request.setRawHeader("Accept", "application/octet-stream");
    m_reply = m_manager->get(request);

    QNetworkReply *reply = m_reply.data();
    connect(reply, &QNetworkReply::readyRead, this, [this, reply]() {
        if (!m_running || m_reply.data() != reply)
            return;
        m_checksumData.append(reply->readAll());
        if (m_checksumData.size() > 2 * 1024 * 1024)
            finishError(QStringLiteral("SHA-256 校验文件过大，无法解析。"));
    });
    connect(reply, &QNetworkReply::finished, this, &UpdateDownloader::onChecksumFinished);
}

void UpdateDownloader::onChecksumFinished()
{
    if (!m_running)
        return;
    m_timeoutTimer->stop();

    QNetworkReply *reply = m_reply.data();
    m_reply.clear();
    if (!reply) {
        finishError(QStringLiteral("下载校验文件失败：连接意外中断。"));
        return;
    }
    reply->disconnect(this);

    const QNetworkReply::NetworkError netError = reply->error();
    const QString netErrorString = reply->errorString();
    const int statusCode = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    m_checksumData.append(reply->readAll());
    reply->deleteLater();

    if (netError != QNetworkReply::NoError) {
        finishError(QStringLiteral("下载 SHA-256 校验文件失败：%1").arg(netErrorString));
        return;
    }
    if (statusCode != 200) {
        finishError(QStringLiteral("下载 SHA-256 校验文件失败：HTTP %1。").arg(statusCode));
        return;
    }

    QString parseError;
    const QString expected = parseChecksumForAsset(m_checksumData, m_info.selectedAsset.name,
                                                   m_info.checksumAsset.name, &parseError);
    if (expected.isEmpty()) {
        finishError(parseError.isEmpty() ? QStringLiteral("无法从校验文件解析 SHA-256 摘要。") : parseError);
        return;
    }

    beginPayloadDownload(expected);
}

void UpdateDownloader::beginPayloadDownload(const QString &expectedSha256)
{
    m_expectedSha256 = expectedSha256.toLower();
    m_stage = StagePayload;

    if (QFileInfo::exists(m_partPath) && !QFile::remove(m_partPath)) {
        finishError(QStringLiteral("无法清理下载临时文件：%1").arg(m_partPath));
        return;
    }
    m_outputFile = new QFile(m_partPath, this);
    if (!m_outputFile->open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        const QString openError = m_outputFile->errorString();
        m_outputFile->deleteLater();
        m_outputFile = nullptr;
        finishError(QStringLiteral("无法创建下载临时文件：%1").arg(openError));
        return;
    }

    m_timeoutTimer->start(15 * 60 * 1000);

    const QUrl url(m_info.selectedAsset.downloadUrl.trimmed());
    QNetworkRequest request = makeRequest(url, 60000);
    request.setRawHeader("Accept", "application/octet-stream");
    m_reply = m_manager->get(request);

    QNetworkReply *reply = m_reply.data();
    connect(reply, &QNetworkReply::readyRead, this, [this, reply]() {
        if (!m_running || m_reply.data() != reply || !m_outputFile)
            return;
        const QByteArray chunk = reply->readAll();
        if (!chunk.isEmpty() && m_outputFile->write(chunk) != chunk.size()) {
            finishError(QStringLiteral("写入下载临时文件失败：%1").arg(m_outputFile->errorString()));
        }
    });
    connect(reply, &QNetworkReply::downloadProgress, this, [this](qint64 received, qint64 total) {
        if (m_running)
            emit progress(received, total);
    });
    connect(reply, &QNetworkReply::finished, this, &UpdateDownloader::onPayloadFinished);
}

void UpdateDownloader::onPayloadFinished()
{
    if (!m_running)
        return;
    m_timeoutTimer->stop();

    QNetworkReply *reply = m_reply.data();
    m_reply.clear();
    if (!reply) {
        finishError(QStringLiteral("下载失败：连接意外中断。"));
        return;
    }
    reply->disconnect(this);

    const QNetworkReply::NetworkError netError = reply->error();
    const QString netErrorString = reply->errorString();
    const int statusCode = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();

    bool writeOk = true;
    QString writeError;
    if (m_outputFile) {
        const QByteArray tail = reply->readAll();
        if (!tail.isEmpty() && m_outputFile->write(tail) != tail.size()) {
            writeOk = false;
            writeError = m_outputFile->errorString();
        }
        m_outputFile->flush();
        if (m_outputFile->error() != QFileDevice::NoError && writeOk) {
            writeOk = false;
            writeError = m_outputFile->errorString();
        }
        m_outputFile->close();
    }
    reply->deleteLater();

    if (netError != QNetworkReply::NoError) {
        finishError(QStringLiteral("下载失败：%1").arg(netErrorString));
        return;
    }
    if (statusCode != 200) {
        finishError(QStringLiteral("下载失败：服务器返回 HTTP %1。").arg(statusCode));
        return;
    }
    if (!writeOk) {
        finishError(QStringLiteral("写入下载临时文件失败：%1").arg(writeError));
        return;
    }

    const qint64 expectedSize = m_info.selectedAsset.size;
    const qint64 actualSize = QFileInfo(m_partPath).size();
    if (expectedSize > 0 && actualSize != expectedSize) {
        finishError(QStringLiteral("更新文件大小校验失败：预期 %1 字节（%2），实际 %3 字节。")
                        .arg(expectedSize)
                        .arg(formatBytes(expectedSize))
                        .arg(actualSize));
        return;
    }

    QString hashError;
    const QString actualSha = UpdateVerify::fileSha256(m_partPath, &hashError);
    if (actualSha.isEmpty()) {
        finishError(QStringLiteral("计算下载文件 SHA-256 失败：%1").arg(hashError));
        return;
    }
    if (actualSha.compare(m_expectedSha256, Qt::CaseInsensitive) != 0) {
        finishError(QStringLiteral("SHA-256 校验失败：下载文件与 Release 提供的摘要不一致，已丢弃该文件。"));
        return;
    }

    if (!UpdateVerify::verifyPeFileForCurrentArch(m_partPath, &hashError)) {
        finishError(QStringLiteral("更新文件格式校验失败：%1").arg(hashError));
        return;
    }

    if (QFileInfo::exists(m_destinationPath) && !QFile::remove(m_destinationPath)) {
        finishError(QStringLiteral("无法覆盖旧的更新文件：%1").arg(m_destinationPath));
        return;
    }
    if (!QFile::rename(m_partPath, m_destinationPath)) {
        finishError(QStringLiteral("无法将下载文件保存到：%1").arg(m_destinationPath));
        return;
    }

    finishSuccess(actualSha.toLower());
}

class UpdateProgressDialog : public QDialog
{
public:
    explicit UpdateProgressDialog(QWidget *parent = nullptr)
        : QDialog(parent)
    {
        setModal(true);
        setMinimumWidth(420);
        setWindowFlag(Qt::WindowContextHelpButtonHint, false);

        m_layout = new QVBoxLayout(this);
        m_messageLabel = new QLabel(this);
        m_messageLabel->setWordWrap(true);
        m_progressBar = new QProgressBar(this);
        m_progressBar->setTextVisible(false);
        m_layout->addWidget(m_messageLabel);
        m_layout->addWidget(m_progressBar);

        auto *buttonLayout = new QHBoxLayout;
        buttonLayout->addStretch(1);
        m_cancelButton = new QPushButton(QStringLiteral("取消"), this);
        buttonLayout->addWidget(m_cancelButton);
        m_layout->addLayout(buttonLayout);

        connect(m_cancelButton, &QPushButton::clicked, this, [this]() { triggerCancel(); });
    }

    void configure(const QString &title, const QString &message, bool indeterminate,
                   std::function<void()> cancelCallback)
    {
        setWindowTitle(title);
        m_messageLabel->setText(message);
        m_progressBar->setRange(0, indeterminate ? 0 : 100);
        m_progressBar->setValue(0);
        m_indeterminate = indeterminate;
        m_cancelCallback = std::move(cancelCallback);
        m_cancelButton->setEnabled(true);
        m_cancelButton->setVisible(true);
        m_cancelTriggered = false;
        m_programmaticClose = false;
    }

    void setProgress(qint64 received, qint64 total)
    {
        if (m_indeterminate)
            return;
        if (total <= 0)
            return;
        const int percent = int(qBound<qint64>(qint64(0), received * 100 / total, qint64(100)));
        m_progressBar->setValue(percent);
    }

    void setMessage(const QString &message)
    {
        m_messageLabel->setText(message);
    }

    void closeWithoutCancel()
    {
        m_programmaticClose = true;
        close();
    }

protected:
    void closeEvent(QCloseEvent *event) override
    {
        if (!m_programmaticClose) {
            event->ignore();
            triggerCancel();
            return;
        }
        QDialog::closeEvent(event);
    }

private:
    void triggerCancel()
    {
        if (m_cancelTriggered)
            return;
        m_cancelTriggered = true;
        m_cancelButton->setEnabled(false);
        m_messageLabel->setText(QStringLiteral("正在取消…"));
        if (m_cancelCallback)
            m_cancelCallback();
    }

    QVBoxLayout *m_layout = nullptr;
    QLabel *m_messageLabel = nullptr;
    QProgressBar *m_progressBar = nullptr;
    QPushButton *m_cancelButton = nullptr;
    std::function<void()> m_cancelCallback;
    bool m_indeterminate = true;
    bool m_cancelTriggered = false;
    bool m_programmaticClose = false;
};

UpdateController::UpdateController(QObject *parent)
    : QObject(parent)
    , m_checker(new UpdateChecker(this))
    , m_downloader(new UpdateDownloader(this))
{
    connect(m_checker, &UpdateChecker::finished, this, &UpdateController::onCheckFinished);
    connect(m_downloader, &UpdateDownloader::progress, this, &UpdateController::onDownloadProgress);
    connect(m_downloader, &UpdateDownloader::finished, this, &UpdateController::onDownloadFinished);
}

UpdateController::~UpdateController()
{
    if (m_progressDialog) {
        m_progressDialog->closeWithoutCancel();
        delete m_progressDialog;
        m_progressDialog = nullptr;
    }
}

void UpdateController::setTrayIcon(QSystemTrayIcon *tray)
{
    m_tray = tray;
}

void UpdateController::setInstallHandler(std::function<bool(const QString &, const QString &, QString *)> handler)
{
    m_installHandler = std::move(handler);
}

void UpdateController::startAutoCheckIfDue()
{
    if (m_state != State::Idle)
        return;
    if (!UpdateConfig::isAutoCheckDue())
        return;
    beginCheck(false);
}

void UpdateController::checkManually()
{
    if (m_state == State::Checking) {
        QMessageBox::information(nullptr, QStringLiteral("检查更新"),
                                 QStringLiteral("正在检查更新，请稍候。"));
        return;
    }
    if (m_state == State::Downloading) {
        if (m_progressDialog) {
            m_progressDialog->raise();
            m_progressDialog->activateWindow();
        } else {
            QMessageBox::information(nullptr, QStringLiteral("检查更新"),
                                     QStringLiteral("新版本正在后台下载，请稍候。"));
        }
        return;
    }
    if (m_state == State::Installing)
        return;
    if (m_state == State::Ready) {
        if (!m_payloadPath.isEmpty() && QFileInfo::exists(m_payloadPath)) {
            showReadyDialog();
            return;
        }
        m_state = State::Idle;
        m_payloadPath.clear();
        m_payloadSha256.clear();
    }
    beginCheck(true);
}

void UpdateController::beginCheck(bool manual)
{
    m_state = State::Checking;
    m_manual = manual;
    m_info = UpdateInfo();

    if (manual) {
        showProgressDialog(QStringLiteral("检查更新"),
                           QStringLiteral("正在检查 GitHub 最新 Release…"),
                           true,
                           [this]() {
                               if (m_checker)
                                   m_checker->abort();
                           });
    }
    m_checker->start();
}

void UpdateController::startDownload(bool manual)
{
    m_state = State::Downloading;
    m_manual = manual;
    m_payloadPath.clear();
    m_payloadSha256.clear();

    if (manual) {
        showProgressDialog(QStringLiteral("下载更新"),
                           QStringLiteral("正在下载 BG Assistant %1…").arg(m_info.version),
                           false,
                           [this]() {
                               if (m_downloader)
                                   m_downloader->abort();
                           });
    } else if (m_tray) {
        m_tray->showMessage(QStringLiteral("BG Assistant 更新"),
                            QStringLiteral("发现新版本 %1，正在后台下载…").arg(m_info.version),
                            QSystemTrayIcon::Information, 5000);
    }

    m_downloader->start(m_info, UpdateConfig::payloadFilePath());
}

void UpdateController::showProgressDialog(const QString &title, const QString &message,
                                          bool indeterminate, std::function<void()> cancelCallback)
{
    closeProgressDialog();
    m_progressDialog = new UpdateProgressDialog;
    m_progressDialog->configure(title, message, indeterminate, std::move(cancelCallback));
    m_progressDialog->show();
    m_progressDialog->raise();
    m_progressDialog->activateWindow();
}

void UpdateController::closeProgressDialog()
{
    if (!m_progressDialog)
        return;
    UpdateProgressDialog *dialog = m_progressDialog;
    m_progressDialog = nullptr;
    dialog->closeWithoutCancel();
    dialog->deleteLater();
}

void UpdateController::onCheckFinished(bool ok, bool canceled, const UpdateInfo &info,
                                       const QString &error)
{
    if (m_state != State::Checking)
        return;
    const bool wasManual = m_manual;
    closeProgressDialog();

    if (canceled) {
        m_state = State::Idle;
        return;
    }
    if (!ok) {
        m_state = State::Idle;
        if (wasManual) {
            QMessageBox::warning(nullptr, QStringLiteral("检查更新"),
                                 QStringLiteral("检查更新失败：\n%1").arg(error));
        } else {
            qWarning() << "BG Assistant 自动检查更新失败:" << error;
            if (m_tray) {
                m_tray->showMessage(QStringLiteral("BG Assistant 更新"),
                                    QStringLiteral("自动检查更新失败：%1").arg(error),
                                    QSystemTrayIcon::Warning, 8000);
            }
        }
        return;
    }

    if (!info.valid) {
        m_state = State::Idle;
        if (wasManual) {
            QMessageBox::warning(nullptr, QStringLiteral("检查更新"),
                                 QStringLiteral("检查更新失败：未获得有效的 Release 信息。"));
        } else {
            qWarning() << "BG Assistant 自动检查更新失败: 返回的 Release 信息无效";
        }
        return;
    }

    // 只有 HTTP 成功且解析出有效 Release 信息后才记录成功检查时间；
    // 失败/超时/限流/JSON 损坏不占用 24 小时自动检查间隔。
    if (!UpdateConfig::setLastCheckUtc(QDateTime::currentSecsSinceEpoch()))
        qWarning() << "BG Assistant 更新: 写入上次成功检查时间失败";

    if (!info.newer) {
        m_state = State::Idle;
        if (wasManual) {
            QMessageBox::information(nullptr, QStringLiteral("检查更新"),
                                     QStringLiteral("当前已是最新版本（%1）。")
                                         .arg(AppVersion::current()));
        }
        return;
    }

    if (!info.preparationError.isEmpty()) {
        m_state = State::Idle;
        if (wasManual) {
            QMessageBox::warning(nullptr, QStringLiteral("检查更新"),
                                 QStringLiteral("已获取最新版本信息，但无法准备更新：\n%1")
                                     .arg(info.preparationError));
        } else {
            qWarning() << "BG Assistant 自动更新准备失败:" << info.preparationError;
            if (m_tray) {
                m_tray->showMessage(QStringLiteral("BG Assistant 更新"),
                                    QStringLiteral("发现新版本但无法准备更新：%1")
                                        .arg(info.preparationError),
                                    QSystemTrayIcon::Warning, 10000);
            }
        }
        return;
    }

    m_info = info;
    startDownload(wasManual);
}

void UpdateController::onDownloadProgress(qint64 received, qint64 total)
{
    if (m_state != State::Downloading || !m_progressDialog)
        return;
    if (total <= 0)
        total = m_info.selectedAsset.size;
    m_progressDialog->setProgress(received, total);
    if (total > 0) {
        m_progressDialog->setMessage(
            QStringLiteral("正在下载 BG Assistant %1…\n%2 / %3")
                .arg(m_info.version)
                .arg(QString::number(received / 1024.0 / 1024.0, 'f', 1) + QStringLiteral(" MB"))
                .arg(QString::number(total / 1024.0 / 1024.0, 'f', 1) + QStringLiteral(" MB")));
    }
}

void UpdateController::onDownloadFinished(bool ok, bool canceled, const QString &filePath,
                                          const QString &sha256, const QString &error)
{
    if (m_state != State::Downloading)
        return;
    const bool wasManual = m_manual;
    closeProgressDialog();

    if (canceled) {
        m_state = State::Idle;
        return;
    }
    if (!ok) {
        m_state = State::Idle;
        if (wasManual) {
            QMessageBox box(QMessageBox::Warning, QStringLiteral("下载更新"),
                            QStringLiteral("下载更新失败：\n%1\n\n是否重新下载？").arg(error),
                            QMessageBox::NoButton);
            QPushButton *retryButton = box.addButton(QStringLiteral("重新下载"), QMessageBox::AcceptRole);
            box.addButton(QStringLiteral("取消"), QMessageBox::RejectRole);
            box.exec();
            if (box.clickedButton() == retryButton)
                startDownload(true);
        } else {
            qWarning() << "BG Assistant 后台下载更新失败:" << error;
            if (m_tray) {
                m_tray->showMessage(QStringLiteral("更新下载失败"),
                                    QStringLiteral("新版本 %1 下载失败：%2").arg(m_info.version, error),
                                    QSystemTrayIcon::Warning, 10000);
            }
        }
        return;
    }

    m_payloadPath = filePath;
    m_payloadSha256 = sha256;
    m_state = State::Ready;

    if (m_tray) {
        m_tray->showMessage(QStringLiteral("BG Assistant 更新"),
                            QStringLiteral("新版本 %1 已下载并校验完成，点击查看并安装。")
                                .arg(m_info.version),
                            QSystemTrayIcon::Information, 8000);
    }
    showReadyDialog();
}

void UpdateController::showReadyDialog()
{
    if (m_state != State::Ready || m_payloadPath.isEmpty()
        || !QFileInfo::exists(m_payloadPath)) {
        return;
    }
    if (m_promptOpen)
        return;

    m_promptOpen = true;

    QDialog dialog;
    dialog.setWindowTitle(QStringLiteral("BG Assistant 更新"));
    dialog.setMinimumWidth(520);
    dialog.setWindowFlag(Qt::WindowContextHelpButtonHint, false);

    auto *layout = new QVBoxLayout(&dialog);
    auto *titleLabel = new QLabel(
        QStringLiteral("BG Assistant %1 已下载并校验完成").arg(m_info.version), &dialog);
    QFont titleFont = titleLabel->font();
    titleFont.setBold(true);
    titleFont.setPointSize(titleFont.pointSize() + 1);
    titleLabel->setFont(titleFont);
    layout->addWidget(titleLabel);

    if (!m_info.name.isEmpty()) {
        auto *nameLabel = new QLabel(QStringLiteral("Release：%1").arg(m_info.name), &dialog);
        layout->addWidget(nameLabel);
    }

    auto *notesLabel = new QLabel(QStringLiteral("更新日志："), &dialog);
    layout->addWidget(notesLabel);

    auto *notesView = new QTextBrowser(&dialog);
    notesView->setOpenLinks(false);
    notesView->setOpenExternalLinks(false);
    notesView->setMinimumHeight(220);
    const QString notes = m_info.body.trimmed();
    if (notes.isEmpty())
        notesView->setPlainText(QStringLiteral("（此版本未提供更新说明）"));
    else
        notesView->setMarkdown(notes);
    layout->addWidget(notesView);

    auto *hintLabel = new QLabel(
        QStringLiteral("点击「立即更新」后，当前程序将退出，并等待遮屏、路由管理、端口转发、多开管理等"
                       "功能窗口正常关闭后完成安装。安装期间不会强制结束这些窗口。"),
        &dialog);
    hintLabel->setWordWrap(true);
    layout->addWidget(hintLabel);

    auto *buttonLayout = new QHBoxLayout;
    buttonLayout->addStretch(1);
    auto *laterButton = new QPushButton(QStringLiteral("稍后"), &dialog);
    auto *installButton = new QPushButton(QStringLiteral("立即更新"), &dialog);
    installButton->setDefault(true);
    buttonLayout->addWidget(laterButton);
    buttonLayout->addWidget(installButton);
    layout->addLayout(buttonLayout);

    connect(laterButton, &QPushButton::clicked, &dialog, [&dialog]() { dialog.done(0); });
    connect(installButton, &QPushButton::clicked, &dialog, [&dialog]() { dialog.done(1); });

    const int result = dialog.exec();
    m_promptOpen = false;

    if (result != 1 || m_state != State::Ready)
        return;

    QString error;
    bool started = false;
    if (m_installHandler)
        started = m_installHandler(m_payloadPath, m_payloadSha256, &error);
    else
        error = QStringLiteral("更新安装处理程序尚未初始化。");

    if (started) {
        m_state = State::Installing;
        return;
    }

    QMessageBox::warning(nullptr, QStringLiteral("更新"),
                         QStringLiteral("无法开始更新：%1")
                             .arg(error.isEmpty() ? QStringLiteral("未知错误") : error));
}
