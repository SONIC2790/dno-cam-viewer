#pragma once
#include <QString>

// Журнал потоков: подключения, обрывы, «нет новых кадров», предупреждения FFmpeg (потеря/опоздание RTP-пакетов и т. п.).
// Файл streams.log в папке настроек (рядом с camviewer.json), при 5 МБ — streams.log.1. Пароли в адресах скрыты.
// Нужен для разбора «зависаний» на реальных камерах: пользователь присылает файл.
namespace StreamLog {

void init(bool verbose);             // verbose — подробный журнал FFmpeg (переменная CAMVIEWER_DEBUG)
void write(const QString &line);     // потокобезопасно, с меткой времени
QString path();

} // namespace StreamLog
