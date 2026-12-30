#pragma once
#include <QDir>
#include <QStandardPaths>
#include <QFile>
#include <QCryptographicHash>
#include <QByteArray>
namespace CodecPreview {
inline void initialize() {
    qunsetenv("DNO_CAM_CISCO_CODEC");
#ifdef Q_OS_WIN
    // Enabled only by the explicit signed/hash-pinned Cisco opt-in installer.
    const auto root=QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation)+"/DNO.CAM-codecs/Cisco/";
    QFile enabled(root+"enabled"), mod(root+"openh264-2.7.0-win64.dll");
    if(!enabled.open(QIODevice::ReadOnly)||enabled.readAll().trimmed()!="true"||!mod.open(QIODevice::ReadOnly)||mod.size()!=975352)return;
    if(QCryptographicHash::hash(mod.readAll(),QCryptographicHash::Sha256).toHex()=="0ef5e7f3b38753b15c13afa0418d4d7805fa228e6adfd3e425bbf758cff1c288")
        qputenv("DNO_CAM_CISCO_CODEC",QDir::toNativeSeparators(mod.fileName()).toLocal8Bit());
#endif
}
}
