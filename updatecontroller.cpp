#include "updatecontroller.h"
#include "appversion.h"
#include "updateconfig.h"

#include <QCloseEvent>
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFileInfo>
#include <QFont>
#include <QHBoxLayout>
#include <QLabel>
#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QSystemTrayIcon>
#include <QTextBrowser>
#include <QTimer>
#include <QVBoxLayout>
#include <QDebug>
#include <QCheckBox>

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
        const int percent = int(qBound<qint64>(0, received * 100 / total, 100));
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
    UpdateConfig::setLastCheckUtc(QDateTime::currentSecsSinceEpoch());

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
    if (!info.newer) {
        m_state = State::Idle;
        if (wasManual) {
            QMessageBox::information(nullptr, QStringLiteral("检查更新"),
                                     QStringLiteral("当前已是最新版本（%1）。")
                                         .arg(AppVersion::current()));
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

void UpdateController::showSettingsDialog()
{
    QDialog dialog;
    dialog.setWindowTitle(QStringLiteral("更新设置"));
    dialog.setMinimumWidth(420);
    dialog.setWindowFlag(Qt::WindowContextHelpButtonHint, false);

    auto *layout = new QVBoxLayout(&dialog);
    auto *autoCheck = new QCheckBox(
        QStringLiteral("自动检查更新（每 24 小时检查一次 GitHub Release）"), &dialog);
    autoCheck->setChecked(UpdateConfig::autoCheckEnabled());
    layout->addWidget(autoCheck);

    const qint64 last = UpdateConfig::lastCheckUtc();
    const QString lastText = last > 0
        ? QStringLiteral("上次检查时间：%1")
              .arg(QDateTime::fromSecsSinceEpoch(last).toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")))
        : QStringLiteral("上次检查时间：尚未检查");
    auto *lastLabel = new QLabel(lastText, &dialog);
    lastLabel->setEnabled(false);
    layout->addWidget(lastLabel);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout->addWidget(buttons);

    if (dialog.exec() == QDialog::Accepted)
        UpdateConfig::setAutoCheckEnabled(autoCheck->isChecked());
}
