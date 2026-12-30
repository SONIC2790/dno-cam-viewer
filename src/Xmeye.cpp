#include "Xmeye.h"

extern "C" {
#include <libavutil/error.h>
#include <libavutil/time.h>
}

#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QObject>
#include <QSet>
#include <QUrl>
#include <QUrlQuery>

#include <chrono>
#include <cstring>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
using socklen_t = int;
#define CLOSESOCK closesocket
#else
#include <fcntl.h>
#include <netdb.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#define CLOSESOCK ::close
#endif

namespace Xmeye {

namespace {

constexpr uint16_t kLogin = 1000, kKeepAlive = 1006, kSystemInfo = 1020, kChannelTitle = 1048;
constexpr uint16_t kPlayBack = 1420, kPlayBackClaim = 1424, kPlayBackData = 1426, kFileQuery = 1440;
const char kTimeFmt[] = "yyyy-MM-dd HH:mm:ss";

bool okRet(const QJsonObject &o)
{
    const int r = o.value("Ret").toInt(-1);
    return r == 100 || r == 150 || r == 515;
}

QString retText(int ret)
{
    switch (ret) {
    case 203: return QObject::tr("XMeye: неверный пароль");
    case 205: return QObject::tr("XMeye: пользователь заблокирован (много неверных попыток)");
    case 206: return QObject::tr("XMeye: пользователь не найден");
    case 207: return QObject::tr("XMeye: пользователь уже вошёл с другого места");
    case 101: return QObject::tr("XMeye: нет ответа");
    default: return QObject::tr("XMeye: ошибка %1").arg(ret);
    }
}

void putU32(char *p, uint32_t v)
{
    for (int i = 0; i < 4; ++i)
        p[i] = char((v >> (8 * i)) & 0xFF);
}
uint32_t getU32(const char *p)
{
    return uint32_t(uint8_t(p[0])) | uint32_t(uint8_t(p[1])) << 8 | uint32_t(uint8_t(p[2])) << 16 |
           uint32_t(uint8_t(p[3])) << 24;
}
uint16_t getU16(const char *p) { return uint16_t(uint8_t(p[0]) | uint8_t(p[1]) << 8); }

} // namespace

// ---------------- Соединение DVRIP ----------------

class Connection {
public:
    ~Connection() { close(); }

    bool open(const QString &host, int port, int timeoutMs, const std::atomic<bool> *stop, QString *err)
    {
        addrinfo hints{}, *res = nullptr;
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        if (getaddrinfo(host.toUtf8().constData(), QByteArray::number(port).constData(), &hints, &res) != 0 || !res) {
            *err = QObject::tr("XMeye: адрес %1 не найден").arg(host);
            return false;
        }
        fd_ = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
        if (!valid()) {
            freeaddrinfo(res);
            *err = QObject::tr("XMeye: ошибка сокета");
            return false;
        }
        setBlocking(false);
        ::connect(fd_, res->ai_addr, socklen_t(res->ai_addrlen));
        freeaddrinfo(res);
        // Ожидание подключения частями — чтобы реагировать на остановку
        bool connected = false;
        for (int waited = 0; waited < timeoutMs && !(stop && stop->load()); waited += 200) {
            fd_set w;
            FD_ZERO(&w);
            FD_SET(fd_, &w);
            timeval tv{0, 200000};
            if (select(int(fd_) + 1, nullptr, &w, nullptr, &tv) > 0) {
                int e = 0;
                socklen_t l = sizeof(e);
                getsockopt(fd_, SOL_SOCKET, SO_ERROR, reinterpret_cast<char *>(&e), &l);
                connected = e == 0;
                break;
            }
        }
        setBlocking(true);
        if (!connected) {
            close();
            *err = QObject::tr("XMeye: нет подключения к %1:%2 (порт DVRIP закрыт или устройство недоступно)").arg(host).arg(port);
            return false;
        }
        return true;
    }

    void close()
    {
        if (valid())
            CLOSESOCK(fd_);
#ifdef _WIN32
        fd_ = INVALID_SOCKET;
#else
        fd_ = -1;
#endif
    }
    bool valid() const
    {
#ifdef _WIN32
        return fd_ != INVALID_SOCKET;
#else
        return fd_ >= 0;
#endif
    }

