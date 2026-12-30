#include "Autostart.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSettings>
#include <QStandardPaths>
#include <QTextStream>

namespace {

#ifdef _WIN32
const char *kRunKey = "HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion\\Run";
const char *kValue = "DNO.CAM Viewer";

QString command()
{
    return QString("\"%1\" %2").arg(QDir::toNativeSeparators(QCoreApplication::applicationFilePath()),
                                    QString::fromLatin1(Autostart::kTrayArg));
}
#else
QString desktopFile()
{
    return QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation) + "/autostart/dnocam-viewer.desktop";
}
#endif

} // namespace

namespace Autostart {

bool enabled()
{
#ifdef _WIN32
    QSettings run(kRunKey, QSettings::NativeFormat);
    return run.contains(kValue);
#else
    return QFile::exists(desktopFile());
#endif
}

bool setEnabled(bool on)
{
#ifdef _WIN32
    QSettings run(kRunKey, QSettings::NativeFormat);
    if (on)
        run.setValue(kValue, command()); // путь к текущему exe: после переустановки в другую папку — обновится
    else
        run.remove(kValue);
    run.sync();
    return run.status() == QSettings::NoError;
#else
    const QString f = desktopFile();
    if (!on)
        return !QFile::exists(f) || QFile::remove(f);
    QDir().mkpath(QFileInfo(f).absolutePath());
    QFile out(f);
    if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text))
        return false;
    QTextStream s(&out);
    s.setCodec("UTF-8");
    s << "[Desktop Entry]\n"
      << "Type=Application\n"
      << "Name=DNO.CAM Viewer\n"
      << "Exec=\"" << QStringLiteral("/usr/bin/dnocam-viewer") << "\" " << kTrayArg << "\n"
      << "Icon=dnocam-viewer\n"
      << "X-GNOME-Autostart-enabled=true\n";
    return true;
#endif
}

} // namespace Autostart
