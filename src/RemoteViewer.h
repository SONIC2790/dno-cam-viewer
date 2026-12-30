#pragma once
#include "RemoteSession.h"
#include <QWidget>

class RemoteViewer : public QWidget {
    Q_OBJECT
public:
    static constexpr int ModeChanged = 42;
    static bool clientInstallation();
    static bool saveMode(bool server,QWidget *owner = nullptr);
    static int chooseMode();
    static int runClient(bool trayStart);
    void suspend(bool hidden);
    int autoLockMinutes() const { return session_.settings["autoLock"].toInt(); }
    QString title() const;
    void stop();
    void togglePanel();
signals:
    void disconnected(const QString &reason);
    void fullscreenRequested();
private:
    explicit RemoteViewer(RemoteSession session, QWidget *parent);
    RemoteSession session_;
    class VideoGrid *grid_;
    class ArchivePage *archive_;
    class MainWindow *live_ = nullptr;
    bool checking_ = false, stopped_ = false;
};
