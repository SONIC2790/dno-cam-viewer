#include "DeviceDialog.h"
#include "DeviceStore.h"
#include "StreamDecoder.h"
#include "Theme.h"
#include "XiaomiDialog.h"

#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QHostAddress>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QRegularExpression>
#include <QSpinBox>
#include <QVBoxLayout>

#include <thread>

static QLabel *req(const QString &text)
{
    // Подпись с красной звёздочкой — обязательное поле
    auto *l = new QLabel(QString("%1 <span style='color:#e74c3c'>*</span>").arg(text));
    l->setTextFormat(Qt::RichText);
    return l;
}

DeviceDialog::DeviceDialog(DeviceStore *store, const DeviceInfo &dev, bool isNew, QWidget *parent)
    : QDialog(parent), store_(store), base_(dev), isNew_(isNew)
{
    setWindowTitle(isNew ? tr("Добавить устройство") : tr("Устройство: %1").arg(dev.name));
    setMinimumWidth(560);

    name_ = new QLineEdit(dev.name);
    name_->setPlaceholderText(tr("например: Склад, регистратор 1"));
    vendor_ = new QComboBox;
    for (const auto &p : VendorProfile::all()) {
        if (!isNew && p.key == "xiaomi" && dev.vendor != "xiaomi")
            continue;
        vendor_->addItem(p.name, p.key);
        vendor_->setItemData(vendor_->count() - 1,
                             p.brands.isEmpty() ? p.note : tr("Также: %1\n%2").arg(p.brands, p.note), Qt::ToolTipRole);
    }
    // Автоматически: программа сама находит производителя, порты и TCP/UDP (по ответам устройства)
    vendor_->insertItem(0, tr("Автоматически (определить по устройству)"), "auto");
    vendor_->setItemData(0, tr("Проверяются порты и протоколы: Dahua, Hikvision, XMeye, ONVIF; транспорт TCP/UDP — замером"),
                         Qt::ToolTipRole);
    vendor_->setCurrentIndex(isNew ? 0 : std::max(0, vendor_->findData(dev.vendor)));
    if (store_->remote()) {
        vendor_->removeItem(vendor_->findData("auto"));
        vendor_->setCurrentIndex(qMax(0,vendor_->findData(dev.vendor)));
    }
    vendor_->setMaxVisibleItems(20);
    vendorNote_ = new QLabel;
    vendorNote_->setObjectName("Hint");
    vendorNote_->setWordWrap(true);

    host_ = new QLineEdit(dev.host);
    host_->setPlaceholderText("192.168.1.108");
    port_ = new QSpinBox;
    port_->setRange(1, 65535);
    port_->setValue(dev.port);
    rtspPort_ = new QSpinBox;
    rtspPort_->setRange(1, 65535);
    rtspPort_->setValue(dev.rtspPort);
    httpPort_ = new QSpinBox;
    httpPort_->setRange(1, 65535);
    httpPort_->setValue(dev.httpPort);

    group_ = new QComboBox;
    group_->addItem(tr("По умолчанию"), QString());
    for (const auto &g : store_->groups())
        group_->addItem(store_->groupPath(g.id), g.id);
    group_->setCurrentIndex(std::max(0, group_->findData(dev.groupId)));

    user_ = new QLineEdit(dev.user);
    pass_ = new QLineEdit(dev.password);
    pass_->setEchoMode(QLineEdit::Password);

    type_ = new QComboBox;
    type_->addItem(tr("Камера (IPC)"), "IPC");
    type_->addItem(tr("Сетевой регистратор (NVR)"), "NVR");
    type_->addItem(tr("Гибридный регистратор (DVR/XVR)"), "DVR");
    type_->setCurrentIndex(std::max(0, type_->findData(dev.type)));
    channels_ = new QSpinBox;
    channels_->setRange(1, 256);
    channels_->setValue(dev.channels);
    transport_ = new QComboBox;
    transport_->addItem(tr("TCP (надёжнее)"), true);
    transport_->addItem(tr("UDP (меньше задержка)"), false);
    transport_->setCurrentIndex(dev.tcp ? 0 : 1);
    trust_ = new QCheckBox(tr("Доверять сертификату сервера (самоподписанный)"));
    trust_->setChecked(dev.trustSelfSigned);
    trust_->setToolTip(tr("SDK TRASSIR работает по HTTPS, обычно с самоподписанным сертификатом. Включайте, только если\n"
                          "сервер в вашей сети и вы ему доверяете: подлинность сервера при этом не проверяется."));

    customMain_ = new QLineEdit(dev.customMain);
    customMain_->setPlaceholderText("rtsp://IP:554/путь?channel={ch}  или  http://IP/video.cgi");
    customSub_ = new QLineEdit(dev.customSub);
    customSub_->setPlaceholderText(tr("необязательно"));
    customBox_ = new QWidget;
    auto *cf = new QFormLayout(customBox_);
    cf->setContentsMargins(0, 0, 0, 0);
    cf->addRow(tr("Основной поток:"), customMain_);
    cf->addRow(tr("Доп. поток:"), customSub_);

    infoLabel_ = new QLabel;
    infoLabel_->setWordWrap(true);
    if (!dev.model.isEmpty())
        infoLabel_->setText(tr("Модель: %1   S/N: %2   Прошивка: %3").arg(dev.model, dev.serial, dev.firmware));
    preview_ = new QLabel;
    preview_->setObjectName("Hint");
    preview_->setWordWrap(true);
    preview_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    status_ = new QLabel;
    status_->setWordWrap(true);

    auto *form = new QFormLayout;
    form->setLabelAlignment(Qt::AlignRight | Qt::AlignVCenter);
    form->setHorizontalSpacing(14);
    form->setVerticalSpacing(9);
    form->addRow(req(tr("Имя устройства:")), name_);
    form->addRow(tr("Производитель:"), vendor_);
    form->addRow(QString(), vendorNote_);
    form->addRow(req(tr("IP / имя домена:")), host_);
    auto *ports = new QHBoxLayout;
    ports->addWidget(port_);
    ports->addWidget(new QLabel(tr("RTSP:")));
    ports->addWidget(rtspPort_);
    ports->addWidget(new QLabel(tr("HTTP:")));
    ports->addWidget(httpPort_);
    form->addRow(req(tr("Порт:")), ports);
    form->addRow(tr("Группа:"), group_);
    form->addRow(req(tr("Логин:")), user_);
    form->addRow(tr("Пароль:"), pass_);
    auto *typeRow = new QHBoxLayout;
    typeRow->addWidget(type_, 1);
    typeRow->addWidget(new QLabel(tr("каналов:")));
    typeRow->addWidget(channels_);
    form->addRow(tr("Тип:"), typeRow);
    form->addRow(tr("Транспорт:"), transport_);
    form->addRow(QString(), trust_);
    form->addRow(customBox_);
    form->addRow(QString(), infoLabel_);
    form->addRow(QString(), preview_);

    detectBtn_ = new QPushButton(Theme::icon("search"), tr("Определить"));
    detectBtn_->setToolTip(tr("Узнать модель, тип, число и названия каналов (Dahua API / Hikvision ISAPI / ONVIF)"));
    detectBtn_->setVisible(dev.vendor != "xiaomi");
    auto *testBtn = new QPushButton(Theme::icon("camera"), tr("Проверить видео"));
    connect(detectBtn_, &QPushButton::clicked, this, [this] { runDetect(false, false); });
    connect(testBtn, &QPushButton::clicked, this, &DeviceDialog::runStreamTest);

    okBtn_ = new QPushButton(isNew ? tr("Добавить") : tr("Сохранить"));
    okBtn_->setObjectName("Primary");
    okBtn_->setDefault(true);
    auto *cancel = new QPushButton(tr("Отмена"));
    connect(cancel, &QPushButton::clicked, this, &QDialog::reject);
    connect(okBtn_, &QPushButton::clicked, this, [this] {
        if (!validate())
            return;
        if (isNew_ && !detected_ && !store_->remote())
            runDetect(true, false);
        else
            accept();
    });

    auto *buttons = new QHBoxLayout;
    buttons->addWidget(detectBtn_);
    buttons->addWidget(testBtn);
    if (store_->remote()) {
        detectBtn_->hide();
        testBtn->hide();
        pass_->setPlaceholderText(tr("Пустое поле сохраняет пароль сервера"));
    }
    buttons->addStretch();
    if (isNew && !store_->remote()) {
        contBtn_ = new QPushButton(tr("Сохранить и продолжить"));
        connect(contBtn_, &QPushButton::clicked, this, [this] {
            if (!validate())
                return;
            if (!detected_)
                runDetect(false, true);
            else {
                emit saveAndContinue(device());
                // Следующее устройство: тот же производитель/группа/логин, адрес +1
                QHostAddress a(host_->text().trimmed());
                if (a.protocol() == QAbstractSocket::IPv4Protocol)
                    host_->setText(QHostAddress(a.toIPv4Address() + 1).toString());
                name_->clear();
                if (fromAuto_)
                    vendor_->setCurrentIndex(0); // снова «Автоматически»
                detected_ = false;
                infoLabel_->clear();
                status_->setText(tr("Сохранено. Введите следующее устройство."));
                name_->setFocus();
            }
        });
        buttons->addWidget(contBtn_);
    }
    buttons->addWidget(okBtn_);
    buttons->addWidget(cancel);

    auto *lay = new QVBoxLayout(this);
    lay->setContentsMargins(20, 16, 20, 14);
    lay->addLayout(form);
    lay->addWidget(status_);
    lay->addSpacing(6);
    lay->addLayout(buttons);

    connect(vendor_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, &DeviceDialog::vendorChanged);
    for (QLineEdit *e : {host_, user_, pass_, customMain_, customSub_})
        connect(e, &QLineEdit::textChanged, this, &DeviceDialog::updatePreview);
    connect(rtspPort_, QOverload<int>::of(&QSpinBox::valueChanged), this, &DeviceDialog::updatePreview);
    connect(channels_, QOverload<int>::of(&QSpinBox::valueChanged), this, &DeviceDialog::updatePreview);
    connect(host_, &QLineEdit::textEdited, this, [this] { detected_ = false; });
    connect(user_, &QLineEdit::textEdited, this, [this] { detected_ = false; });
    connect(pass_, &QLineEdit::textEdited, this, [this] { detected_ = false; });

    // Без лишнего сброса портов при открытии существующего устройства
    const QString v = vendor_->currentData().toString();
    customBox_->setVisible(v == "custom" || v == "xiaomi");
    trust_->setVisible(v == "trassir_server");
    vendorNote_->setText(v == "auto" ? tr("Производитель, порты и транспорт (TCP/UDP) определятся при добавлении.")
                                     : VendorProfile::byKey(v).note);
    vendorNote_->setVisible(!vendorNote_->text().isEmpty());
    updatePreview();
}

