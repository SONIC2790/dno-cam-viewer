#pragma once
#include <QString>

class DeviceStore;
class QMainWindow;

// Снимки окон для руководства пользователя: переменная CAMVIEWER_DOCSHOTS=<папка> (только для документации).
namespace DocShots {
void run(QMainWindow *win, DeviceStore *store, const QString &dir);
}
