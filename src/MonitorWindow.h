#pragma once
#include <QWidget>

#include <functional>

class DeviceStore;
class VideoGrid;
class QComboBox;
class QLabel;
class QScreen;

// Доп. экран: отдельное окно со своей сеткой и своим видом (раскладка, камеры, выбор потоков) — для второго,
// третьего… монитора. Камеры перетаскиваются из дерева главного окна. Одна камера в нескольких окнах — один поток.
class MonitorWindow : public QWidget {
    Q_OBJECT
public:
    // busy(viewId) — открыт ли вид в другом окне (такой вид здесь выбрать нельзя)
    MonitorWindow(DeviceStore *store, const QString &screenName, const QString &viewId,
                  std::function<bool(const QString &)> busy);

    VideoGrid *grid() const { return grid_; }
    QString screenName() const { return screen_; }
    QString viewId() const { return viewId_; }
    void showOnScreen(QScreen *screen); // развёрнутым окном на этом мониторе
    void refreshViews();                 // список видов изменился

signals:
    void closedByUser(const QString &screenName);
    void viewChanged(const QString &screenName, const QString &viewId);
    void fullscreenRequested();

protected:
    void closeEvent(QCloseEvent *e) override;
    void keyPressEvent(QKeyEvent *e) override;

private:
    void switchView(const QString &id);
    void save();
    void setFullscreen(bool full);

    DeviceStore *store_;
    QString screen_, viewId_;
    std::function<bool(const QString &)> busy_;
    QWidget *bar_;
    QLabel *title_;
    QComboBox *views_;
    QComboBox *layouts_;
    VideoGrid *grid_;
    bool loading_ = false;
    bool closingByApp_ = false;
    bool wasMaximized_ = false;

    friend class MainWindow;
};