    bool send(uint16_t msgid, const QByteArray &body)
    {
        std::lock_guard<std::mutex> lk(sendM_);
        if (!valid())
            return false;
        QByteArray pkt(20, '\0');
        pkt[0] = char(0xFF);
        putU32(pkt.data() + 4, session_);
        putU32(pkt.data() + 8, seq_++);
        pkt[14] = char(msgid & 0xFF);
        pkt[15] = char(msgid >> 8);
        const QByteArray data = body + QByteArray("\x0a\x00", 2);
        putU32(pkt.data() + 16, uint32_t(data.size()));
        pkt += data;
        int sent = 0;
        while (sent < pkt.size()) {
            const int n = int(::send(fd_, pkt.constData() + sent, pkt.size() - sent, 0));
            if (n <= 0)
                return false;
            sent += n;
        }
        return true;
    }

    // Пакет целиком; 0 — тайм-аут/остановка, -1 — разрыв
    int recv(uint16_t *msgid, QByteArray *payload, int timeoutMs, const std::atomic<bool> *stop)
    {
        char hdr[20];
        const int r = recvExact(hdr, 20, timeoutMs, stop);
        if (r <= 0)
            return r;
        if (uint8_t(hdr[0]) != 0xFF)
            return -1; // рассинхронизация потока
        *msgid = getU16(hdr + 14);
        const uint32_t len = getU32(hdr + 16);
        if (len > 16 * 1024 * 1024)
            return -1;
        payload->resize(int(len));
        if (len && recvExact(payload->data(), int(len), 15000, stop) <= 0)
            return -1;
        return 1;
    }

    QJsonObject command(uint16_t msgid, const QJsonObject &body, const std::atomic<bool> *stop, int timeoutMs = 10000)
    {
        if (!send(msgid, QJsonDocument(body).toJson(QJsonDocument::Compact)))
            return QJsonObject{{"Ret", 101}};
        // Ответ — msgid + 1; посторонние пакеты (видео, уведомления) пропускаем
        const int64_t until = av_gettime_relative() + int64_t(timeoutMs) * 1000;
        while (av_gettime_relative() < until) {
            uint16_t id = 0;
            QByteArray p;
            const int r = recv(&id, &p, 1000, stop);
            if (r < 0 || (stop && stop->load()))
                break;
            if (r == 0 || id != msgid + 1)
                continue;
            return parse(p);
        }
        return QJsonObject{{"Ret", 101}};
    }

    static QJsonObject parse(QByteArray p)
    {
        while (!p.isEmpty() && (p.endsWith('\0') || p.endsWith('\n')))
            p.chop(1);
        return QJsonDocument::fromJson(p).object();
    }

    QString sid() const { return QString("0x%1").arg(session_, 8, 16, QChar('0')).toUpper().replace("0X", "0x"); }

    bool login(const QString &user, const QString &password, const std::atomic<bool> *stop, QString *err, QJsonObject *reply)
    {
        const QJsonObject r = command(kLogin,
                                      QJsonObject{{"EncryptType", "MD5"},
                                                  {"LoginType", "DVRIP-Web"},
                                                  {"PassWord", sofiaHash(password)},
                                                  {"UserName", user}},
                                      stop);
        if (!okRet(r)) {
            *err = retText(r.value("Ret").toInt(101));
            return false;
        }
        bool ok = false;
        session_ = r.value("SessionID").toString().toUInt(&ok, 16);
        aliveSec_ = std::max(5, r.value("AliveInterval").toInt(20));
        if (reply)
            *reply = r;
        return true;
    }

    void keepAlive() { send(kKeepAlive, QJsonDocument(QJsonObject{{"Name", "KeepAlive"}, {"SessionID", sid()}}).toJson(QJsonDocument::Compact)); }
    int aliveSec() const { return aliveSec_; }

private:
    void setBlocking(bool on)
    {
#ifdef _WIN32
        u_long nb = on ? 0 : 1;
        ioctlsocket(fd_, FIONBIO, &nb);
#else
        const int f = fcntl(fd_, F_GETFL, 0);
        fcntl(fd_, F_SETFL, on ? (f & ~O_NONBLOCK) : (f | O_NONBLOCK));
#endif
    }

