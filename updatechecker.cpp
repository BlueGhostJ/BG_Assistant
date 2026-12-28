#include "updatechecker.h"
#include "appversion.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QJsonValue>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QStringList>
#include <QTimer>
#include <QUrl>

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
            hash.addData(buffer.constData(), int(read));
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
    if (info.assets.isEmpty()) {
        finishWithError(QStringLiteral("Release 中没有可下载的附件。"));
        return;
    }

    info.newer = AppVersion::isNewer(info.version, AppVersion::current());
    if (!info.newer) {
        m_running = false;
        emit finished(true, false, info, QString());
        return;
    }

    QString assetError;
    if (!selectReleaseAsset(&info, &assetError)) {
        finishWithError(assetError);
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