void DeviceDialog::vendorChanged()
{
    if (isNew_ && vendor_->currentData().toString() == "xiaomi") {
        XiaomiDialog xiaomi(store_, group_->currentData().toString(), this);
        xiaomi.exec();
        if (xiaomi.addedCount() > 0)
            reject();
        else
            vendor_->setCurrentIndex(0);
        return;
    }
    if (vendor_->currentData().toString() == "auto") {
        detectBtn_->show();
        customBox_->setVisible(false);
        trust_->setVisible(false);
        vendorNote_->setText(tr("Производитель, порты и транспорт (TCP/UDP) определятся при добавлении."));
        vendorNote_->setVisible(true);
        detected_ = false;
        updatePreview();
        return;
    }
    const VendorProfile &p = VendorProfile::byKey(vendor_->currentData().toString());
    port_->setValue(p.servicePort);
    rtspPort_->setValue(p.rtspPort);
    if (p.key == "foscam")
        httpPort_->setValue(88);
    customBox_->setVisible(p.key == "custom" || p.key == "xiaomi");
    detectBtn_->setVisible(p.key != "xiaomi");
    trust_->setVisible(p.key == "trassir_server");
    if (p.key == "trassir_server")
        httpPort_->setValue(8080); // порт SDK
    vendorNote_->setText(p.brands.isEmpty() ? p.note : tr("Также: %1. %2").arg(p.brands, p.note));
    vendorNote_->setVisible(!vendorNote_->text().isEmpty());
    detected_ = false;
    updatePreview();
}

