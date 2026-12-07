#include "sandboxmenu.h"

#include <QAction>
#include <QApplication>
#include <QClipboard>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFontDatabase>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QStringList>
#include <QVBoxLayout>

SandboxMenu::SandboxMenu(QWidget *parent)
    : QMenu(QStringLiteral("沙箱"), parent)
{
    // 目前菜单项都不设 tooltip（完整命令行统一在「显示启动命令」里看），
    // 这里先打开开关作为扩展点：以后想给某一项加悬停提示，直接 setToolTip 就能显示，
    // 否则 QMenu 默认会吞掉 tooltip。没有 action 设置 tooltip 时，它不产生任何可见行为。
    setToolTipsVisible(true);
}

void SandboxMenu::refresh()
{
    m_entries = Sandboxie::loadEntries(Sandboxie::iniPath());

    // 菜单项全是动态的，整体重建最省事；重建后菜单可能被点开过，故不保留原状态
    clear();

    // 固定项只有「显示启动命令」，与沙箱项之间用一条分隔线隔开。
    // 不再单独做「刷新」项：每次弹出托盘菜单前（trayMenu::aboutToShow）都会重新解析，
    // 菜单里的内容始终是磁盘上 ini 的当前状态。
    QAction *commandsAction = addAction(QStringLiteral("显示启动命令"));
    connect(commandsAction, &QAction::triggered, this, &SandboxMenu::showCommands);

    if (!m_entries.isEmpty()) {
        addSeparator();
        for (const SandboxEntry &entry : m_entries) {
            QAction *action = addAction(entry.menuTitle);
            connect(action, &QAction::triggered, this, [this, entry]() { launchEntry(entry); });
        }
    }

    // 没有可启动的沙箱时，连一级菜单一起不显示
    menuAction()->setVisible(!m_entries.isEmpty());
}

void SandboxMenu::showCommands() const
{
    QStringList lines;
    lines << QStringLiteral("配置文件：%1").arg(Sandboxie::iniPath())
          << QStringLiteral("启动程序：%1").arg(Sandboxie::sandManPath());

    if (m_entries.isEmpty()) {
        lines << QString() << QStringLiteral("（没有解析到可启动的沙箱）");
    } else {
        for (const SandboxEntry &entry : m_entries) {
            // 还原成 ini 里的原始写法，方便和配置文件逐行对照（rawCommand 保留原引号）
            const QString iniValue = entry.program.isEmpty()
                                         ? entry.rawCommand
                                         : entry.program + QLatin1Char('|') + entry.rawCommand;
            lines << QString()
                  << QStringLiteral("[%1]").arg(entry.menuTitle)
                  << QStringLiteral("  ini : %1").arg(iniValue)
                  << QStringLiteral("  cmd : %1").arg(entry.commandLine);
        }
    }

    QDialog dialog;
    dialog.setWindowTitle(QStringLiteral("沙箱启动命令"));

    QPlainTextEdit *view = new QPlainTextEdit(&dialog);
    view->setReadOnly(true);
    view->setLineWrapMode(QPlainTextEdit::NoWrap);
    view->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    view->setPlainText(lines.join(QLatin1Char('\n')));

    QDialogButtonBox *buttons = new QDialogButtonBox(&dialog);
    QPushButton *copyButton =
        buttons->addButton(QStringLiteral("复制"), QDialogButtonBox::ActionRole);
    buttons->addButton(QDialogButtonBox::Close);
    connect(copyButton, &QPushButton::clicked, view,
            [view]() { QApplication::clipboard()->setText(view->toPlainText()); });
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);

    QVBoxLayout *layout = new QVBoxLayout(&dialog);
    layout->addWidget(view);
    layout->addWidget(buttons);

    dialog.resize(820, 460);
    dialog.exec();
}

void SandboxMenu::launchEntry(const SandboxEntry &entry)
{
    QString error;
    if (!Sandboxie::launch(entry, &error))
        QMessageBox::warning(nullptr, QStringLiteral("沙箱"), error);
}
