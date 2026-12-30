#pragma once
#include <QSet>
#include <QTimer>
#include <QTreeWidget>

class DeviceStore;

// Дерево для просмотра: Группы → Устройства → Каналы (регистраторы раскрываются автоматически).
// Перетаскивание в сетку: канал, устройство целиком или группа целиком.
class DeviceTree : public QTreeWidget {
    Q_OBJECT
public:
    explicit DeviceTree(DeviceStore *store, QWidget *parent = nullptr);

    void rebuild();
    void setFilter(const QString &text);
    void setEditable(bool on) { editable_ = on; } // оператор не меняет устройства и группы
    QString currentGroupId() const;

signals:
    void showChannels(const QVector<QString> &channelIds);
    void editDevice(const QString &deviceId);
    void addDevice(const QString &groupId);

protected:
    QMimeData *mimeData(const QList<QTreeWidgetItem *> items) const override;
    QStringList mimeTypes() const override;
    void dragEnterEvent(QDragEnterEvent *e) override;
    void dragMoveEvent(QDragMoveEvent *e) override;
    void dropEvent(QDropEvent *e) override;
    void contextMenuEvent(QContextMenuEvent *e) override;
    void keyPressEvent(QKeyEvent *e) override;

public:
    enum Role { TypeRole = Qt::UserRole + 1, IdRole };
    enum Type { GroupType = 1, DeviceType, ChannelType };

    void refreshDisks(); // значки дисков (DiskHealth) у всех устройств
    QVector<QString> selectedChannels() const;

private:
    void updateStatus(const QString &deviceId);
    void refreshRecording();
    static QIcon withRecDot(const QIcon &base);
    static QIcon withDiskBadge(const QIcon &base, int level);
    QTimer recTimer_;
    QStringList recShown_;
    QTreeWidgetItem *deviceItem(const QString &id) const;

    DeviceStore *store_;
    bool editable_ = true;
    QString filter_;
    QSet<QString> expanded_;  // раскрытые пользователем папки и регистраторы
    bool rebuilding_ = false; // раскрытие при перестроении (поиск) — не выбор пользователя
};