DeviceInfo DeviceDialog::device() const
{
    DeviceInfo d = base_;
    d.name = name_->text().trimmed();
    d.vendor = vendor_->currentData().toString();
    d.host = host_->text().trimmed();
    d.port = port_->value();
    d.rtspPort = rtspPort_->value();
    d.httpPort = httpPort_->value();
    d.groupId = group_->currentData().toString();
    d.user = user_->text().trimmed();
    d.password = pass_->text();
    d.type = type_->currentData().toString();
    d.channels = channels_->value();
    d.tcp = transport_->currentData().toBool();
    d.trustSelfSigned = d.vendor == "trassir_server" && trust_->isChecked();
    d.customMain = customMain_->text().trimmed();
    d.customSub = customSub_->text().trimmed();
    if (detected_ && lastProbe_.ok) {
        if (!lastProbe_.model.isEmpty()) d.model = lastProbe_.model;
        if (!lastProbe_.serial.isEmpty()) d.serial = lastProbe_.serial;
        if (!lastProbe_.firmware.isEmpty()) d.firmware = lastProbe_.firmware;
        if (d.channels > 1)
            d.channelNames = lastProbe_.channelNames;
        if (!lastProbe_.onvifUris.isEmpty())
            d.onvifUris = lastProbe_.onvifUris;
    }
    if (d.name.isEmpty())
        d.name = d.host;
    return d;
}