    int recvExact(char *buf, int n, int timeoutMs, const std::atomic<bool> *stop)
    {
        int got = 0;
        int waited = 0;
        while (got < n) {
            if (stop && stop->load())
                return 0;
            fd_set rd;
            FD_ZERO(&rd);
            FD_SET(fd_, &rd);
            timeval tv{0, 200000};
            const int s = select(int(fd_) + 1, &rd, nullptr, nullptr, &tv);
            if (s < 0)
                return -1;
            if (s == 0) {
                waited += 200;
                if (waited >= timeoutMs)
                    return got == 0 ? 0 : -1; // посреди пакета — разрыв
                continue;
            }
            const int r = int(::recv(fd_, buf + got, n - got, 0));
            if (r <= 0)
                return -1;
            got += r;
            waited = 0;
        }
        return 1;
    }

#ifdef _WIN32
    SOCKET fd_ = INVALID_SOCKET;
#else
    int fd_ = -1;
#endif
    uint32_t session_ = 0, seq_ = 0;
    int aliveSec_ = 20;
    std::mutex sendM_;
};

// ---------------- Общее ----------------

QString sofiaHash(const QString &password)
{
    const QByteArray md5 = QCryptographicHash::hash(password.toUtf8(), QCryptographicHash::Md5);
    static const char chars[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    QString out;
    for (int i = 0; i + 1 < md5.size(); i += 2)
        out += QChar(chars[(uint8_t(md5[i]) + uint8_t(md5[i + 1])) % 62]);
    return out;
}

bool isPseudo(const QString &url) { return url.startsWith("xmeye://"); }

QString archiveUrl(const DeviceInfo &d, int channel, const QDateTime &from, const QDateTime &to)
{
    QUrl u;
    u.setScheme("xmeye");
    u.setHost(d.host);
    u.setPort(d.port > 0 ? d.port : kPort);
    u.setUserName(d.user);
    u.setPassword(d.password);
    u.setPath(QString("/archive/%1").arg(channel));
    QUrlQuery q;
    q.addQueryItem("from", QString::number(from.toSecsSinceEpoch()));
    q.addQueryItem("to", QString::number(to.toSecsSinceEpoch()));
    if (d.channels > 1 || channel > 1)
        q.addQueryItem("byname", "1");
    u.setQuery(q);
    return u.toString(QUrl::FullyEncoded);
}

Info probe(const QString &host, int port, const QString &user, const QString &password)
{
    Info info;
    Connection c;
    QJsonObject lr;
    if (!c.open(host, port, 6000, nullptr, &info.error) || !c.login(user, password, nullptr, &info.error, &lr))
        return info;
    info.deviceType = lr.value("DeviceType ").toString(lr.value("DeviceType").toString());
    info.channels = lr.value("ChannelNum").toInt();
    const QJsonObject si = c.command(kSystemInfo, QJsonObject{{"Name", "SystemInfo"}, {"SessionID", c.sid()}}, nullptr)
                               .value("SystemInfo").toObject();
    info.hardware = si.value("HardWare").toString();
    info.model = si.value("DeviceModel").toString(info.hardware);
    info.serial = si.value("SerialNo").toString();
    info.firmware = si.value("SoftWareVersion").toString();
    const int sum = si.value("VideoInChannel").toInt() + si.value("DigChannel").toInt();
    if (info.channels <= 0)
        info.channels = sum;
    const QJsonArray titles =
        c.command(kChannelTitle, QJsonObject{{"Name", "ChannelTitle"}, {"SessionID", c.sid()}}, nullptr).value("ChannelTitle").toArray();
    for (const auto &t : titles)
        info.channelNames << t.toString();
    if (info.channels <= 0)
        info.channels = std::max(1, int(info.channelNames.size()));
    info.ok = true;
    return info;
}

static QJsonArray queryFiles(Connection &c, int channel, const QString &begin, const QString &end,
                             const std::atomic<bool> *stop)
{
    const QJsonObject result = c.command(kFileQuery,
        QJsonObject{{"Name", "OPFileQuery"}, {"SessionID", c.sid()},
                    {"OPFileQuery", QJsonObject{{"BeginTime", begin}, {"EndTime", end}, {"Channel", channel - 1},
                                                {"DriverTypeMask", "0x0000FFFF"}, {"Event", "*"},
                                                {"StreamType", "0x00000000"}, {"Type", "h264"}}}}, stop);
    return okRet(result) ? result.value("OPFileQuery").toArray() : QJsonArray();
}

QVector<Recording> recordedDay(const DeviceInfo &d, int channel, const QDate &day, QString *error,
                               const std::atomic<bool> *stop, const QDate &lastDay)
{
    QVector<Recording> out;
    Connection c;
    if (!c.open(d.host, d.port > 0 ? d.port : kPort, 6000, stop, error) || !c.login(d.user, d.password, stop, error, nullptr))
        return out;
    const bool calendar = lastDay.isValid() && lastDay > day;
    const QString end = QDateTime(calendar ? lastDay : day, QTime(23, 59, 59)).toString(kTimeFmt);
    QString begin = QDateTime(day, QTime(0, 0)).toString(kTimeFmt);
    QSet<QString> seen;
    for (int round = 0; round < 40 && !(stop && stop->load()); ++round) {
        const QJsonArray files = queryFiles(c, channel, begin, end, stop);
        int added = 0;
        for (const auto &v : files) {
            const QJsonObject f = v.toObject();
            const QString file = f.value("FileName").toString();
            const QString key = file + f.value("BeginTime").toString();
            if (seen.contains(key))
                continue;
            seen.insert(key);
            const QDateTime a = QDateTime::fromString(f.value("BeginTime").toString(), kTimeFmt);
            const QDateTime b = QDateTime::fromString(f.value("EndTime").toString(), kTimeFmt);
            if (a.isValid() && b.isValid() && b > a) {
                const auto kind = file.contains("[A]", Qt::CaseInsensitive) ? Recording::Alarm
                                : file.contains("[M]", Qt::CaseInsensitive) ? Recording::Motion
                                                                           : Recording::Continuous;
                out.push_back({a, b, kind});
                ++added;
            }
        }
        if (files.size() < 64 || added == 0)
            break;
        begin = files.last().toObject().value("BeginTime").toString(); // следующая страница
        if (calendar) {
            const auto next = QDateTime::fromString(begin, kTimeFmt).date().addDays(1);
            if (!next.isValid() || next > lastDay)
                break;
            begin = QDateTime(next, QTime(0, 0)).toString(kTimeFmt);
        }
    }
    return out;
}

// ---------------- Воспроизведение ----------------

Playback::Playback() = default;

Playback::~Playback()
{
    quit_ = true;
    cv_.notify_all();
    if (thread_.joinable())
        thread_.join();
    if (conn_ && !claim_.isEmpty()) {
        QJsonObject stopCmd = claim_;
        QJsonObject pb = stopCmd.value("OPPlayBack").toObject();
        pb.insert("Action", download_ ? "DownloadStop" : "Stop");
        stopCmd.insert("OPPlayBack", pb);
        conn_->send(kPlayBack, QJsonDocument(stopCmd).toJson(QJsonDocument::Compact));
    }
}

bool Playback::start(const QString &pseudoUrl, const std::atomic<bool> *stop, QString *error)
{
    stopFlag = stop;
    const QUrl u(pseudoUrl);
    const QUrlQuery q(u);
    const int channel = u.path().section('/', -1).toInt();
    const QDateTime from = QDateTime::fromSecsSinceEpoch(q.queryItemValue("from").toLongLong());
    const QDateTime to = QDateTime::fromSecsSinceEpoch(q.queryItemValue("to").toLongLong());
    conn_ = std::make_unique<Connection>();
    if (!conn_->open(u.host(), u.port(kPort), 6000, stop, error) ||
        !conn_->login(u.userName(QUrl::FullyDecoded), u.password(QUrl::FullyDecoded), stop, error, nullptr))
        return false;
    auto request = [&](const QString &action, const QString &mode, const QString &file) {
        QJsonObject param{{"Channel", channel - 1}, {"PlayMode", mode}, {"FileName", file},
                          {"StreamType", 0}, {"Stream_Type", 0}, {"Value", 0}, {"TransMode", "TCP"}};
        return QJsonObject{{"Name", "OPPlayBack"},
                           {"SessionID", conn_->sid()},
                           {"OPPlayBack", QJsonObject{{"Action", action},
                                                      {"Parameter", param},
                                                      {"StartTime", from.toString(kTimeFmt)},
                                                      {"EndTime", to.toString(kTimeFmt)}}}};
    };
    // На части многоканальных XMeye режим ByTime игнорирует канал и всегда открывает первый.
    QString mode = "ByTime", file;
    QJsonObject r;
    if (q.queryItemValue("byname") != "1" && channel == 1)
        r = conn_->command(kPlayBackClaim, request("Claim", mode, file), stop);
    if (!okRet(r)) {
        const auto findFile = [&](const QDateTime &begin) {
            const auto files = queryFiles(*conn_, channel, begin.toString(kTimeFmt),
                                          from.addSecs(1).toString(kTimeFmt), stop);
            QDateTime latestEnd;
            for (const auto &v : files) {
                const auto entry = v.toObject();
                const auto start = QDateTime::fromString(entry.value("BeginTime").toString(), kTimeFmt);
                const auto end = QDateTime::fromString(entry.value("EndTime").toString(), kTimeFmt);
                const QString name = entry.value("FileName").toString();
                if (!name.isEmpty() && start.isValid() && start <= from && end > from && (!latestEnd.isValid() || end > latestEnd)) {
                    file = name;
                    verifyFileStart_ = start != from;
                    latestEnd = end;
                }
            }
        };
        findFile(from);
        if (file.isEmpty() && !(stop && stop->load())) {
            // Некоторые прошивки фильтруют по началу файла и пропускают запись, начавшуюся раньше запроса.
            findFile(from.addSecs(-3600));
        }
        if (file.isEmpty()) {
            *error = QObject::tr("XMeye: нет записи с этого момента");
            return false;
        }
        mode = "ByName";
        r = conn_->command(kPlayBackClaim, request("Claim", mode, file), stop);
        if (!okRet(r)) {
            *error = QObject::tr("XMeye: устройство отказало в воспроизведении (%1)").arg(r.value("Ret").toInt());
            return false;
        }
    }
    download_ = q.queryItemValue("download") == "1";
    downloadFrom_ = from;
    claim_ = request("Claim", mode, file);
    if (!conn_->send(kPlayBack, QJsonDocument(request(download_ ? "DownloadStart" : "Start", mode, file)).toJson(QJsonDocument::Compact))) {
        *error = QObject::tr("XMeye: обрыв связи");
        return false;
    }
    thread_ = std::thread([this] { loop(); });
    return true;
}

void Playback::loop()
{
    int64_t lastAlive = av_gettime_relative();
    int64_t lastData = lastAlive;
    while (!quit_.load()) {
        uint16_t id = 0;
        QByteArray p;
        const int r = conn_->recv(&id, &p, 500, &quit_);
        const int64_t now = av_gettime_relative();
        if (now - lastAlive > int64_t(conn_->aliveSec()) * 1000000) {
            conn_->keepAlive();
            lastAlive = now;
        }
        if (r < 0)
            break;
        if (r == 0) {
            if (now - lastData > 20000000)
                break; // 20 с без данных — конец
            continue;
        }
        lastData = now;
        if (id == kPlayBackData) {
            if (p.isEmpty())
                break; // конец записи
            feed(p.constData(), p.size());
        } else if (p.startsWith('{')) {
            const QJsonObject o = Connection::parse(p);
            if (o.contains("Ret") && !okRet(o) && id == kPlayBack + 1)
                break; // отказ в воспроизведении
        } else if (!p.isEmpty()) {
            feed(p.constData(), p.size()); // некоторые прошивки шлют видео с другим кодом
        }
    }
    std::lock_guard<std::mutex> lk(m_);
    ended_ = true;
    cv_.notify_all();
}

void Playback::feed(const char *data, int n)
{
    pending_.append(data, n);
    int pos = 0;
    QByteArray video;
    bool header = false;
    while (pos < pending_.size()) {
        if (need_ > 0) {
            const int take = int(std::min<int64_t>(need_, pending_.size() - pos));
            if (videoFrame_)
                video.append(pending_.constData() + pos, take);
            pos += take;
            need_ -= take;
            continue;
        }
        // Заголовок кадра: 00 00 01 FC|FD|FA|F9|FE
        if (pending_.size() - pos < 8)
            break;
        const uint8_t *b = reinterpret_cast<const uint8_t *>(pending_.constData() + pos);
        if (!(b[0] == 0 && b[1] == 0 && b[2] == 1 && (b[3] == 0xFC || b[3] == 0xFD || b[3] == 0xFA || b[3] == 0xF9 || b[3] == 0xFE))) {
            ++pos; // мусор (ответ JSON в начале и т. п.) — ищем следующий заголовок
            continue;
        }
        if (b[3] == 0xFC || b[3] == 0xFE) {
            if (pending_.size() - pos < 16)
                break;
            need_ = getU32(reinterpret_cast<const char *>(b) + 12);
            if (b[3] == 0xFC) {
                if (codec_.isEmpty()) {
                    // Часть прошивок при DownloadStart отдаёт файл с начала, игнорируя StartTime.
                    // Проверяем часы первого I-кадра до передачи данных в FFmpeg.
                    if (download_) {
                        const quint32 t = getU32(reinterpret_cast<const char *>(b) + 8);
                        const QDateTime stamp(QDate(2000 + (t >> 26), (t >> 22) & 15, (t >> 17) & 31),
                                              QTime((t >> 12) & 31, (t >> 6) & 63, t & 63));
                        if (stamp.isValid() ? qAbs(stamp.secsTo(downloadFrom_)) > 1 : verifyFileStart_) {
                            quit_ = true;
                            return;
                        }
                    }
                    std::lock_guard<std::mutex> lk(m_);
                    codec_ = b[4] == 3 ? "hevc" : "h264";
                    if (b[5] > 0 && b[5] <= 60)
                        fps_ = b[5];
                    header = true;
                }
                videoFrame_ = true;
            } else {
                videoFrame_ = false; // снимок JPEG
            }
            pos += 16;
        } else if (b[3] == 0xFD) {
            need_ = getU32(reinterpret_cast<const char *>(b) + 4);
            videoFrame_ = !codec_.isEmpty(); // до первого ключевого кадра P-кадры не нужны
            pos += 8;
        } else { // FA — звук, F9 — служебные данные
            need_ = getU16(reinterpret_cast<const char *>(b) + 6);
            videoFrame_ = false;
            pos += 8;
        }
        if (need_ > 8 * 1024 * 1024) { // испорченный заголовок
            need_ = 0;
            videoFrame_ = false;
        }
    }
    pending_.remove(0, pos);
    if (!video.isEmpty() || header) {
        std::unique_lock<std::mutex> lk(m_);
        // При быстрой выгрузке сдерживаем чтение TCP, не выбрасывая кадры.
        if (download_) {
            while (es_.size() >= 4 * 1024 * 1024 && !quit_)
                cv_.wait_for(lk, std::chrono::milliseconds(100));
            if (quit_)
                return;
        }
        es_.insert(es_.end(), video.constData(), video.constData() + video.size());
        cv_.notify_all();
    }
}

bool Playback::waitHeader(int timeoutMs, const std::atomic<bool> *stop)
{
    std::unique_lock<std::mutex> lk(m_);
    for (int waited = 0; waited < timeoutMs; waited += 100) {
        if (!codec_.isEmpty())
            return true;
        if (ended_ || (stop && stop->load()))
            return false;
        cv_.wait_for(lk, std::chrono::milliseconds(100));
    }
    return !codec_.isEmpty();
}

int Playback::read(uint8_t *buf, int size, const std::atomic<bool> *stop)
{
    std::unique_lock<std::mutex> lk(m_);
    for (int waited = 0; es_.empty(); waited += 100) {
        if (ended_ || (stop && stop->load()) || waited > 20000)
            return AVERROR_EOF;
        cv_.wait_for(lk, std::chrono::milliseconds(100));
    }
    const int n = int(std::min<size_t>(size_t(size), es_.size()));
    std::copy(es_.begin(), es_.begin() + n, buf);
    es_.erase(es_.begin(), es_.begin() + n);
    if (download_)
        cv_.notify_all();
    return n;
}

int Playback::readCb(void *opaque, uint8_t *buf, int size)
{
    auto *p = static_cast<Playback *>(opaque);
    return p->read(buf, size, p->stopFlag);
}

} // namespace Xmeye
