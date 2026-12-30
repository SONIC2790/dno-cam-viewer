#include "DocShots.h"
#include "ArchivePage.h"
#include "DeviceDialog.h"
#include "DevicePropertiesDialog.h"
#include "DeviceStore.h"
#include "ExportDialog.h"
#include "PtzPanel.h"
#include "RecordTaskDialog.h"
#include "SettingsDialog.h"
#include "RecServer.h"

#include <QAbstractButton>
#include <QApplication>
#include <QDir>
#include <QLabel>
#include <QLineEdit>
#include <QRegularExpression>
#include <QSpinBox>
#include <QMainWindow>
#include <QOpenGLWidget>
#include <QPainter>
#include <QPixmap>
#include <QScreen>
#include <QGuiApplication>
#include <QTabWidget>
#include <QTimer>

#include <functional>
#include <memory>

// Снимки окон для руководства пользователя (CAMVIEWER_DOCSHOTS=<папка>). Ничего не меняет в настройках
// (кроме открытия окон) и завершает программу в конце. Только для подготовки документации.
namespace {

struct Runner {
    QMainWindow *win;
    DeviceStore *store;
    QString dir;
    QVector<std::pair<int, std::function<void()>>> steps; // (ждать мс, действие)
    int i = 0;

    void save(QWidget *w, const QString &name)
    {
        // С экрана, как видит пользователь: grab() не захватывает подписи поверх видео (OpenGL)
        w->raise();
        w->activateWindow();
        QApplication::processEvents();
        QScreen *scr = w->screen() ? w->screen() : QGuiApplication::primaryScreen();
        const QRect g = w->frameGeometry();
        QPixmap px = scr->grabWindow(0, g.x() - scr->geometry().x(), g.y() - scr->geometry().y(), g.width(), g.height());
        // Экран недоступен (свёрнутый удалённый рабочий стол) — снимок самого окна, без рамки
        const QImage im = px.toImage().scaled(32, 32);
        bool black = true;
        for (int y = 0; y < im.height() && black; ++y)
            for (int x = 0; x < im.width(); ++x)
                if (qGray(im.pixel(x, y)) > 8) {
                    black = false;
                    break;
                }
        if (px.isNull() || black) {
            px = w->grab();
            // Видео (OpenGL) — отдельно из буфера кадра, чтобы попали подписи плиток
            QPainter pp(&px);
            for (QOpenGLWidget *gl : w->findChildren<QOpenGLWidget *>())
                if (gl->isVisible())
                    pp.drawImage(gl->mapTo(w, QPoint(0, 0)), gl->grabFramebuffer());
        }
        px.save(dir + "/" + name + ".png");
    }
    QAbstractButton *button(QWidget *root, const QString &text)
    {
        for (QAbstractButton *b : root->findChildren<QAbstractButton *>())
            if (b->text() == text && b->isVisible())
                return b;
        return nullptr;
    }
    void next()
    {
        if (i >= steps.size()) {
            qApp->quit();
            return;
        }
        auto st = steps[i++];
        QTimer::singleShot(st.first, [this, st] {
            st.second();
            next();
        });
    }
};

} // namespace