bool DeviceDialog::validate()
{
    if (host_->text().trimmed().isEmpty()) {
        status_->setText(tr("<span style='color:#e74c3c'>Укажите IP-адрес или имя устройства</span>"));
        host_->setFocus();
        return false;
    }
    const auto vendor = vendor_->currentData().toString();
    if ((vendor == "custom" || vendor == "xiaomi") && customMain_->text().trimmed().isEmpty() && (!store_->remote() || isNew_ || vendor != base_.vendor)) {
        status_->setText(tr("<span style='color:#e74c3c'>Укажите адрес основного потока</span>"));
        customMain_->setFocus();
        return false;
    }
    return true;
}

void DeviceDialog::updatePreview()
{
    const DeviceInfo d = device();
    if (d.vendor == "auto") {
        preview_->setText(tr("Адреса потоков определятся автоматически («Определить» или «Добавить»)."));
        return;
    }
    const QString m = buildStreamUrl(d, d.firstChannel, true);
    const QString s = buildStreamUrl(d, d.firstChannel, false);
    if (d.vendor == "onvif" && m.isEmpty()) {
        preview_->setText(tr("Адреса потоков будут получены по ONVIF (кнопка «Определить»)."));
        return;
    }
    if (d.vendor == "echd") {
        preview_->setText(tr("Канал %1 — адрес RTSP выдаёт сервер (getliveurl) при подключении.\n"
                             "доп. поток: у Rubezh — /live/<камера>/1, у других серверов — как основной")
                              .arg(d.firstChannel));
        return;
    }
    preview_->setText(tr("Канал %1 — осн.: %2\nдоп.: %3").arg(d.firstChannel).arg(maskedUrl(m), maskedUrl(s)));
}

