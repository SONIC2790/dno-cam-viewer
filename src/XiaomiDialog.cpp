#include "XiaomiDialog.h"
#include "DeviceStore.h"
#include "XiaomiBridge.h"

#include <QComboBox>
#include <QCryptographicHash>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QNetworkAccessManager>
#include <QNetworkProxy>
#include <QNetworkReply>
#include <QPixmap>
#include <QPushButton>
#include <QSet>
#include <QUrl>
#include <QUrlQuery>
#include <QVBoxLayout>

namespace {
const QString rtspBase = QString("rtsp://127.0.0.1:%1/").arg(XiaomiBridge::rtspPort);
const QString xiaomiPath = QStringLiteral("/api/xiaomi");
}

XiaomiDialog::XiaomiDialog(DeviceStore *store, const QString &groupId, QWidget *parent)
    : QDialog(parent), store_(store), groupId_(groupId), network_(new QNetworkAccessManager(this))
{
    setWindowTitle(tr("Камеры Xiaomi / Mi Home"));
    resize(620, 480);
    network_->setProxy(QNetworkProxy::NoProxy);

    user_ = new QLineEdit;
    password_ = new QLineEdit;
    password_->setEchoMode(QLineEdit::Password);
    challenge_ = new QLabel;
    challenge_->setTextFormat(Qt::PlainText);
    answer_ = new QLineEdit;
    login_ = new QPushButton(tr("Войти"));
    account_ = new QComboBox;
    region_ = new QComboBox;
    region_->addItem(tr("Россия"), "ru");
    region_->addItem(tr("Китай"), "cn");
    region_->addItem(tr("Европа"), "de");
    region_->addItem(tr("Сингапур"), "sg");
    region_->addItem(tr("Индия"), "i2");
    region_->addItem(tr("Тайвань"), "tw");
    region_->addItem(tr("США"), "us");
    load_ = new QPushButton(tr("Загрузить камеры"));
    cameras_ = new QListWidget;
    status_ = new QLabel;
    status_->setTextFormat(Qt::PlainText);
    status_->setWordWrap(true);
    add_ = new QPushButton(tr("Добавить выбранные"));
    auto *close = new QPushButton(tr("Закрыть"));

    auto *hint = new QLabel(tr("Войдите в Mi Home, выберите регион и отметьте камеры. "
                              "Для совместимых камер доступно видео через интернет."));
    hint->setWordWrap(true);
    auto *form = new QFormLayout;
    form->addRow(tr("Логин Xiaomi:"), user_);
    passwordLabel_ = new QLabel(tr("Пароль Xiaomi:"));
    passwordLabel_->setBuddy(password_);
    form->addRow(passwordLabel_, password_);
    form->addRow(challenge_, answer_);
    form->addRow(login_);
    form->addRow(tr("Аккаунт:"), account_);
    form->addRow(tr("Регион Mi Home:"), region_);
    form->addRow(load_);
    auto *buttons = new QHBoxLayout;
    buttons->addStretch();
    buttons->addWidget(add_);
    buttons->addWidget(close);
    auto *layout = new QVBoxLayout(this);
    layout->addWidget(hint);
    layout->addLayout(form);
    layout->addWidget(cameras_);
    layout->addWidget(status_);
    layout->addLayout(buttons);

    connect(login_, &QPushButton::clicked, this, &XiaomiDialog::login);
    connect(load_, &QPushButton::clicked, this, &XiaomiDialog::loadCameras);
    connect(add_, &QPushButton::clicked, this, &XiaomiDialog::addNextCamera);
    connect(close, &QPushButton::clicked, this, &QDialog::reject);
    connect(cameras_, &QListWidget::itemChanged, this, &XiaomiDialog::updateButtons);
    for (auto *combo : {account_, region_})
        connect(combo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this] {
            cameras_->clear();
            updateButtons();
        });
    clearChallenge();
    status_->setText(tr("Подключение Mi Home…"));
    auto &bridge = XiaomiBridge::instance();
    connect(&bridge, &XiaomiBridge::stateChanged, this, [this, &bridge] {
        if (bridge.ready())
            reloadAccounts();
        else
            status_->setText(bridge.error());
        updateButtons();
    });
    if (bridge.ready())
        reloadAccounts();
    else
        bridge.start(store_->configPath());
    updateButtons();
}

