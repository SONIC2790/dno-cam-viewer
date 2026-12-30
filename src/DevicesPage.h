#pragma once
#include <QWidget>

class DeviceStore;
class ProbeQueue;
class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QTableWidget;

// Страница «Устройства» — таблица в стиле SmartPSS: статус, модель, серийный номер, операции.
class DevicesPage : public QWidget {
    Q_OBJECT
public:
    DevicesPage(DeviceStore *store, ProbeQueue *probes, QWidget *parent = nullptr);

    void addDevice(const QString &groupId);
    void editDevice(const QString &id);
    // Импорт полного дерева (.dnocam) — вызывается и при открытии файла из проводника (main.cpp)
    static void importTreeFile(DeviceStore *store, QWidget *parent, const QString &path);

private:
    void rebuild();
    void updateStatusCell(const QString &deviceId);
    void updateCounters();
    QVector<QString> checkedIds() const;   // отмеченные галочкой или выделенные строки
    QVector<QString> markedIds() const;    // только отмеченные галочкой
    void setAllChecked(bool on);
    void updateHeaderCheck();
    void placeHeaderCheck();
    void removeChecked();
    void importCsv();
    void exportCsv();
    void exportTree(); // полное дерево для переноса на другой компьютер
    void openDiscovery();

    DeviceStore *store_;
    ProbeQueue *probes_;
    QTableWidget *table_;
    QLineEdit *search_;
    QComboBox *groupFilter_;
    QLabel *total_;
    QLabel *online_;
    QLabel *probeInfo_;
    QCheckBox *headerCheck_;
};