void DocShots::run(QMainWindow *win, DeviceStore *store, const QString &dir)
{
    QDir().mkpath(dir);
    auto *r = new Runner{win, store, dir, {}};
    win->setWindowFlag(Qt::WindowStaysOnTopHint, true); // поверх других окон на время съёмки
    win->showNormal();
    win->resize(1600, 900);
    win->move(40, 40);
    QStringList cams;
    for (const auto &d : store->devices())
        for (int ch = d.firstChannel; ch < d.firstChannel + d.channels; ++ch)
            cams << channelId(d.id, ch);
    const QString firstDev = store->devices().isEmpty() ? QString() : store->devices().first().id;

    auto &s = r->steps;
    s.push_back({12000, [r] { r->save(r->win, "01_live"); }});
    s.push_back({100, [r] {
                     if (auto *b = r->button(r->win, QObject::tr("Устройства")))
                         b->click();
                 }});
    s.push_back({2500, [r] { r->save(r->win, "02_devices"); }});
    s.push_back({100, [r, cams] {
                     if (auto *b = r->button(r->win, QObject::tr("Архив")))
                         b->click();
                     if (auto *a = r->win->findChild<ArchivePage *>())
                         for (int k = 0; k < std::min<int>(4, int(cams.size())); ++k) {
                             a->openCamera(cams[k]);
                             if (k == 0)
                                 a->setLayoutName("2x2");
                         }
                 }});
    s.push_back({12000, [r] { r->save(r->win, "03_archive"); }});
    s.push_back({100, [r] {
                     if (auto *b = r->button(r->win, QObject::tr("Просмотр")))
                         b->click();
                 }});
    // Настройки: все вкладки
    auto dlg = std::make_shared<QPointer<SettingsDialog>>();
    s.push_back({1500, [r, dlg] {
                     auto *d = new SettingsDialog(r->store, "admin", r->win);
                     d->setAttribute(Qt::WA_DeleteOnClose);
                     d->resize(1000, 760);
                     d->setWindowFlag(Qt::WindowStaysOnTopHint, true);
                     d->show();
                     d->move(r->win->pos() + QPoint(120, 80));
                     if (RecServer *rs = RecServer::instance())
                         d->setRecordStatus(rs->activeNames(), rs->problems());
                     *dlg = d;
                 }});
    for (int t = 0; t < 7; ++t)
        s.push_back({t == 0 ? 3000 : 2000, [r, dlg, t] {
                         if (!*dlg)
                             return;
                         auto *tabs = (*dlg)->findChild<QTabWidget *>();
                         if (!tabs || t >= tabs->count())
                             return;
                         tabs->setCurrentIndex(t);
                         if (t == 3) {
                             // Веб-интерфейс: порт по умолчанию и условный адрес вместо настоящих адресов этого ПК
                             for (QSpinBox *sp : tabs->currentWidget()->findChildren<QSpinBox *>())
                                 if (sp->value() == 18089)
                                     sp->setValue(8088);
                             for (QLabel *l : tabs->currentWidget()->findChildren<QLabel *>()) {
                                 QString tx = l->text();
                                 if (!tx.contains("://"))
                                     continue;
                                 const QString br = tx.contains("<br") ? QString("<br>") : QString(QChar('\n'));
                                 tx.replace(QRegularExpression("(https?://[0-9.]+:[0-9]+/?(<br>|<br/>|\\n)?)+"),
                                            "https://192.168.1.10:8088/" + br);
                                 l->setText(tx);
                             }
                         }
                         QTimer::singleShot(1200, [r, dlg, t] {
                             if (*dlg)
                                 r->save(*dlg, QString("10_settings_%1").arg(t));
                         });
                     }});
    s.push_back({2000, [dlg] {
                     if (*dlg)
                         (*dlg)->close();
                 }});
    // Добавление устройства
    s.push_back({500, [r] {
                     DeviceInfo d;
                     auto *dd = new DeviceDialog(r->store, d, true, r->win);
                     dd->setAttribute(Qt::WA_DeleteOnClose);
                     for (QLineEdit *e : dd->findChildren<QLineEdit *>()) {
                         if (e->placeholderText() == "192.168.1.108")
                             e->setText("192.168.1.64");
                     }
                     dd->setWindowFlag(Qt::WindowStaysOnTopHint, true);
                     dd->show();
                     dd->move(r->win->pos() + QPoint(120, 80));
                     QTimer::singleShot(1500, [r, dd] {
                         r->save(dd, "20_device_add");
                         dd->close();
                     });
                 }});
    // Свойства устройства (сбор сведений)
    s.push_back({2500, [r, firstDev] {
                     if (firstDev.isEmpty())
                         return;
                     auto *pd = new DevicePropertiesDialog(r->store, firstDev, true, r->win);
                     pd->setAttribute(Qt::WA_DeleteOnClose);
                     pd->resize(980, 700);
                     pd->setWindowFlag(Qt::WindowStaysOnTopHint, true);
                     pd->show();
                     pd->move(r->win->pos() + QPoint(120, 80));
                     QTimer::singleShot(9000, [r, pd] {
                         r->save(pd, "21_device_properties");
                         pd->close();
                     });
                 }});
    // Задание записи
    s.push_back({10500, [r, cams] {
                     RecordTask t;
                     t.id = "doc";
                     t.name = QObject::tr("Склад ночью");
                     t.cameras = cams.mid(0, 2).toVector();
                     t.mode = RecordTask::AnyMotion;
                     t.fromMin = 20 * 60;
                     t.toMin = 8 * 60;
                     t.keepDays = 14;
                     auto *rd = new RecordTaskDialog(r->store, t, r->win);
                     rd->setAttribute(Qt::WA_DeleteOnClose);
                     rd->setWindowFlag(Qt::WindowStaysOnTopHint, true);
                     rd->show();
                     rd->move(r->win->pos() + QPoint(120, 80));
                     QTimer::singleShot(1500, [r, rd] {
                         r->save(rd, "22_record_task");
                         rd->close();
                     });
                 }});
    // Выгрузка
    s.push_back({2500, [r, cams] {
                     const QDateTime to = QDateTime::currentDateTime().addSecs(-600);
                     auto *ed = new ExportDialog(r->store, cams.mid(0, 4).toVector(), cams.mid(0, 1).toVector(), to.addSecs(-900), to, r->win);
                     ed->setAttribute(Qt::WA_DeleteOnClose);
                     ed->setWindowFlag(Qt::WindowStaysOnTopHint, true);
                     ed->show();
                     ed->move(r->win->pos() + QPoint(120, 80));
                     QTimer::singleShot(1500, [r, ed] {
                         r->save(ed, "23_export");
                         ed->close();
                     });
                 }});
    // PTZ
    s.push_back({2500, [r] {
                     QString ptzCam;
                     for (const auto &d : r->store->devices())
                         if (d.id == "ptz")
                             ptzCam = channelId(d.id, 1);
                     if (ptzCam.isEmpty())
                         return;
                     auto *p = new PtzPanel(r->store, r->win);
                     p->setCamera(ptzCam);
                     p->setWindowFlag(Qt::WindowStaysOnTopHint, true);
                     p->show();
                     p->move(r->win->pos() + QPoint(120, 80));
                     QTimer::singleShot(6000, [r, p] {
                         r->save(p, "24_ptz");
                         p->close();
                         p->deleteLater();
                     });
                 }});
    s.push_back({8000, [] {}});
    r->next();
}
