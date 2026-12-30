#include "ServerConfig.h"
#include "../Crypto.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QMutex>
#include <QSaveFile>
#include <QTextStream>

#include <cstdio>
#include <algorithm>

namespace {
constexpr int kPassIterations = 60000;

QString enc(const QString &s) { return s.isEmpty() ? QString() : Crypto::protectLocal(s); }
QString dec(const QString &s) { return s.isEmpty() ? QString() : Crypto::unprotectLocal(s); }
} // namespace

// ---------------- Камера ----------------

QJsonObject ServerCam::toJson(bool forFile) const
{
    QJsonObject o{{"id", id}, {"name", name}, {"device", device}, {"tcp", tcp}, {"vendor", vendor},
                  {"host", host}, {"httpPort", httpPort}, {"user", user}, {"channel", channel},
                  {"hasSub", !subUrl.isEmpty()}};
    if (forFile) {
        o.insert("mainEnc", enc(mainUrl));
        o.insert("subEnc", enc(subUrl));
        o.insert("passEnc", enc(password));
    }
    return o;
}

ServerCam ServerCam::fromJson(const QJsonObject &o, bool fromFile)
{
    ServerCam c;
    c.id = o["id"].toString();
    c.name = o["name"].toString();
    c.device = o["device"].toString();
    c.tcp = o["tcp"].toBool(true);
    c.vendor = o["vendor"].toString();
    c.host = o["host"].toString();
    c.httpPort = o["httpPort"].toInt(80);
    c.user = o["user"].toString();
    c.channel = std::max(1, o["channel"].toInt(1));
    if (fromFile) {
        c.mainUrl = dec(o["mainEnc"].toString());
        c.subUrl = dec(o["subEnc"].toString());
        c.password = dec(o["passEnc"].toString());
    } else { // от программы — открытым текстом (только через 127.0.0.1 после входа)
        c.mainUrl = o["mainUrl"].toString();
        c.subUrl = o["subUrl"].toString();
        c.password = o["password"].toString();
    }
    return c;
}

bool ServerCam::sameSecrets(const ServerCam &o) const
{
    return mainUrl == o.mainUrl && subUrl == o.subUrl && password == o.password;
}

// ---------------- Диск ----------------

QJsonObject StorageVolume::toJson() const
{
    return QJsonObject{{"path", QDir::fromNativeSeparators(path)}, {"enabled", enabled}, {"reserveGb", reserveGb}};
}

StorageVolume StorageVolume::fromJson(const QJsonObject &o)
{
    StorageVolume v;
    v.path = QDir::cleanPath(QDir::fromNativeSeparators(o["path"].toString().trimmed()));
    v.enabled = o["enabled"].toBool(true);
    v.reserveGb = std::clamp(o["reserveGb"].toInt(10), 1, 100000);
    return v;
}

// ---------------- Настройки ----------------

bool ServerConfig::load(const QString &file, QString *error)
{
    QFile f(file);
    if (!f.exists())
        return true; // первый запуск
    if (!f.open(QIODevice::ReadOnly)) {
        if (error)
            *error = f.errorString();
        return false;
    }
    QJsonParseError pe;
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &pe);
    if (!doc.isObject()) {
        if (error)
            *error = pe.errorString();
        return false;
    }
    const QJsonObject root = doc.object();
    passHash = root["passHash"].toString();
    passSalt = root["passSalt"].toString();
    port = std::clamp(root["port"].toInt(8095), 1, 65535);
    cams.clear();
    for (const auto &v : root["cams"].toArray()) {
        const ServerCam c = ServerCam::fromJson(v.toObject(), true);
        if (!c.id.isEmpty())
            cams.push_back(c);
    }
    tasks.clear();
    for (const auto &v : root["tasks"].toArray()) {
        const RecordTask t = RecordTask::fromJson(v.toObject());
        if (!t.id.isEmpty())
            tasks.push_back(t);
    }
    volumes.clear();
    for (const auto &v : root["volumes"].toArray()) {
        const StorageVolume s = StorageVolume::fromJson(v.toObject());
        if (!s.path.isEmpty())
            volumes.push_back(s);
    }
    return true;
}

