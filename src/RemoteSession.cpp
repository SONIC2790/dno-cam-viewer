#include "RemoteSession.h"
#include <QCryptographicHash>
#include <QDeadlineTimer>
#include <QThreadPool>
#include <QPointer>
#include <QCoreApplication>
#include <QJsonDocument>
#include <QTcpSocket>
#include <memory>
#ifdef _WIN32
#define SECURITY_WIN32
#include <windows.h>
#include <wincrypt.h>
#include <schannel.h>
#include <security.h>
#include <sspi.h>
#ifndef SP_PROT_TLS1_2_CLIENT
#define SP_PROT_TLS1_2_CLIENT 0x00000800
#endif
#else
#include <QSslSocket>
#include <QSslCertificate>
#endif

namespace {
// Одно соединение на запрос. До сверки отпечатка не отправляем даже заголовки.
// Выполняется только в рабочем потоке. Перенаправления не поддерживаем.
class Connection {
public:
    const std::atomic<bool> *stop = nullptr;
    RemoteSession::Reply reply;
    QByteArray plain;
    int chunk = 0;
    bool separator = false;
    QDeadlineTimer deadline{10000};
#ifdef _WIN32
    QTcpSocket socket;
    CredHandle cred{};
    CtxtHandle ctx{};
    bool acquired = false, started = false;
    SecPkgContext_StreamSizes sizes{};
    QByteArray wire;
    ~Connection()
    {
        if (started) DeleteSecurityContext(&ctx);
        if (acquired) FreeCredentialsHandle(&cred);
    }
#else
    QSslSocket socket;
#endif
    bool receive(QByteArray &dst)
    {
        while (!socket.bytesAvailable()) {
            if ((stop && *stop) || deadline.hasExpired() || socket.state() != QAbstractSocket::ConnectedState)
                return false;
            if (!socket.waitForReadyRead(200) && socket.error() != QAbstractSocket::SocketTimeoutError)
                return false;
        }
        dst += socket.read(65536);
        return true;
    }

#ifdef _WIN32
    bool handshake(const QString &host, int port)
    {
        socket.connectToHost(host, port);
        if (!socket.waitForConnected(7000)) return false;
        SCHANNEL_CRED sc{};
        sc.dwVersion = SCHANNEL_CRED_VERSION;
        sc.grbitEnabledProtocols = SP_PROT_TLS1_2_CLIENT;
        sc.dwFlags = SCH_CRED_MANUAL_CRED_VALIDATION | SCH_CRED_NO_DEFAULT_CREDS;
        if (AcquireCredentialsHandleW(nullptr, const_cast<wchar_t *>(UNISP_NAME_W), SECPKG_CRED_OUTBOUND,
                                      nullptr, &sc, nullptr, nullptr, &cred, nullptr) != SEC_E_OK) return false;
        acquired = true;
        auto name = host.toStdWString();
        for (;;) {
            SecBuffer in[2] = {{ULONG(wire.size()), SECBUFFER_TOKEN, wire.data()}, {}};
            SecBuffer out{0, SECBUFFER_TOKEN, nullptr};
            SecBufferDesc input{SECBUFFER_VERSION, 2, in}, output{SECBUFFER_VERSION, 1, &out};
            ULONG attrs = 0;
            const ULONG flags = ISC_REQ_SEQUENCE_DETECT | ISC_REQ_REPLAY_DETECT | ISC_REQ_CONFIDENTIALITY |
                                ISC_REQ_ALLOCATE_MEMORY | ISC_REQ_STREAM | ISC_REQ_MANUAL_CRED_VALIDATION;
            auto st = InitializeSecurityContextW(&cred, started ? &ctx : nullptr, name.data(), flags, 0,
                        SECURITY_NATIVE_DREP, started ? &input : nullptr, 0, &ctx, &output, &attrs, nullptr);
            if (out.pvBuffer) {
                socket.write(static_cast<char *>(out.pvBuffer), out.cbBuffer);
                FreeContextBuffer(out.pvBuffer);
                socket.flush();
            }
            if (st == SEC_E_INCOMPLETE_MESSAGE) {
                if (wire.size() > 262144 || !receive(wire)) return false;
                continue;
            }
            if (st != SEC_E_OK && st != SEC_I_CONTINUE_NEEDED) return false;
            started = true;
            wire = in[1].BufferType == SECBUFFER_EXTRA ? wire.right(int(in[1].cbBuffer)) : QByteArray();
            if (st == SEC_E_OK) break;
            if (wire.isEmpty() && !receive(wire)) return false;
        }
        PCCERT_CONTEXT cert = nullptr;
        if (QueryContextAttributesW(&ctx, SECPKG_ATTR_STREAM_SIZES, &sizes) != SEC_E_OK ||
            QueryContextAttributesW(&ctx, SECPKG_ATTR_REMOTE_CERT_CONTEXT, &cert) != SEC_E_OK) return false;
        QByteArray der(reinterpret_cast<const char *>(cert->pbCertEncoded), int(cert->cbCertEncoded));
        CertFreeCertificateContext(cert);
        reply.fingerprint = QCryptographicHash::hash(der, QCryptographicHash::Sha256).toHex(':').toUpper();
        return true;
    }