void XiaomiDialog::request(const QByteArray &method, const QString &path, Response done,
                            const QByteArray &body)
{
    auto req = XiaomiBridge::instance().apiRequest(path);
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/x-www-form-urlencoded");
    req.setTransferTimeout(15000);
    busy_ = true;
    updateButtons();
    auto *reply = network_->sendCustomRequest(req, method, body);
    connect(reply, &QNetworkReply::finished, this, [this, reply, done] {
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const auto data = reply->readAll();
        reply->deleteLater();
        busy_ = false;
        done(status, data);
        updateButtons();
    });
}

void XiaomiDialog::reloadAccounts(bool afterLogin)
{
    request("GET", xiaomiPath, [this, afterLogin](int code, const QByteArray &data) {
        const auto json = QJsonDocument::fromJson(data);
        if (code != 200 || !json.isArray()) {
            status_->setText(tr("Не удалось получить аккаунты Xiaomi. Закройте окно и попробуйте ещё раз."));
            return;
        }
        QString selected = account_->currentText();
        QStringList previous;
        for (int i = 0; i < account_->count(); ++i)
            previous.append(account_->itemText(i));
        account_->clear();
        for (const auto &value : json.array()) {
            const auto account = value.toString();
            if (account.isEmpty())
                continue;
            account_->addItem(account);
            if (afterLogin && !previous.contains(account))
                selected = account;
        }
        if (account_->findText(selected) >= 0)
            account_->setCurrentText(selected);
        status_->setText(afterLogin ? tr("Вход выполнен. Выберите аккаунт и регион.")
                                   : tr("Войдите в Xiaomi или выберите сохранённый аккаунт."));
    });
}

void XiaomiDialog::clearChallenge()
{
    challengeField_.clear();
    challenge_->clear();
    challenge_->hide();
    answer_->clear();
    answer_->hide();
    login_->setText(tr("Войти"));
}

void XiaomiDialog::login()
{
    QByteArray body;
    if (challengeField_.isEmpty()) {
        if (user_->text().trimmed().isEmpty() || password_->text().isEmpty()) {
            status_->setText(tr("Введите логин и пароль Xiaomi."));
            return;
        }
        body = "username=" + QUrl::toPercentEncoding(user_->text().trimmed())
               + "&password=" + QUrl::toPercentEncoding(password_->text());
        password_->clear();
    } else {
        if (answer_->text().trimmed().isEmpty()) {
            status_->setText(tr("Введите ответ на запрос Xiaomi."));
            return;
        }
        body = challengeField_ + '=' + QUrl::toPercentEncoding(answer_->text().trimmed());
    }

    status_->setText(tr("Подключение к аккаунту Xiaomi…"));
    request("POST", xiaomiPath, [this](int code, const QByteArray &data) {
        clearChallenge();
        if (code >= 200 && code < 300) {
            reloadAccounts(true);
            return;
        }
        if (code == 401) {
            const auto obj = QJsonDocument::fromJson(data).object();
            const auto captcha = obj.value("captcha").toString();
            QPixmap image;
            if (!captcha.isEmpty() && image.loadFromData(QByteArray::fromBase64(captcha.toLatin1()))) {
                challengeField_ = "captcha";
                challenge_->setPixmap(image);
                status_->setText(tr("Введите символы с картинки."));
            } else if (!obj.value("verify_email").toString().isEmpty() ||
                       !obj.value("verify_phone").toString().isEmpty()) {
                challengeField_ = "verify";
                challenge_->setText(tr("Код подтверждения:"));
                status_->setText(tr("Введите код, полученный по электронной почте или SMS."));
            }
            if (!challengeField_.isEmpty()) {
                challenge_->show();
                answer_->show();
                login_->setText(tr("Подтвердить"));
                answer_->setFocus();
                return;
            }
        }
        status_->setText(tr("Вход не выполнен. Проверьте данные аккаунта Xiaomi и подключение к интернету."));
    }, body);
}

