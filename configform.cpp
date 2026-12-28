#include "configform.h"
#include "ui_configform.h"

#include <QSettings>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QIcon>
#include <QSignalBlocker>
#include <QMessageBox>
#include <QTimer>

#include "lockscreen.h"  // lockScreenKeepScreenOn / setLockScreenKeepScreenOn / 密码读写（ini 配置）
#include "updatecore.h"  // 自动更新配置与当前版本号
#include "updater.h"     // UpdateController::checkManually()

#ifdef Q_OS_WIN
namespace {

const char kRunKey[] =
    "HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion\\Run";

// 把注册表里的值和 applicationFilePath() 都规范化成同一种写法再比较：
// 去掉包裹引号、统一斜杠、去掉多余分隔符。比较时再忽略大小写。
// 否则引号/大小写/8.3 短路径任一差异都会误判成"未启用"。
QString normalizeAppPath(QString path)
{
    path = path.trimmed();
    if (path.size() >= 2 && path.startsWith(QLatin1Char('"')) && path.endsWith(QLatin1Char('"')))
        path = path.mid(1, path.size() - 2);
    return QDir::cleanPath(path);
}

QString autoStartCommand()
{
    QString appPath = QCoreApplication::applicationFilePath();
    appPath.replace(QLatin1Char('/'), QLatin1Char('\\'));
    appPath.prepend(QLatin1Char('"'));
    appPath.append(QLatin1Char('"'));
    return appPath;
}

void setAutoStart(bool enable)
{
    QSettings settings(QString::fromLatin1(kRunKey), QSettings::NativeFormat);
    const QString appName = QCoreApplication::applicationName();

    if (enable)
        settings.setValue(appName, autoStartCommand());
    else
        settings.remove(appName);
}

bool isAutoStartEnabled()
{
    QSettings settings(QString::fromLatin1(kRunKey), QSettings::NativeFormat);
    const QString stored = settings.value(QCoreApplication::applicationName()).toString();
    if (stored.isEmpty())
        return false;

    return QString::compare(normalizeAppPath(stored),
                            normalizeAppPath(QCoreApplication::applicationFilePath()),
                            Qt::CaseInsensitive) == 0;
}

} // namespace
#endif // Q_OS_WIN

ConfigForm::ConfigForm(UpdateController *updateController, QWidget *parent)
    : QDialog(parent)
    , ui(new Ui::ConfigForm)
    , m_updateController(updateController)
{
    ui->setupUi(this);
    this->setWindowIcon(QIcon(QString(":/icon/icons/config.png"))); // 标题栏icon
    this->setAttribute(Qt::WA_QuitOnClose, false); // 关闭窗口不退出

    loadSettings();

    // 显式连接 toggled：stateChanged(int) 在 Qt 6.7+ 已 deprecated，
    // 而 checkStateChanged 在 6.7 之前不存在，toggled 各版本都可用。
    connect(ui->autoStartCheckBox, &QCheckBox::toggled,
            this, &ConfigForm::applyAutoStart);
    connect(ui->keepScreenOnCheckBox, &QCheckBox::toggled,
            this, &ConfigForm::applyKeepScreenOn);
    connect(ui->autoCheckUpdateCheckBox, &QCheckBox::toggled,
            this, &ConfigForm::applyAutoCheckUpdate);
    connect(ui->checkUpdateButton, &QPushButton::clicked, this, [this]() {
        UpdateController *controller = m_updateController;
        // 先关闭设置窗口，再显示检查/下载进度或结果。
        accept();
        if (controller) {
            QTimer::singleShot(0, controller, [controller]() {
                controller->checkManually();
            });
        }
    });
    ui->checkUpdateButton->setEnabled(m_updateController != nullptr);
    connect(ui->savePasswordButton, &QPushButton::clicked,
            this, &ConfigForm::applyPassword);
}

ConfigForm::~ConfigForm()
{
    delete ui;
}

