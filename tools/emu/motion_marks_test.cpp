#include "MotionMarks.h"
#include "DeviceStore.h"
#include "Timeline.h"
#include <QApplication>
#include <QTemporaryDir>
#include <QSettings>
#include <QMouseEvent>
#include <QFile>

#define CHECK(x) do { if (!(x)) return __LINE__; } while(false)

int main(int argc, char **argv)
{
    QTemporaryDir profile;
    CHECK(profile.isValid());
    qputenv("CAMVIEWER_CONFIG_DIR",profile.path().toUtf8());
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat,QSettings::UserScope,profile.path());
    QApplication app(argc,argv);
    const QDate day(2026,12,25);
    QString file, id;
    MotionMarks::List marks;
    {
        DeviceStore store;
        DeviceInfo dev;
        dev.host="127.0.0.1";
        dev.vendor="hikvision";
        dev.channels=2;
        const auto key=store.addDevice(dev);
        id=channelId(key,1);
        store.setViewer("one");
        file=MotionMarks::path(store,id,day,false);
        CHECK(file.startsWith(profile.path()));
        CHECK(file!=MotionMarks::path(store,channelId(key,2),day,false));
        CHECK(file!=MotionMarks::path(store,id,day.addDays(1),false));
        CHECK(file!=MotionMarks::path(store,id,day,true));
        store.setViewer("two");
        CHECK(file!=MotionMarks::path(store,id,day,false));
        CHECK(MotionMarks::append(file,{{86399,86400},{32400,32402}},marks));
        CHECK(MotionMarks::append(file,{{32400,32402},{32401,32404},{32404,32405}},marks));
        CHECK(!MotionMarks::append(file,{{0,86401}},marks));
    }
    DeviceStore reopened;
    reopened.setViewer("one");
    CHECK(file==MotionMarks::path(reopened,id,day,false));
    CHECK(MotionMarks::read(file,marks));
    CHECK(marks.size()==2 && marks.first()==qMakePair(32400,32405));
    Timeline t;
    t.setDay(day);
    t.setRows({"test"});
    t.resize(1022,t.sizeHint().height());
    t.setMotionMarks(0,marks);
    QDateTime at;
    QObject::connect(&t,&Timeline::seekRequested,[&](QDateTime time){at=time;});
    QMouseEvent release(QEvent::MouseButtonRelease,QPointF(475,38),Qt::LeftButton,Qt::NoButton,Qt::NoModifier);
    QApplication::sendEvent(&t,&release);
    CHECK(at==QDateTime(day,QTime(9,0)));
    CHECK(!t.hasRecordAt(at));
    t.setDay(day.addDays(1));
    QApplication::sendEvent(&t,&release);
    CHECK(at.time()!=QTime(9,0));
    QFile bad(file);
    CHECK(bad.open(QIODevice::WriteOnly));
    bad.write("[[]]");
    bad.close();
    CHECK(!MotionMarks::append(file,{{1,2}},marks));
    CHECK(MotionMarks::clear(file));
    CHECK(MotionMarks::read(file,marks) && marks.isEmpty());
}
