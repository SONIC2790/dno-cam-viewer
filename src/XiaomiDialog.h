#pragma once

#include "Model.h"
#include <QDialog>
#include <functional>

class DeviceStore;
class QComboBox;
class QLabel;
class QLineEdit;
class QListWidget;
class QNetworkAccessManager;
class QPushButton;

class XiaomiDialog : public QDialog {
    Q_OBJECT
public:
    XiaomiDialog(DeviceStore *store, const QString &groupId, QWidget *parent);
    int addedCount() const { return added_; }

private:
    using Response = std::function<void(int, const QByteArray &)>;
    void request(const QByteArray &method, const QString &path, Response done,
                 const QByteArray &body = {});
    void reloadAccounts(bool afterLogin = false);
    void login();
    void loadCameras();
    void addNextCamera();
    void clearChallenge();
    void updateButtons();

    DeviceStore *store_;
    QString groupId_;
    QNetworkAccessManager *network_;
    QComboBox *account_;
    QComboBox *region_;
    QLineEdit *user_;
    QLineEdit *password_;
    QLabel *passwordLabel_;
    QLineEdit *answer_;
    QLabel *challenge_;
    QLabel *status_;
    QListWidget *cameras_;
    QPushButton *login_;
    QPushButton *load_;
    QPushButton *add_;
    QByteArray challengeField_;
    bool busy_ = false;
    int added_ = 0;
};
