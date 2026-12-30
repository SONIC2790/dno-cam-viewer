#include "Auth.h"
#include "Crypto.h"
#include "Theme.h"

#include <QComboBox>
#include <QCryptographicHash>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageAuthenticationCode>
#include <QPushButton>
#include <QRandomGenerator>
#include <QTimer>
#include <QVBoxLayout>

namespace {

constexpr int kIterations = 20000;

using Crypto::pbkdf2;

// Сравнение без утечки по времени
bool sameBytes(const QByteArray &a, const QByteArray &b)
{
    if (a.size() != b.size())
        return false;
    char diff = 0;
    for (int i = 0; i < a.size(); ++i)
        diff |= char(a[i] ^ b[i]);
    return diff == 0;
}

} // namespace

namespace Auth {

void setPassword(DeviceStore::User &u, const QString &password)
{
    QByteArray salt(16, '\0');
    for (int i = 0; i < salt.size(); ++i)
        salt[i] = char(QRandomGenerator::system()->bounded(256));
    u.salt = QString::fromLatin1(salt.toBase64());
    u.hash = QString::fromLatin1(pbkdf2(password.toUtf8(), salt, kIterations).toBase64());
}

DeviceStore::User makeUser(const QString &name, const QString &role, const QString &password)
{
    DeviceStore::User u;
    u.name = name;
    u.role = role;
    setPassword(u, password);
    return u;
}

bool verify(const DeviceStore::User &u, const QString &password)
{
    const QByteArray salt = QByteArray::fromBase64(u.salt.toLatin1());
    const QByteArray want = QByteArray::fromBase64(u.hash.toLatin1());
    if (salt.isEmpty() || want.isEmpty())
        return false;
    return sameBytes(pbkdf2(password.toUtf8(), salt, kIterations), want);
}

QString roleTitle(const QString &role)
{
    return isAdmin(role) ? QObject::tr("Администратор") : QObject::tr("Оператор");
}

} // namespace Auth

// ---------------- Окно входа ----------------

LoginDialog::LoginDialog(DeviceStore *store, const QString &title, bool adminOnly, QWidget *parent)
    : QDialog(parent), store_(store), adminOnly_(adminOnly)
{
    setWindowTitle(title);
    setWindowFlags(windowFlags() & ~Qt::WindowContextHelpButtonHint);
    setMinimumWidth(380);

    auto *l = new QVBoxLayout(this);
    l->setContentsMargins(24, 20, 24, 18);
    l->setSpacing(12);

    auto *logo = new QLabel("DNO.CAM <b>VIEWER</b>");
    logo->setObjectName("Logo");
    logo->setAlignment(Qt::AlignCenter);
    l->addWidget(logo);
    auto *sub = new QLabel(adminOnly ? tr("Требуется пароль администратора") : tr("Вход в программу"));
    sub->setObjectName("Hint");
    sub->setAlignment(Qt::AlignCenter);
    l->addWidget(sub);
    l->addSpacing(6);

    auto *form = new QFormLayout;
    form->setLabelAlignment(Qt::AlignRight | Qt::AlignVCenter);
    form->setHorizontalSpacing(12);
    users_ = new QComboBox;
    for (const auto &u : store_->users()) {
        if (adminOnly_ && !Auth::isAdmin(u.role))
            continue;
        users_->addItem(Theme::icon("user", Theme::kText, 16),
                        QString("%1  (%2)").arg(u.name, Auth::roleTitle(u.role)), u.name);
    }
    const int last = users_->findData(store_->lastUser());
    if (last >= 0)
        users_->setCurrentIndex(last);
    pass_ = new QLineEdit;
    pass_->setEchoMode(QLineEdit::Password);
    pass_->setPlaceholderText(tr("Пароль"));
    form->addRow(tr("Пользователь:"), users_);
    form->addRow(tr("Пароль:"), pass_);
    l->addLayout(form);

    error_ = new QLabel;
    error_->setStyleSheet(QString("color:%1;").arg(Theme::kDanger.name()));
    error_->setAlignment(Qt::AlignCenter);
    error_->hide();
    l->addWidget(error_);

    auto *bb = new QDialogButtonBox;
    auto *ok = bb->addButton(adminOnly ? tr("Подтвердить") : tr("Войти"), QDialogButtonBox::AcceptRole);
    ok->setObjectName("Primary");
    ok->setDefault(true);
    bb->addButton(tr("Отмена"), QDialogButtonBox::RejectRole);
    connect(bb, &QDialogButtonBox::accepted, this, &LoginDialog::accept);
    connect(bb, &QDialogButtonBox::rejected, this, &LoginDialog::reject);
    l->addWidget(bb);

    pass_->setFocus();
    Theme::darkTitleBar(this);
}

void LoginDialog::accept()
{
    const QString name = users_->currentData().toString();
    for (const auto &u : store_->users()) {
        if (u.name != name)
            continue;
        if ((!adminOnly_ || Auth::isAdmin(u.role)) && Auth::verify(u, pass_->text())) {
            user_ = u.name;
            role_ = u.role;
            if (!adminOnly_)
                store_->setLastUser(u.name);
            QDialog::accept();
            return;
        }
    }
    ++attempts_;
    error_->setText(tr("Неверный пароль"));
    error_->show();
    pass_->selectAll();
    pass_->setFocus();
    // После нескольких ошибок — пауза, чтобы затруднить перебор
    if (attempts_ >= 3) {
        setEnabled(false);
        error_->setText(tr("Неверный пароль. Подождите %1 с").arg(attempts_ * 2));
        QTimer::singleShot(attempts_ * 2000, this, [this] {
            setEnabled(true);
            pass_->setFocus();
        });
    }
}
