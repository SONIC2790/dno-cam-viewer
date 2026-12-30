#pragma once
#include <QHash>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QStringList>
#include <QTimer>

class DeviceStore;
class DetailsCollector;

// Фоновая проверка дисков: регистраторы и камеры Hikvision (ISAPI: состояние, SMART) и Dahua (CGI: состояние, ошибки),
// а также диски службы записи (SMART, «не смонтирован», ошибки). Результат — значок на плитках и в списке устройств.
// Опрос по очереди, по одному устройству, раз в 30 минут; неверный пароль — устройство больше не опрашивается,
// пока его настройки не изменят (несколько неверных входов блокируют учётную запись).
class DiskHealth : public QObject {
    Q_OBJECT
public:
    struct Problem {
        int level = 0; // 0 — норма / неизвестно, 1 — предупреждение (жёлтый), 2 — неисправность (красный)
        QString text;  // по строке на диск
        // Для подсказки: заголовок («Диск неисправен» / «Диск: внимание») и подробности
        QString tooltip() const
        {
            const QString head = level >= 2 ? tr("Диск неисправен") : tr("Диск: внимание");
            return text.isEmpty() ? head : head + "\n" + text;
        }
        static QString tr(const char *s) { return QObject::tr(s); }
    };
    explicit DiskHealth(DeviceStore *store, QObject *parent = nullptr);
    ~DiskHealth() override;
    static DiskHealth *instance();

    Problem forDevice(const QString &deviceId) const { return dev_.value(deviceId); }
    // Камера: диск её устройства и (если камеру пишет служба) диски службы
    Problem forCamera(const QString &camId) const;

signals:
    void changed();

private:
    void startRound();
    void checkNext();
    void updateServer();

    DeviceStore *store_;
    QHash<QString, Problem> dev_;
    Problem server_;
    QStringList queue_;
    QSet<QString> authFailed_;
    QPointer<DetailsCollector> busy_;
    QTimer round_;
};