void DeviceDialog::runDetect(bool thenAccept, bool thenContinue)
{
    if (!validate())
        return;
    detectBtn_->setEnabled(false);
    okBtn_->setEnabled(false);
    if (contBtn_)
        contBtn_->setEnabled(false);
    status_->setText(tr("Определение устройства…"));
    fromAuto_ = vendor_->currentData().toString() == "auto";
    auto *probe = new DeviceProbe(this);
    connect(probe, &DeviceProbe::progress, status_, &QLabel::setText);
    connect(probe, &DeviceProbe::finished, this, [=](const ProbeResult &r) {
        probe->deleteLater();
        detectBtn_->setEnabled(true);
        okBtn_->setEnabled(true);
        if (contBtn_)
            contBtn_->setEnabled(true);
        lastProbe_ = r;
        if (r.ok) {
            detected_ = true;
            // Производитель: родной API важнее ONVIF
            const QString cur = vendor_->currentData().toString();
            auto setVendor = [this](const QString &key) {
                const QSignalBlocker b(vendor_);
                vendor_->setCurrentIndex(vendor_->findData(key));
                const VendorProfile &p = VendorProfile::byKey(key);
                port_->setValue(p.servicePort);
                rtspPort_->setValue(p.rtspPort);
                customBox_->setVisible(key == "custom");
                trust_->setVisible(key == "trassir_server");
                vendorNote_->setText(p.note);
                vendorNote_->setVisible(!p.note.isEmpty());
            };
            const QString own = r.vendor == "onvif" ? onvifVendorProfile(r) : QString();
            if (!own.isEmpty() && (cur == "custom" || cur == "onvif" || cur == "auto" ||
                                   (cur == "dlink_942l" && own == "hikvision"))) {
                // Для известных моделей выбираем профиль с поддержкой архива.
                setVendor(own);
            } else if (r.vendor == "onvif") {
                if (cur == "custom" || cur == "auto")
                    setVendor("onvif");
            } else if (r.vendor != cur &&
                       (cur == "auto" || cur == "dahua" || cur == "hikvision" || cur == "onvif" || cur == "custom" ||
                        r.vendor == "xiongmai" || (cur == "dlink_942l" && r.vendor == "hikvision"))) {
                setVendor(r.vendor);
            }
            if (r.vendor == "custom" && !r.streamUrl.isEmpty()) { // MJPEG по HTTP: найденный адрес потока
                setVendor("custom");
                customMain_->setText(r.streamUrl);
                customSub_->clear();
            }
            applyDetectedPorts(r);
            detected_ = true; // смена производителя выше могла сбросить флаг
            type_->setCurrentIndex(std::max(0, type_->findData(r.type)));
            channels_->setValue(std::max(1, r.channels));
            if (name_->text().trimmed().isEmpty() && r.channels > 1 && !r.model.isEmpty())
                name_->setText(r.model);
            infoLabel_->setText(tr("<b>%1</b> %2 · S/N %3 · %4 · каналов: %5 <span style='color:#8b9099'>(%6)</span>")
                                    .arg(r.manufacturer, r.model, r.serial, r.type)
                                    .arg(r.channels)
                                    .arg(r.method));
            updatePreview();
            pickTransport([this, thenAccept, thenContinue] {
                if (thenAccept)
                    accept();
                else if (thenContinue && contBtn_)
                    contBtn_->click();
            });
        } else {
            status_->setText(QString("<span style='color:#e74c3c'>%1</span>").arg(r.error.toHtmlEscaped().replace("\n", "<br>")));
            if ((thenAccept || thenContinue) && vendor_->currentData().toString() == "auto") {
                QMessageBox::warning(this, tr("Не удалось определить"),
                                     tr("Не удалось автоматически определить устройство:\n%1\n\n"
                                        "Проверьте адрес, логин и пароль или выберите производителя вручную.").arg(r.error));
            } else if (thenAccept || thenContinue) {
                if (QMessageBox::question(this, tr("Не удалось определить"),
                                          tr("Не удалось автоматически определить устройство:\n%1\n\n"
                                             "Сохранить с введёнными параметрами?").arg(r.error)) == QMessageBox::Yes) {
                    detected_ = true; // больше не спрашиваем
                    lastProbe_ = ProbeResult();
                    if (thenAccept)
                        accept();
                    else if (contBtn_)
                        contBtn_->click();
                }
            }
        }
    });
    const DeviceInfo d = device();
    probe->setTrustSelfSigned(d.trustSelfSigned);
    probe->setServicePort(d.port);
    probe->start(d.host, d.httpPort, d.user, d.password, d.vendor);
}

bool DeviceDialog::lanHost() const
{
    const QHostAddress a(host_->text().trimmed());
    if (a.protocol() != QAbstractSocket::IPv4Protocol)
        return false;
    const quint32 v = a.toIPv4Address();
    return (v >> 24) == 10 || (v >> 20) == (172u << 4 | 1) || (v >> 16) == (192u << 8 | 168);
}

