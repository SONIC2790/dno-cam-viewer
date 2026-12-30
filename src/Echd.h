#pragma once
#include "Model.h"

#include <QDateTime>
#include <QPair>
#include <QStringList>
#include <QVector>
#include <atomic>

// Сервер видеонаблюдения со «вторым типом интеграции» с ЕЦХД Москвы (реестр ДИТ: Rubezh Video Operator, TRASSIR,
// Macroscop, SecurOS, «Интеллект», Netris, Sentinel, «Орион Видео»…). Регламент ДИТ, Приложение 3, раздел 9 — HTTP + JSON
// на порту HTTP сервера:
//   GET /getcameras                                   → {"cameras":[{"id","channel","channel_name","status"}]}
//   GET /getliveurl?cameraid=ID                       → {"rtspurl":"rtsp://…"}
//   GET /getarchiveranges?cameraid=ID                 → {"cameraid", "ranges":[{"from","to"}]}  (UNIX-время)
//   GET /getarchiveurl?cameraid=ID&fromdatetime=2025-01-01T00:00:00&todatetime=…   (UTC) → {"rtspurl":"rtsp://…"}
// В программе адрес потока — псевдоадрес echd://user:pass@IP:<порт HTTP>/live/<канал> (/archive/<канал>?from=&to=),
// настоящий RTSP запрашивается при подключении (через Trassir::resolve — общий путь «адрес по запросу»).
// Все функции, кроме построения адресов, блокирующие: только из рабочих потоков.
namespace Echd {

bool isServer(const DeviceInfo &d); // vendor == "echd"
bool isPseudo(const QString &url);
// mainStream = false — доп. поток: в API ЕЦХД его нет; у Rubezh (адрес /live/<N>) это /live/<N>/1, иначе — основной
QString liveUrl(const DeviceInfo &d, int channel, bool mainStream = true);
QString archiveUrl(const DeviceInfo &d, int channel, const QDateTime &from, const QDateTime &to);

struct Camera {
    QString id;
    int channel = 0;
    QString name;
    QString status;
};
// Список камер сервера (для «Определить»: число каналов и имена)
QVector<Camera> cameras(const DeviceInfo &d, QString *error, const std::atomic<bool> *stop = nullptr);
// Псевдоадрес → настоящий адрес RTSP (с логином устройства, если сервер его не вписал); пусто — ошибка в error
QString resolve(const QString &pseudo, QString *error, const std::atomic<bool> *stop = nullptr);
// Отрезки архива канала за сутки
QVector<QPair<QDateTime, QDateTime>> recordedDay(const DeviceInfo &d, int channel, const QDate &day, QString *error,
                                                 const std::atomic<bool> *stop = nullptr, const QDate &lastDay = {});

} // namespace Echd