void ConfigForm::loadSettings()
{
#ifdef Q_OS_WIN
    // 挡住信号：初始化时 setChecked() 不应反过来写注册表
    const QSignalBlocker blocker(ui->autoStartCheckBox);
    ui->autoStartCheckBox->setChecked(isAutoStartEnabled());
#else
    ui->autoStartCheckBox->setChecked(false);
    ui->autoStartCheckBox->setEnabled(false);
#endif

    // 锁屏期间保持屏幕常亮：纯 ini 配置，与平台无关
    const QSignalBlocker blocker2(ui->keepScreenOnCheckBox);
    ui->keepScreenOnCheckBox->setChecked(lockScreenKeepScreenOn());

    // 更新设置页：当前版本、自动检查开关、上次检查时间
    ui->currentVersionLabel->setText(QStringLiteral("当前版本：%1").arg(AppVersion::current()));
    const qint64 lastCheck = UpdateConfig::lastCheckUtc();
    if (lastCheck > 0) {
        ui->lastCheckLabel->setText(
            QStringLiteral("上次检查时间：%1")
                .arg(QDateTime::fromSecsSinceEpoch(lastCheck)
                         .toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"))));
    } else {
        ui->lastCheckLabel->setText(QStringLiteral("上次检查时间：尚未检查"));
    }
    const QSignalBlocker blocker3(ui->autoCheckUpdateCheckBox);
    ui->autoCheckUpdateCheckBox->setChecked(UpdateConfig::autoCheckEnabled());

    updatePasswordVisibility();
}

void ConfigForm::updatePasswordVisibility()
{
    // 尚未设置密码（首次设置）时隐藏「原密码」输入项；已设置则显示。
    const bool hasPassword = !lockScreenPassword().isEmpty();
    ui->oldPasswordEdit->setVisible(hasPassword);
    ui->oldPasswordLabel->setVisible(hasPassword);
}

void ConfigForm::applyAutoStart(bool enabled)
{
#ifdef Q_OS_WIN
    setAutoStart(enabled);
#else
    Q_UNUSED(enabled)
#endif
}

void ConfigForm::applyKeepScreenOn(bool enabled)
{
    setLockScreenKeepScreenOn(enabled);
}

void ConfigForm::applyAutoCheckUpdate(bool enabled)
{
    UpdateConfig::setAutoCheckEnabled(enabled);
}

void ConfigForm::applyPassword()
{
    const QString newPwd = ui->newPasswordEdit->text();
    const QString confirmPwd = ui->confirmPasswordEdit->text();

    // 校验顺序对齐原易语言版：先查密码为空，再比对两次新密码，最后校验原密码。
    if (newPwd.isEmpty()) {
        QMessageBox::warning(this, QStringLiteral("神隐锁屏设置"),
                             QStringLiteral("锁屏密码不能为空！"));
        return;
    }
    if (newPwd != confirmPwd) {
        QMessageBox::warning(this, QStringLiteral("神隐锁屏设置"),
                             QStringLiteral("锁屏密码与确认密码不一致！"));
        return;
    }
    // 已设置密码时才校验原密码；首次设置（尚无密码）时跳过原密码校验。
    if (!lockScreenPassword().isEmpty() &&
        ui->oldPasswordEdit->text() != lockScreenPassword()) {
        QMessageBox::warning(this, QStringLiteral("神隐锁屏设置"),
                             QStringLiteral("原锁屏密码错误！"));
        return;
    }

    setLockScreenPassword(newPwd);
    ui->oldPasswordEdit->clear();
    ui->newPasswordEdit->clear();
    ui->confirmPasswordEdit->clear();
    updatePasswordVisibility();   // 保存后已有密码，显示原密码输入项
    QMessageBox::information(this, QStringLiteral("神隐锁屏设置"),
                             QStringLiteral("锁屏密码已保存！"));
}
