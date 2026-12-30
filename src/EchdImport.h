#pragma once
#include "Model.h"

#include <QStringList>
#include <QVector>

// Импорт камер из таблицы-заявки ЕЦХД (и подобных): XML-таблица Excel 2003 (SpreadsheetML, «XML для заполнения»)
// или CSV, сохранённый из Excel. Колонки узнаются по заголовкам: «Имя камеры», «IP адрес», «Канал», «Логин», «Пароль»,
// «Ссылка на видеотрансляцию», «Описание зоны обзора», «Адрес объекта», «Модель устройства».
// Камеры одного сервера с одинаковым адресом потока, где меняется только номер канала (rtsp://IP:8554/live/<канал>),
// становятся одним устройством «Другая» с адресом rtsp://IP:8554/live/{ch} и своими именами каналов;
// остальные — отдельными устройствами со своим адресом.
namespace EchdImport {

struct Plan {
    QVector<DeviceInfo> devices; // groupId не заполнен — путь группы в groups (тот же индекс)
    QStringList groups;
    int cameras = 0;             // строк с камерами
    int noUrl = 0;               // строк без ссылки на поток (пропущены)
};

// Похоже ли на таблицу ЕЦХД: SpreadsheetML или CSV с колонкой «Ссылка…»
bool looksLike(const QByteArray &head);
// Прочитать таблицу (первый лист); пусто и error — не удалось
QVector<QStringList> readTable(const QString &path, QString *error);
// Разобрать строки в устройства; error — не найдены нужные колонки
Plan build(const QVector<QStringList> &rows, QString *error);

} // namespace EchdImport
