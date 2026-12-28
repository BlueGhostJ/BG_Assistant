#include "mainwindow.h"

#include <QApplication>
#include <QCursor>
#include <QSystemTrayIcon>
#include <QMenu>
#include <QAction>
#include <QProcess>
#include <QTimer>
#include <QDateTime>
#include <QMessageBox>
#include <QNetworkProxyFactory>
#include <QDebug>
#include "updatecore.h"
#include "chromemenu.h"
#include "chromemultiopenform.h"
#include "configform.h"
#include "elevation.h"
#include "lockscreen.h"
#include "portproxyform.h"
#include "routemanager.h"
#include "sandboxmenu.h"
#include "selfupdate.h"
#include "updater.h"

// 打开「系统路由管理」：当前进程已是管理员就直接开窗；否则用 runas 拉起一个新进程，
// 由新进程的 RouteManager 分支显示窗口（对齐原版「管理员运行」+「参数处理」的做法）。
static void openRouteManager()
{
    if (isProcessElevated()) {
        RouteManagerForm form;
        form.exec();
        return;
    }

    QString error;
    if (!UpdateGate::launchSelfFeature(QStringList() << QStringLiteral("RouteManager"),
                                       true, &error)
        && !error.isEmpty()) {
        QMessageBox::warning(nullptr, QStringLiteral("系统路由管理"),
                             QStringLiteral("以管理员身份启动失败：%1").arg(error));
    }
}

// 打开「端口转发」：与路由管理同一套提权方式——新进程 + runas + PortProxyManager 参数。
static void openPortProxyManager()
{
    if (isProcessElevated()) {
        PortProxyForm form;
        form.exec();
        return;
    }

    QString error;
    if (!UpdateGate::launchSelfFeature(QStringList() << QStringLiteral("PortProxyManager"),
                                       true, &error)
        && !error.isEmpty()) {
        QMessageBox::warning(nullptr, QStringLiteral("端口转发"),
                             QStringLiteral("以管理员身份启动失败：%1").arg(error));
    }
}