void DeviceDialog::applyDetectedPorts(const ProbeResult &r)
{
    if (r.httpPort > 0)
        httpPort_->setValue(r.httpPort);
    if (r.rtspPort > 0)
        rtspPort_->setValue(r.rtspPort);
    if (r.servicePort > 0)
        port_->setValue(r.servicePort);
}

void DeviceDialog::pickTransport(std::function<void()> done)
{
    const DeviceInfo d = device();
    const QString url = buildStreamUrl(d, d.firstChannel, true);
    if (url.isEmpty() || !url.startsWith("rtsp", Qt::CaseInsensitive)) { // TRASSIR и т. п. — транспорт не подбираем
        status_->setText(tr("<span style='color:#2ecc40'>Устройство определено</span>"));
        done();
        return;
    }
    status_->setText(tr("Устройство определено. Подбор транспорта: замер TCP и UDP…"));
    detectBtn_->setEnabled(false);
    okBtn_->setEnabled(false);
    if (contBtn_)
        contBtn_->setEnabled(false);
    QPointer<DeviceDialog> self(this);
    std::thread([self, url, done] {
        const StreamDecoder::Measure t = StreamDecoder::measure(url, true);
        const StreamDecoder::Measure u = StreamDecoder::measure(url, false);
        QMetaObject::invokeMethod(qApp, [self, t, u, done] {
            if (!self)
                return;
            self->detectBtn_->setEnabled(true);
            self->okBtn_->setEnabled(true);
            if (self->contBtn_)
                self->contBtn_->setEnabled(true);
            auto txt = [](const StreamDecoder::Measure &m) {
                return m.ok ? tr("%1 к/с").arg(m.fps, 0, 'f', 1) : tr("нет (%1)").arg(m.error);
            };
            QString verdict;
            if (t.ok || u.ok) {
                // Локальная сеть: при равном результате UDP (меньше задержка, лучше при многих потоках с регистратора).
                // Через интернет / NAT — TCP, если UDP не заметно лучше (UDP там теряет пакеты и не проходит NAT).
                const bool udp = !t.ok || (u.ok && u.corrupt <= t.corrupt &&
                                           (u.fps > t.fps * 1.15 || (self->lanHost() && u.fps >= t.fps * 0.95)));
                self->transport_->setCurrentIndex(udp ? 1 : 0);
                verdict = tr("<span style='color:#2ecc40'>Устройство определено</span> · транспорт <b>%1</b> "
                             "(TCP: %2, UDP: %3)")
                              .arg(udp ? "UDP" : "TCP", txt(t).toHtmlEscaped(), txt(u).toHtmlEscaped());
            } else {
                verdict = tr("<span style='color:#e6a23c'>Устройство определено, но видео основного потока не получено "
                             "(TCP: %1, UDP: %2). Проверьте адрес потока и права пользователя.</span>")
                              .arg(t.error.toHtmlEscaped(), u.error.toHtmlEscaped());
            }
            self->status_->setText(verdict);
            done();
        });
    }).detach();
}

void DeviceDialog::runStreamTest()
{
    if (!validate())
        return;
    const DeviceInfo d = device();
    const QString sub = buildStreamUrl(d, d.firstChannel, false);
    const QString main = buildStreamUrl(d, d.firstChannel, true);
    if (main.isEmpty() || d.vendor == "auto") {
        status_->setText(tr("Сначала нажмите «Определить» (адреса ONVIF ещё не получены)"));
        return;
    }
    status_->setText(tr("Проверка видео канала %1…").arg(d.firstChannel));
    QPointer<DeviceDialog> self(this);
    std::thread([self, main, sub, tcp = d.tcp] {
        const QString rm = StreamDecoder::probe(main, tcp);
        const QString rs = sub == main ? QString("—") : StreamDecoder::probe(sub, tcp);
        QMetaObject::invokeMethod(qApp, [self, rm, rs] {
            if (self)
                self->status_->setText(tr("Основной поток: %1<br>Доп. поток: %2").arg(rm.toHtmlEscaped(), rs.toHtmlEscaped()));
        });
    }).detach();
}