    bool sendRequest(const QByteArray &data)
    {
        if (ULONG(data.size()) > sizes.cbMaximumMessage) {
            if (!sizes.cbMaximumMessage) return false;
            for (int offset = 0; offset < data.size(); offset += int(sizes.cbMaximumMessage))
                if (!sendRequest(data.mid(offset, int(sizes.cbMaximumMessage)))) return false;
            return true;
        }
        QByteArray msg(sizes.cbHeader, 0);
        msg += data;
        msg.resize(msg.size() + sizes.cbTrailer);
        SecBuffer b[4] = {{sizes.cbHeader, SECBUFFER_STREAM_HEADER, msg.data()},
                          {ULONG(data.size()), SECBUFFER_DATA, msg.data() + sizes.cbHeader},
                          {sizes.cbTrailer, SECBUFFER_STREAM_TRAILER, msg.data() + sizes.cbHeader + data.size()}, {}};
        SecBufferDesc d{SECBUFFER_VERSION, 4, b};
        if (EncryptMessage(&ctx, 0, &d, 0) != SEC_E_OK) return false;
        socket.write(msg.constData(), b[0].cbBuffer + b[1].cbBuffer + b[2].cbBuffer);
        socket.flush();
        return true;
    }

    bool more()
    {
        for (;;) {
            if (wire.isEmpty() && !receive(wire)) return false;
            SecBuffer b[4] = {{ULONG(wire.size()), SECBUFFER_DATA, wire.data()}, {}, {}, {}};
            SecBufferDesc d{SECBUFFER_VERSION, 4, b};
            auto st = DecryptMessage(&ctx, &d, 0, nullptr);
            if (st == SEC_E_INCOMPLETE_MESSAGE) {
                if (wire.size() > 131072 || !receive(wire)) return false;
                continue;
            }
            if (st != SEC_E_OK) return false;
            int extra = 0;
            for (auto &v : b) {
                if (v.BufferType == SECBUFFER_DATA) plain.append(static_cast<char *>(v.pvBuffer), int(v.cbBuffer));
                if (v.BufferType == SECBUFFER_EXTRA) extra = int(v.cbBuffer);
            }
            wire = wire.right(extra);
            return true;
        }
    }
#else
    bool handshake(const QString &host, int port)
    {
        // Как и на Windows, доверие устанавливается по SHA-256 конкретного сертификата.
        socket.setPeerVerifyMode(QSslSocket::QueryPeer);
        socket.connectToHostEncrypted(host, port);
        if (!socket.waitForEncrypted(9000) || socket.peerCertificate().isNull()) return false;
        reply.fingerprint = socket.peerCertificate().digest(QCryptographicHash::Sha256).toHex(':').toUpper();
        return true;
    }
    bool sendRequest(const QByteArray &data) { return socket.write(data) == data.size(); }
    bool more() { return receive(plain); }
#endif
    bool ensure(int count)
    {
        while (plain.size() < count)
            if (!more()) return false;
        return true;
    }
    bool open(const RemoteSession &session, const QByteArray &path, const QByteArray &body)
    {
        reply.error = QObject::tr("Не удалось подключиться. Проверьте адрес, порт и HTTPS на сервере.");
        socket.setReadBufferSize(512 * 1024);
        if (!handshake(session.address.host(), session.address.port(8088))) return false;
        if (reply.fingerprint.isEmpty() || reply.fingerprint != session.fingerprint) {
            reply.error = QObject::tr("Сертификат сервера не подтверждён");
            return false;
        }
        QByteArray h = (body.isEmpty() ? "GET " : "POST ") + path + " HTTP/1.1\r\nHost: " +
                       session.address.authority(QUrl::FullyEncoded).toLatin1() + "\r\nConnection: close\r\n";
        if (!session.cookie.isEmpty()) h += "Cookie: " + session.cookie + "\r\n";
        if (!body.isEmpty()) h += "Content-Type: application/json\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\n";
        deadline = QDeadlineTimer(45000);
        if (!sendRequest(h + "\r\n" + body)) return false;
        int end;
        while ((end = plain.indexOf("\r\n\r\n")) < 0)
            if (plain.size() > 32768 || !more()) return false;
        const auto lines = plain.left(end).split('\n');
        plain.remove(0, end + 4);
        reply.code = lines.first().split(' ').value(1).toInt();
        int length = -1;
        bool chunked = false;
        for (auto line : lines) {
            const auto key = line.left(line.indexOf(':')).toLower();
            const auto value = line.mid(line.indexOf(':') + 1).trimmed();
            if (key == "content-length") length = value.toInt();
            if (key == "transfer-encoding") chunked = value.toLower() == "chunked";
            if (key == "set-cookie" && value.startsWith("dno_session=") && !value.contains('\r'))
                reply.cookie = value.split(';').first();
        }
        reply.error = QObject::tr("Ошибка ответа сервера (HTTP %1)").arg(reply.code);
        if (stop && reply.code == 200 && chunked) {
            reply.error.clear();
            return true;
        }
        if (length <= 0 || length > 16 * 1024 * 1024 || !ensure(length)) return false;
        const auto doc = QJsonDocument::fromJson(plain.left(length));
        if (!doc.isObject()) return false;
        reply.data = doc.object();
        if (reply.code == 200 && !stop) reply.error.clear();
        const auto error = reply.data["error"].toString();
        if (!error.isEmpty()) reply.error = error;
        return reply.error.isEmpty();
    }