int main(int argc, char *argv[])
{
    QApplication app(argc, argv);

    // 让 Qt Network（检查更新、下载 Release 资产、下载校验文件）使用 Windows 系统代理设置。
    // 仅依赖 Qt 默认行为不能保证读取系统代理（例如系统代理软件设置的 HTTP 代理）。
    QNetworkProxyFactory::setUseSystemConfiguration(true);

    const QStringList appArguments = app.arguments();

    // 单 EXE 双模式：更新模式必须在所有普通功能分支之前识别，
    // 不初始化托盘、不进入 superLock/RouteManager/PortProxyManager/ChromeMultiOpen 分支。
    if (appArguments.contains(QStringLiteral("--self-update")))
        return SelfUpdate::run(appArguments);

    const QString startupEventName = SelfUpdate::startupEventNameFromArgs(appArguments);

    // 神隐锁屏子进程：以命令行参数 superLock 独立启动，解锁后退出进程。
    // 锁屏相关的键盘钩子/焦点/鼠标锁定等状态随进程退出自动清理，避免常驻对象残留问题。
    // 对齐原版：父进程的太极托盘图标保持不变，子进程在托盘区另挂一个「锁」图标。
    if (app.arguments().contains(QStringLiteral("superLock"))) {
        QApplication::setQuitOnLastWindowClosed(false);

        // 未设置密码时提示先设置密码（防御：正常路径下父进程已校验）。
        if (lockScreenPassword().isEmpty()) {
            QMessageBox::information(nullptr, QStringLiteral("神隐锁屏设置"),
                                     QStringLiteral("尚未设置解锁密码！"));
            return 0;
        }

        LockScreen lockScreen;
        lockScreen.setPassword(lockScreenPassword());

        // 锁屏子进程自己的托盘图标（锁图标）+ 只读提示菜单。
        QMenu lockTrayMenu;
        QAction *lockedHint = new QAction(QStringLiteral("屏幕已锁定"), &lockTrayMenu);
        lockedHint->setEnabled(false);
        lockTrayMenu.addAction(lockedHint);

        QSystemTrayIcon lockTrayIcon;
        lockTrayIcon.setIcon(QIcon(QStringLiteral(":/icon/icons/lock.png")));
        lockTrayIcon.setToolTip(QStringLiteral("屏幕已锁定"));
        lockTrayIcon.setContextMenu(&lockTrayMenu);
        lockTrayIcon.show();

        QObject::connect(&lockScreen, &LockScreen::unlocked, &app, &QApplication::quit);
        lockScreen.showLockScreen();
        return app.exec();
    }

    // 系统路由管理子进程：主进程没有管理员权限时，用 runas 重新拉起本程序，
    // 新进程只显示路由管理窗口、不建托盘，关闭窗口即退出（对齐原版「管理员运行 + 参数处理」）。
    if (app.arguments().contains(QStringLiteral("RouteManager"))) {
        if (!isProcessElevated()) {
            QMessageBox::warning(nullptr, QStringLiteral("系统路由管理"),
                                 QStringLiteral("未获得管理员权限，无法管理系统路由表。"));
            return 0;
        }

        QApplication::setQuitOnLastWindowClosed(true);
        RouteManagerForm routeManager;
        routeManager.exec();
        return 0;
    }

    // 端口转发子进程：与路由管理同一套流程，只显示端口转发窗口、不建托盘。
    if (app.arguments().contains(QStringLiteral("PortProxyManager"))) {
        if (!isProcessElevated()) {
            QMessageBox::warning(nullptr, QStringLiteral("端口转发"),
                                 QStringLiteral("未获得管理员权限，无法管理端口转发规则。"));
            return 0;
        }

        QApplication::setQuitOnLastWindowClosed(true);
        PortProxyForm portProxy;
        portProxy.exec();
        return 0;
    }

    // Chrome 多开管理子进程：不需要管理员权限，只显示管理窗口、不建托盘。
    // 多开本身是普通用户权限就能做的事，所以这里不走 runas。
    if (app.arguments().contains(QStringLiteral("ChromeMultiOpen"))) {
        QApplication::setQuitOnLastWindowClosed(true);
        ChromeMultiOpenForm chromeMultiOpen;
        chromeMultiOpen.exec();
        return 0;
    }

    QApplication::setQuitOnLastWindowClosed(false);
    SelfUpdate::recoverStaleUpdate(QCoreApplication::applicationFilePath());
    ensureLockScreenConfig();   // 首次启动时创建「无密码」的 ini 文件

    // 栈对象：生命周期覆盖整个 exec()，退出时自动释放，不会泄漏
    QMenu trayMenu;

    UpdateController updateController;

    QAction *showConfigAction = new QAction("设置", &trayMenu);
    QObject::connect(showConfigAction, &QAction::triggered, [&updateController]() {
        ConfigForm configForm(&updateController);
        configForm.exec();
    });

    // 「系统」子菜单：系统级工具都收在这里
    QMenu *systemMenu = new QMenu("系统", &trayMenu);

    // Chrome 多开排第一位：它是日常最常用的启动入口。
    // 菜单内容跟着 BGAssistant.ini 走，每次弹出托盘菜单前重新读一遍；
    // 本机没有 chrome.exe 时菜单自己隐藏（连这一项都不出现）。
    ChromeMenu *chromeMenu = new ChromeMenu(&trayMenu);
    chromeMenu->refresh();
    QObject::connect(&trayMenu, &QMenu::aboutToShow, chromeMenu, &ChromeMenu::refresh);
    systemMenu->addMenu(chromeMenu);

    QAction *routeManagerAction = new QAction("路由管理", systemMenu);
    QObject::connect(routeManagerAction, &QAction::triggered, []() {
        openRouteManager();
    });
    systemMenu->addAction(routeManagerAction);

    QAction *portProxyAction = new QAction("端口转发", systemMenu);
    QObject::connect(portProxyAction, &QAction::triggered, []() {
        openPortProxyManager();
    });
    systemMenu->addAction(portProxyAction);

    // 「沙箱」一级菜单：紧跟在「系统」下方，内容来自 C:\Windows\Sandboxie.ini 的 RunCommand。
    // 构造后立刻解析一次，文件不存在或没有可启动项时菜单自己隐藏，这里不用再判断。
    SandboxMenu *sandboxMenu = new SandboxMenu(&trayMenu);
    sandboxMenu->refresh();

    // 每次弹出托盘菜单前重新解析 ini：新增/删除沙箱、改 RunCommand 都会立刻反映到菜单里。
    // 菜单里没有单独的「刷新」项，就靠这里保证内容不过期；若只在启动时解析一次，
    // 菜单一旦因「没有可启动项」而隐藏，就再也没有入口让它重新出现，只能重启程序。
    QObject::connect(&trayMenu, &QMenu::aboutToShow, sandboxMenu, &SandboxMenu::refresh);

    QAction *lockAction = new QAction("锁定", &trayMenu);
    QObject::connect(lockAction, &QAction::triggered, []() {
        // 用 System32 的绝对路径启动，避免应用目录下的同名 exe 被 CreateProcess 优先命中
        const QString rundll32 = system32Path(QStringLiteral("rundll32.exe"));
        if (rundll32.isEmpty())
            return;
        QProcess::startDetached(rundll32, QStringList() << QStringLiteral("user32.dll,LockWorkStation"));
    });

    QAction *lockScreenAction = new QAction("遮屏", &trayMenu);
    QObject::connect(lockScreenAction, &QAction::triggered, [&updateController]() {
        // 未设置密码时提示先设置密码，并直接打开设置界面便于用户设置。
        if (lockScreenPassword().isEmpty()) {
            QMessageBox::information(nullptr, QStringLiteral("神隐锁屏设置"),
                                     QStringLiteral("尚未设置解锁密码！请先设置密码。"));
            ConfigForm configForm(&updateController);
            configForm.exec();
            return;
        }
        // 启动锁屏子进程：父进程太极图标不变，锁屏子进程自带锁图标托盘。
        QString error;
        if (!UpdateGate::launchSelfFeature(QStringList() << QStringLiteral("superLock"),
                                           false, &error)
            && !error.isEmpty()) {
            QMessageBox::warning(nullptr, QStringLiteral("遮屏"), error);
        }
    });

    QAction *quitAction = new QAction("退出", &trayMenu);
    QObject::connect(quitAction, &QAction::triggered, &app, &QApplication::quit);

    trayMenu.addAction(showConfigAction);
    trayMenu.addSeparator();
    trayMenu.addMenu(systemMenu);
    trayMenu.addMenu(sandboxMenu);
    trayMenu.addSeparator();
    trayMenu.addAction(lockAction);
    trayMenu.addAction(lockScreenAction);
    trayMenu.addSeparator();
    trayMenu.addAction(quitAction);

    QList<QIcon> frames;
    for (int i = 30; i >= 1; --i) {
        frames << QIcon(QString(":/trayIcon/icons/TaiChi1/%1.png").arg(i));
    }
    QSystemTrayIcon trayIcon;
    trayIcon.setIcon(frames[0]);
    trayIcon.setToolTip("BG Assistant");

    int currentFrame = 0;
    QTimer timer;
    QObject::connect(&timer, &QTimer::timeout, [&]() {
        currentFrame = (currentFrame + 1) % frames.size();
        trayIcon.setIcon(frames[currentFrame]);
    });
    timer.start(40);

    trayIcon.setContextMenu(&trayMenu);

    QObject::connect(&trayIcon, &QSystemTrayIcon::activated, [&](QSystemTrayIcon::ActivationReason reason) {
        if (reason == QSystemTrayIcon::Trigger) {
            trayMenu.popup(QCursor::pos());
        }
    });

    trayIcon.show();

    updateController.setTrayIcon(&trayIcon);
    QObject::connect(&trayIcon, &QSystemTrayIcon::messageClicked,
                     &updateController, &UpdateController::showReadyDialog);
    updateController.setInstallHandler(
        [&app](const QString &payloadPath, const QString &sha256, QString *errorOut) -> bool {
            if (!SelfUpdate::launchInstaller(payloadPath, sha256, errorOut))
                return false;
            // 更新器已接管更新门，当前主进程正常退出，由更新器等待其余功能进程自然退出。
            QTimer::singleShot(0, &app, &QCoreApplication::quit);
            return true;
        });
    // 启动后在后台延迟检查，避免阻塞托盘初始化；默认最多每 24 小时检查一次。
    QTimer::singleShot(2000, &updateController, &UpdateController::startAutoCheckIfDue);

    MainWindow mainWindow;

    // 更新器启动新版时会传入 --startup-event / --startup-deadline-ms：
    // 必须等 Qt 事件循环真正开始调度事件后，再在期限内定时重试确认，直到托盘可用且事件发送成功。
    bool startupSignalSent = false;
    bool startupConfirmStarted = false;
    qint64 startupConfirmDeadlineMs = 0;
    QString startupConfirmError;
    QTimer startupConfirmTimer;
    auto attemptStartupSignal = [&]() {
        if (startupSignalSent || !startupConfirmStarted || startupEventName.isEmpty())
            return;
        if (startupConfirmDeadlineMs > 0
            && QDateTime::currentMSecsSinceEpoch() >= startupConfirmDeadlineMs) {
            startupConfirmTimer.stop();
            qWarning() << "BG Assistant 启动确认超过期限，停止重试:"
                       << startupEventName << startupConfirmError;
            return;
        }
        if (!QSystemTrayIcon::isSystemTrayAvailable() || !trayIcon.isVisible()) {
            startupConfirmError = QStringLiteral("系统托盘暂不可用");
            return;
        }
        if (UpdateGate::signalEventByName(startupEventName)) {
            startupSignalSent = true;
            startupConfirmTimer.stop();
            startupConfirmError.clear();
        } else {
            startupConfirmError = QStringLiteral("启动确认事件不存在或发送失败");
        }
    };
    if (!startupEventName.isEmpty()) {
        const qint64 passedDeadlineMs = SelfUpdate::startupDeadlineMsFromArgs(appArguments);
        startupConfirmTimer.setInterval(500);
        QObject::connect(&startupConfirmTimer, &QTimer::timeout, &app, attemptStartupSignal);
        // 两级 0ms 调度确保事件循环已真正开始处理事件，再开始尝试发送启动确认。
        QTimer::singleShot(0, &app,
                           [&app, startupEventName, passedDeadlineMs, &startupSignalSent,
                            &startupConfirmStarted, &startupConfirmDeadlineMs,
                            &startupConfirmTimer, &attemptStartupSignal]() {
            QTimer::singleShot(0, &app,
                               [startupEventName, passedDeadlineMs, &startupSignalSent,
                                &startupConfirmStarted, &startupConfirmDeadlineMs,
                                &startupConfirmTimer, &attemptStartupSignal]() {
                const qint64 now = QDateTime::currentMSecsSinceEpoch();
                startupConfirmDeadlineMs = passedDeadlineMs > 0 ? passedDeadlineMs : now + 15000;
                startupConfirmStarted = true;
                attemptStartupSignal();
                if (!startupSignalSent)
                    startupConfirmTimer.start();
            });
        });
    }
    return app.exec();
}
