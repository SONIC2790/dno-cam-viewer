#pragma once
#include <QPointer>
#include <QList>
#include <QWidget>

class DeviceStore;
class PtzClient;
class QComboBox;
class QLabel;
class QSlider;
class QToolButton;

// Окно управления PTZ (плавающее, поверх программы): стрелки (удерживать — камера едет, отпустить — стоп),
// зум, фокус (Dahua), скорость, предустановки. Клавиши: стрелки, +/− (зум), PgUp/PgDn (фокус).
class PtzPanel : public QWidget {
    Q_OBJECT
public:
    PtzPanel(DeviceStore *store, QWidget *parent);
    void setCamera(const QString &camId); // открыть для канала (проверка поддержки — сразу)

protected:
    void keyPressEvent(QKeyEvent *e) override;
    void keyReleaseEvent(QKeyEvent *e) override;
    void hideEvent(QHideEvent *e) override;

private:
    QToolButton *holdButton(const QString &text, const QString &tip, int pan, int tilt, int zoom, int focus = 0);
    void setControlsEnabled(bool on);
    void fillPresets();
    void savePreset();

    DeviceStore *store_;
    QString camId_;
    QPointer<PtzClient> client_;
    QLabel *title_;
    QLabel *status_;
    QWidget *controls_;
    QSlider *speed_;
    QComboBox *presets_;
    QToolButton *focusNear_ = nullptr, *focusFar_ = nullptr;
    QLabel *focusLabel_ = nullptr;
    QLabel *motionHint_ = nullptr;
    QList<QWidget *> continuousControls_;
    int keyPan_ = 0, keyTilt_ = 0, keyZoom_ = 0;
};