    int read(uint8_t *dst, int size)
    {
        deadline = QDeadlineTimer(18000);
        if (*stop) return -1;
        if (!chunk) {
            if (separator) {
                if (!ensure(2) || !plain.startsWith("\r\n")) return -1;
                plain.remove(0, 2);
            }
            int pos;
            while ((pos = plain.indexOf("\r\n")) < 0)
                if (plain.size() > 16 || !more()) return -1;
            bool ok;
            chunk = plain.left(pos).toInt(&ok, 16);
            if (!ok || chunk <= 0) return -1;
            plain.remove(0, pos + 2);
            separator = true;
        }
        if (!ensure(1)) return -1;
        const int n = qMin(size, qMin(chunk, plain.size()));
        memcpy(dst, plain.constData(), n);
        plain.remove(0, n);
        chunk -= n;
        return n;
    }
};
}

RemoteSession::Reply RemoteSession::request(const QByteArray &path, const QByteArray &body) const
{
    Connection c;
    c.open(*this, path, body);
    return c.reply;
}

RemoteSession::Reader RemoteSession::video(const QByteArray &path, const std::atomic<bool> &stop, QString &error) const
{
    auto c = std::make_shared<Connection>();
    c->stop = &stop;
    if (!c->open(*this, path + "&native=1", {})) {
        error = c->reply.error;
        return {};
    }
    return [c](uint8_t *dst, int size) { return c->read(dst, size); };
}


void RemoteSession::fetch(QObject *owner, QByteArray path, std::function<void(Reply)> callback, QByteArray body) const
{
    QPointer<QObject> guard(owner);
    QThreadPool::globalInstance()->start([s = *this, guard, path, body, callback] {
        auto result = s.request(path, body);
        QMetaObject::invokeMethod(qApp, [guard, result, callback] {
            if (guard) callback(result);
        });
    });
}

void RemoteSession::readChannels()
{
    live.clear();
    archive.clear();
    channels.clear();
    recording.clear();
    for (auto v : tree["devices"].toArray()) {
        auto device = v.toObject();
        for (auto item : device["channels"].toArray()) {
            auto c = item.toObject();
            auto id = c["id"].toString();
            if (id.isEmpty()) continue;
            channels[id] = c;
            if (c["live"].toBool()) live.insert(id);
            if (c["arch"].toBool()) archive.insert(id);
            if (c["recording"].toBool()) recording.insert(id);
        }
    }
}