bool ServerConfig::save(const QString &file, QString *error) const
{
    QJsonArray ca, ta, va;
    for (const auto &c : cams)
        ca.append(c.toJson(true));
    for (const auto &t : tasks)
        ta.append(t.toJson());
    for (const auto &v : volumes)
        va.append(v.toJson());
    const QJsonObject root{{"version", 1}, {"passHash", passHash}, {"passSalt", passSalt}, {"port", port},
                           {"cams", ca}, {"tasks", ta}, {"volumes", va}};
    QDir().mkpath(QFileInfo(file).absolutePath());
    QSaveFile f(file);
    if (!f.open(QIODevice::WriteOnly)) {
        if (error)
            *error = f.errorString();
        return false;
    }
    f.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
    if (!f.commit()) {
        if (error)
            *error = f.errorString();
        return false;
    }
    QFile::setPermissions(file, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    return true;
}

const ServerCam *ServerConfig::cam(const QString &id) const
{
    for (const auto &c : cams)
        if (c.id == id)
            return &c;
    return nullptr;
}

void ServerConfig::setPassword(const QString &password)
{
    const QByteArray salt = Crypto::randomBytes(16);
    passSalt = QString::fromLatin1(salt.toBase64());
    passHash = QString::fromLatin1(Crypto::pbkdf2(password.toUtf8(), salt, kPassIterations).toBase64());
}

bool ServerConfig::checkPassword(const QString &password) const
{
    if (passHash.isEmpty())
        return false;
    const QByteArray h = Crypto::pbkdf2(password.toUtf8(), QByteArray::fromBase64(passSalt.toLatin1()), kPassIterations);
    const QByteArray want = QByteArray::fromBase64(passHash.toLatin1());
    if (h.size() != want.size())
        return false;
    unsigned char diff = 0; // сравнение за постоянное время
    for (int i = 0; i < h.size(); ++i)
        diff |= static_cast<unsigned char>(h[i] ^ want[i]);
    return diff == 0;
}

// ---------------- Журнал ----------------

namespace RecLog {
namespace {
QMutex g_m;
QString g_file;
bool g_console = false;
} // namespace

void init(const QString &dir, bool console)
{
    QMutexLocker l(&g_m);
    QDir().mkpath(dir);
    g_file = dir + "/recorder.log";
    g_console = console;
}

void write(const QString &line)
{
    const QString text = QDateTime::currentDateTime().toString("yyyy-MM-dd HH:mm:ss ") + line;
    QMutexLocker l(&g_m);
    if (g_console) {
        std::fputs(text.toLocal8Bit().constData(), stderr);
        std::fputc('\n', stderr);
    }
    if (g_file.isEmpty())
        return;
    if (QFileInfo(g_file).size() > 2 * 1024 * 1024) {
        QFile::remove(g_file + ".1");
        QFile::rename(g_file, g_file + ".1");
    }
    QFile f(g_file);
    if (f.open(QIODevice::Append | QIODevice::Text)) {
        f.write(text.toUtf8());
        f.write("\n");
    }
}
} // namespace RecLog

QString recorderDataDir()
{
    const QString env = qEnvironmentVariable("DNOCAM_RECORDER_DIR");
    if (!env.isEmpty())
        return QDir::cleanPath(QDir::fromNativeSeparators(env));
#ifdef Q_OS_WIN
    QString pd = qEnvironmentVariable("ProgramData");
    if (pd.isEmpty())
        pd = "C:/ProgramData";
    return QDir::cleanPath(QDir::fromNativeSeparators(pd)) + "/DNO.CAM Viewer/Recorder";
#else
    return "/var/lib/dnocam-recorder";
#endif
}

QString defaultRecordsDir()
{
#ifdef Q_OS_WIN
    if (qEnvironmentVariableIsEmpty("DNOCAM_RECORDER_DIR")) {
        QString pd = qEnvironmentVariable("ProgramData");
        if (pd.isEmpty())
            pd = "C:/ProgramData";
        return QDir::cleanPath(QDir::fromNativeSeparators(pd)) + "/DNO.CAM Viewer/Records";
    }
#endif
    return recorderDataDir() + "/records";
}
