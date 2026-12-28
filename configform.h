#ifndef CONFIGFORM_H
#define CONFIGFORM_H

#include <QDialog>

namespace Ui {
class ConfigForm;
}

class UpdateController;

class ConfigForm : public QDialog
{
    Q_OBJECT

public:
    explicit ConfigForm(UpdateController *updateController = nullptr, QWidget *parent = nullptr);
    ~ConfigForm() override;

private slots:
    void applyAutoStart(bool enabled);
    void applyKeepScreenOn(bool enabled);
    void applyAutoCheckUpdate(bool enabled);
    void applyPassword();

private:
    Ui::ConfigForm *ui;
    UpdateController *m_updateController = nullptr;
    void loadSettings();
    void updatePasswordVisibility();
};

#endif // CONFIGFORM_H
