#include "Model.h"
#include "StreamLog.h"

extern "C" {
#include <libavutil/log.h>
}

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QHash>
#include <QRegularExpression>
#include <QStandardPaths>

#include <cstdarg>
#include <cstdio>
#include <mutex>

namespace {

std::mutex g_m;
QString g_path;
QFile g_file;
QHash<QString, QPair<qint64, int>> g_recent; // сообщение без чисел → (когда последний раз, сколько пропущено)
constexpr qint64 kMaxSize = 5 * 1024 * 1024;

void writeLocked(const QString &line)
{
    if (!g_file.isOpen())
        return;
    if (g_file.size() > kMaxSize) {
        g_file.close();
        QFile::remove(g_path + ".1");
        QFile::rename(g_path, g_path + ".1");
        g_file.setFileName(g_path);
        if (!g_file.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text))
            return;
    }
    g_file.write((QDateTime::currentDateTime().toString("yyyy-MM-dd HH:mm:ss.zzz ") + line + "\n").toUtf8());
    g_file.flush();
}

// Пароли в адресах (rtsp://user:pass@…, password=…) и заголовки авторизации HTTP/RTSP (подробный журнал FFmpeg
// печатает запросы целиком; Basic — это логин и пароль в base64) — скрываем
QString mask(QString s)
{
    static const QRegularExpression userinfo("(://[^:/@\\s]+):[^@\\s]+@");
    static const QRegularExpression pwd("(password=)[^&\\s]+", QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression auth("((?:Proxy-)?Authorization:)[^\\r\\n]*", QRegularExpression::CaseInsensitiveOption);
    s.replace(userinfo, "\\1:***@");
    s.replace(pwd, "\\1***");
    s.replace(auth, "\\1 ***");
    return s;
}

void ffCallback(void *avcl, int level, const char *fmt, va_list vl)
{
    if (level > av_log_get_level())
        return;
    char buf[1024];
    int prefix = 1;
    av_log_format_line2(avcl, level, fmt, vl, buf, sizeof(buf), &prefix);
    QString line = QString::fromUtf8(buf).trimmed();
    if (line.isEmpty())
        return;
    line = mask(line);
    // Одинаковые сообщения (без учёта чисел) — не чаще раза в 10 с, с подсчётом пропущенных
    static const QRegularExpression digits("\\d+");
    QString key = line;
    key.replace(digits, "#");
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    std::lock_guard<std::mutex> lk(g_m);
    auto it = g_recent.find(key);
    if (it != g_recent.end() && now - it->first < 10000) {
        ++it->second;
        return;
    }
    const int skipped = it != g_recent.end() ? it->second : 0;
    g_recent[key] = {now, 0};
    if (g_recent.size() > 2000)
        g_recent.clear();
    writeLocked(QString("[ffmpeg] %1%2").arg(line, skipped ? QString("  (ещё таких: %1)").arg(skipped) : QString()));
}

} // namespace

namespace StreamLog {

void init(bool verbose)
{
    {
        std::lock_guard<std::mutex> lk(g_m);
        const QString dir = configDir();
        QDir().mkpath(dir);
        g_path = dir + "/streams.log";
        g_file.setFileName(g_path);
        g_file.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text);
        writeLocked("===== запуск программы =====");
    }
    // Предупреждения FFmpeg (потеря/опоздание пакетов RTP, ошибки декодирования) — в журнал, не в консоль
    av_log_set_level(verbose ? AV_LOG_VERBOSE : AV_LOG_WARNING);
    av_log_set_callback(ffCallback);
}

void write(const QString &line)
{
    std::lock_guard<std::mutex> lk(g_m);
    writeLocked(mask(line));
}

QString path() { return g_path; }

} // namespace StreamLog
