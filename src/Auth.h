#pragma once
#include "DeviceStore.h"

#include <QDialog>

class QComboBox;
class QLabel;
class QLineEdit;

// Пароли пользователей: PBKDF2-HMAC-SHA256 с солью, пароль в открытом виде не хранится.
namespace Auth {
DeviceStore::User makeUser(const QString &name, const QString &role, const QString &password);
void setPassword(DeviceStore::User &u, const QString &password);
bool verify(const DeviceStore::User &u, const QString &password);
inline bool isAdmin(const QString &role) { return role == "admin"; }
QString roleTitle(const QString &role); // «Администратор» / «Оператор»
} // namespace Auth

// Окно входа. adminOnly — подтверждение действия паролем администратора (например, выход).
class LoginDialog : public QDialog {
    Q_OBJECT
public:
    LoginDialog(DeviceStore *store, const QString &title, bool adminOnly, QWidget *parent = nullptr);
    QString userName() const { return user_; }
    QString role() const { return role_; }

    void accept() override;

private:
    DeviceStore *store_;
    bool adminOnly_;
    QComboBox *users_;
    QLineEdit *pass_;
    QLabel *error_;
    QString user_, role_;
    int attempts_ = 0;
};
