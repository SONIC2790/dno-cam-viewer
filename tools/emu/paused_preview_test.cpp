// Проверка предпросмотра на синтетическом ролике без доступа к камерам и рабочим настройкам.
#include "VideoGrid.h"
#include "DeviceStore.h"
#include "StreamManager.h"
#include <QApplication>
#include <QTemporaryDir>
#include <QElapsedTimer>
#include <QThread>
#include <QSettings>
#include <QDebug>

int main(int argc, char **argv)
{
    QTemporaryDir profile;
    if (!profile.isValid() || argc != 2) return 1;
    qputenv("CAMVIEWER_CONFIG_DIR",profile.path().toUtf8());
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat,QSettings::UserScope,profile.path());
    QApplication app(argc,argv);
    const auto path = app.arguments()[1];
    StreamManager::instance().setHwDecode(false);
    {
        DeviceStore store;
        DeviceInfo dev;
        dev.host = "127.0.0.1";
        dev.vendor = "hikvision";
        const auto id = channelId(store.addDevice(dev),1);
        VideoGrid grid(&store);
        grid.setLayoutName("1x1");
        grid.setArchiveMode([&](const CameraInfo &,QString *) {return path;});
        grid.assignCamera(0,id);
        QElapsedTimer wait;
        wait.start();
        while (wait.elapsed()<5000 && grid.archivePreview(id).isNull()) {
            app.processEvents();
            QThread::msleep(30);
        }
        grid.setPaused(true,true);
        const auto frame = grid.archivePreview(id);
        if (frame.isNull() || frame.width()>960 || grid.tilePosition(0)>=0) return 2;
        if (!grid.archivePreview("other/1").isNull()) return 3;
        grid.setPaused(true,true);
        if (grid.archivePreview(id)!=frame) return 4;
        grid.restartAll();
        if (!grid.archivePreview(id).isNull()) return 5;
        qInfo() << "Paused preview OK" << frame.size();
    }
    StreamManager::instance().shutdown(3000);
    return 0;
}