void XiaomiDialog::loadCameras()
{
    cameras_->clear();
    status_->setText(tr("Загрузка камер…"));
    QUrlQuery query;
    query.addQueryItem("id", account_->currentText());
    query.addQueryItem("region", region_->currentData().toString());
    request("GET", xiaomiPath + '?' + query.toString(QUrl::FullyEncoded),
            [this](int code, const QByteArray &data) {
        const auto obj = QJsonDocument::fromJson(data).object();
        const auto sources = obj.value("sources");
        if (code != 200 || (!sources.isArray() && !obj.contains("sources"))) {
            status_->setText(tr("Не удалось загрузить список. Проверьте регион Mi Home и повторите вход."));
            return;
        }
        QSet<QString> existing;
        for (const auto &device : store_->devices())
            existing.insert(device.customMain);
        int skipped = 0;
        for (const auto &entry : sources.toArray()) {
            const auto camera = entry.toObject();
            const QString source = camera.value("url").toString();
            const QUrl url(source);
            const QUrlQuery params(url);
            const QString did = params.queryItemValue("did");
            if (!url.isValid() || url.scheme() != "xiaomi" || url.host().isEmpty() || did.isEmpty()) {
                ++skipped;
                continue;
            }
            const auto identity = url.userName() + '/' + url.password() + '/' + did
                                  + '/' + params.queryItemValue("subdid");
            const auto hash = QCryptographicHash::hash(identity.toUtf8(), QCryptographicHash::Sha256);
            const QString stream = "dnocam-xiaomi-" + QString::fromLatin1(hash.toHex().left(24));
            const QString playback = rtspBase + stream;
            if (existing.contains(playback)) {
                ++skipped;
                continue;
            }
            existing.insert(playback);
            const QString model = params.queryItemValue("model");
            const QString name = camera.value("name").toString(model);
            auto *item = new QListWidgetItem(model.isEmpty() ? name : tr("%1 (%2)").arg(name, model), cameras_);
            item->setData(Qt::UserRole, source);
            item->setData(Qt::UserRole + 1, stream);
            item->setData(Qt::UserRole + 2, name);
            item->setData(Qt::UserRole + 3, model);
            item->setCheckState(Qt::Unchecked);
        }
        status_->setText(tr("Доступно для добавления: %1. Пропущено: %2.")
                             .arg(cameras_->count()).arg(skipped));
    });
}

void XiaomiDialog::addNextCamera()
{
    QListWidgetItem *item = nullptr;
    for (int i = 0; i < cameras_->count(); ++i) {
        auto *candidate = cameras_->item(i);
        if (candidate->checkState() == Qt::Checked) {
            item = candidate;
            break;
        }
    }
    if (!item) {
        status_->setText(tr("Добавлено камер: %1.").arg(added_));
        return;
    }
    const QString stream = item->data(Qt::UserRole + 1).toString();
    const QString source = item->data(Qt::UserRole).toString();
    const QString name = item->data(Qt::UserRole + 2).toString();
    const QString model = item->data(Qt::UserRole + 3).toString();
    status_->setText(tr("Добавление камеры %1…").arg(name));
    const auto path = QString("/api/streams?name=%1&src=%2")
                          .arg(stream, QString::fromLatin1(QUrl::toPercentEncoding(source)));
    request("PUT", path, [this, item, stream, name, model](int code, const QByteArray &) {
        if (code < 200 || code >= 300) {
            status_->setText(tr("Не удалось сохранить поток %1 в go2rtc. "
                                "Проверьте доступ к папке настроек DNO.CAM. "
                                "Добавлено камер: %2.").arg(name).arg(added_));
            return;
        }
        DeviceInfo device;
        device.name = name;
        device.groupId = groupId_;
        device.vendor = "xiaomi";
        device.host = "127.0.0.1";
        device.user.clear();
        device.port = device.rtspPort = XiaomiBridge::rtspPort;
        device.customMain = rtspBase + stream;
        device.type = "IPC";
        device.channels = 1;
        device.model = model;
        device.tcp = true;
        store_->addDevice(device);
        ++added_;
        delete item;
        addNextCamera();
    });
}

void XiaomiDialog::updateButtons()
{
    bool selected = false;
    for (int i = 0; i < cameras_->count(); ++i)
        selected |= cameras_->item(i)->checkState() == Qt::Checked;
    const bool enabled = !busy_ && XiaomiBridge::instance().ready();
    for (QWidget *widget : {static_cast<QWidget *>(user_), static_cast<QWidget *>(password_),
                            static_cast<QWidget *>(answer_), static_cast<QWidget *>(account_),
                            static_cast<QWidget *>(region_), static_cast<QWidget *>(cameras_)})
        widget->setEnabled(enabled);
    const bool waitingForChallenge = !challengeField_.isEmpty();
    password_->setVisible(!waitingForChallenge);
    passwordLabel_->setVisible(!waitingForChallenge);
    password_->setEnabled(enabled && !waitingForChallenge);
    user_->setEnabled(enabled && !waitingForChallenge);
    login_->setEnabled(enabled);
    load_->setEnabled(enabled && account_->count() > 0);
    add_->setEnabled(enabled && selected);
}
