#pragma once
#include "Model.h"

#include <QDateTime>
#include <QPair>
#include <QStringList>
#include <QVector>

#include <atomic>

// Видеосервер TRASSIR (DSSL) через SDK: https://IP:<порт SDK, 8080>.
// Живое видео и архив выдаются по временным токенам, поэтому в программе адрес потока — «псевдоадрес»
// trassir://user:pass@IP:8080/live/<канал>?stream=main&video=555 (или /archive/<канал>?from=&to=),
// а настоящий rtsp://IP:555/<токен> получается при подключении (Trassir::resolve, в потоке приёма).
//
// Запросы к SDK — через FFmpeg (HTTPS есть и в сборке для Windows, где у Qt нет OpenSSL).
// Сертификат сервера проверяется; самоподписанный принимается только с разрешения пользователя
// (DeviceInfo::trustSelfSigned, галочка «Доверять сертификату сервера»).
// Все функции, кроме построения адресов, блокирующие: вызывать только из рабочих потоков.
namespace Trassir {

bool isServer(const DeviceInfo &d); // vendor == "trassir_server"
bool isPseudo(const QString &url);
QString liveUrl(const DeviceInfo &d, int channel, bool mainStream);
QString archiveUrl(const DeviceInfo &d, int channel, const QDateTime &from, const QDateTime &to);

struct Resolved {
    QString rtsp;      // настоящий адрес потока
    QString playUrl;   // архив: команда play — отправить после открытия потока
    bool trust = false;
    QString error;
};
Resolved resolve(const QString &pseudo, const std::atomic<bool> *stop = nullptr, int playbackSpeed = 1);
void afterOpen(const Resolved &r, const std::atomic<bool> *stop = nullptr);

struct ChannelList {
    QStringList names;
    QString error;
};
ChannelList channels(const DeviceInfo &d); // вход заново и список каналов (для «Определить»)

// Отрезки записи канала за сутки (по битовой карте секунд из archive_events)
QVector<QPair<QDateTime, QDateTime>> recordedDay(const DeviceInfo &d, int channel, const QDate &day, QString *error,
                                                 const std::atomic<bool> *stop = nullptr, const QDate &lastDay = {});

// Разбор битовой карты суток (шестнадцатеричная строка, бит = секунда, старший бит цифры — раньше)
QVector<QPair<int, int>> decodeTimeline(const QString &hex); // [начало, конец) в секундах от начала суток

} // namespace Trassir
