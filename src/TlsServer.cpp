#include "TlsServer.h"
#include "Crypto.h"
#include "Model.h"
#include "StreamLog.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QFile>
#include <QHostAddress>
#include <QNetworkInterface>
#include <QPointer>
#include <QSettings>
#include <QTcpServer>
#include <QTcpSocket>

#ifdef _WIN32
#define SECURITY_WIN32
#include <windows.h>
#include <wincrypt.h>
#include <ncrypt.h>
#include <schannel.h>
#include <security.h>
#include <sspi.h>
// Старые заголовки MinGW не знают этих констант (значения — из SDK Windows)
#ifndef SP_PROT_TLS1_2_SERVER
#define SP_PROT_TLS1_2_SERVER 0x00000400
#endif
#ifndef SCH_USE_STRONG_CRYPTO
#define SCH_USE_STRONG_CRYPTO 0x00400000
#endif
#else
#include <QDir>
#include <QProcess>
#include <QSslCertificate>
#include <QSslKey>
#include <QSslSocket>
#endif

#include <algorithm>
#include <array>
#include <memory>
#include <vector>

namespace {

constexpr qint64 kClientBacklog = 8 * 1024 * 1024; // браузер не успевает — придержать данные от сервера
const wchar_t *kSubject = L"CN=DNO.CAM Viewer web";
const char *kSubjectA = "DNO.CAM Viewer web";

// Ответ на обычный http:// — переадресация на https://
void redirectPlain(QTcpSocket *s, const QByteArray &firstData, quint16 port)
{
    QByteArray host;
    QByteArray path = "/";
    const QList<QByteArray> lines = firstData.split('\n');
    const QList<QByteArray> rl = lines.value(0).trimmed().split(' ');
    if (rl.size() >= 2 && rl[1].startsWith('/'))
        path = rl[1];
    for (const QByteArray &l : lines)
        if (l.toLower().startsWith("host:"))
            host = l.mid(5).trimmed();
    if (host.isEmpty())
        host = s->localAddress().toString().toLatin1() + ":" + QByteArray::number(port);
    const QByteArray loc = "https://" + host + path;
    s->write("HTTP/1.1 301 Moved Permanently\r\nLocation: " + loc + "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
    s->disconnectFromHost();
}

QStringList localIps()
{
    QStringList out;
    for (const QHostAddress &a : QNetworkInterface::allAddresses())
        if (a.protocol() == QAbstractSocket::IPv4Protocol)
            out << a.toString();
    return out;
}

} // namespace

// ================= Настройки =================

bool TlsServer::httpsSetting() { return QSettings().value("web/https", true).toBool(); }
QString TlsServer::pfxSetting() { return QSettings().value("web/pfx").toString(); }
QString TlsServer::pfxPasswordSetting()
{
    const QString enc = QSettings().value("web/pfxPass").toString();
    return enc.isEmpty() ? QString() : Crypto::unprotectLocal(enc);
}
void TlsServer::saveHttpsSettings(bool https, const QString &pfx, const QString &pfxPassword)
{
    QSettings s;
    s.setValue("web/https", https);
    s.setValue("web/pfx", pfx);
    s.setValue("web/pfxPass", pfxPassword.isEmpty() ? QString() : Crypto::protectLocal(pfxPassword)); // пароль — только зашифрованным
}

#ifdef _WIN32
// ================= Windows: сертификат =================
namespace {

struct WinCert {
    PCCERT_CONTEXT ctx = nullptr;
    HCERTSTORE store = nullptr;
    bool selfSigned = true;
    QString error;
    ~WinCert()
    {
        if (ctx)
            CertFreeCertificateContext(ctx);
        if (store)
            CertCloseStore(store, 0);
    }
};

QByteArray encode(LPCSTR type, const void *data)
{
    BYTE *buf = nullptr;
    DWORD len = 0;
    if (!CryptEncodeObjectEx(X509_ASN_ENCODING, type, data, CRYPT_ENCODE_ALLOC_FLAG, nullptr, &buf, &len))
        return {};
    QByteArray out(reinterpret_cast<const char *>(buf), int(len));
    LocalFree(buf);
    return out;
}

// Самоподписанный сертификат: ключ RSA 2048 (CNG, хранилище ключей пользователя), имена — localhost, имя ПК,
// адреса этого компьютера. Срок 800 дней (дольше 825 не принимают iPhone), потом создаётся заново.
PCCERT_CONTEXT createSelfSigned(HCERTSTORE my, QString *err)
{
    NCRYPT_PROV_HANDLE prov = 0;
    NCRYPT_KEY_HANDLE key = 0;
    if (NCryptOpenStorageProvider(&prov, MS_KEY_STORAGE_PROVIDER, 0) != ERROR_SUCCESS) {
        *err = QObject::tr("не удалось открыть хранилище ключей Windows");
        return nullptr;
    }
    const wchar_t *container = L"DNO.CAM Viewer web TLS";
    SECURITY_STATUS st = NCryptCreatePersistedKey(prov, &key, BCRYPT_RSA_ALGORITHM, container, 0, NCRYPT_OVERWRITE_KEY_FLAG);
    if (st == ERROR_SUCCESS) {
        DWORD bits = 2048;
        NCryptSetProperty(key, NCRYPT_LENGTH_PROPERTY, reinterpret_cast<PBYTE>(&bits), sizeof(bits), 0);
        st = NCryptFinalizeKey(key, 0);
    }
    if (st != ERROR_SUCCESS) {
        if (key)
            NCryptFreeObject(key);
        NCryptFreeObject(prov);
        *err = QObject::tr("не удалось создать ключ (0x%1)").arg(quint32(st), 8, 16, QChar('0'));
        return nullptr;
    }
    // Имя субъекта
    DWORD nameLen = 0;
    CertStrToNameW(X509_ASN_ENCODING, kSubject, CERT_X500_NAME_STR, nullptr, nullptr, &nameLen, nullptr);
    std::vector<BYTE> name(nameLen);
    CertStrToNameW(X509_ASN_ENCODING, kSubject, CERT_X500_NAME_STR, nullptr, name.data(), &nameLen, nullptr);
    CERT_NAME_BLOB subject{nameLen, name.data()};

    // Альтернативные имена: localhost, имя компьютера, IP-адреса
    std::vector<CERT_ALT_NAME_ENTRY> alt;
    std::vector<std::wstring> dns;
    dns.push_back(L"localhost");
    wchar_t comp[MAX_COMPUTERNAME_LENGTH + 1];
    DWORD compLen = MAX_COMPUTERNAME_LENGTH + 1;
    if (GetComputerNameW(comp, &compLen))
        dns.push_back(comp);
    for (auto &d : dns) {
        CERT_ALT_NAME_ENTRY e{};
        e.dwAltNameChoice = CERT_ALT_NAME_DNS_NAME;
        e.pwszDNSName = const_cast<wchar_t *>(d.c_str());
        alt.push_back(e);
    }
    std::vector<std::array<BYTE, 4>> ips;
    for (const QString &ip : localIps()) {
        const quint32 v = QHostAddress(ip).toIPv4Address();
        ips.push_back({BYTE(v >> 24), BYTE(v >> 16), BYTE(v >> 8), BYTE(v)});
    }
    for (auto &ip : ips) {
        CERT_ALT_NAME_ENTRY e{};
        e.dwAltNameChoice = CERT_ALT_NAME_IP_ADDRESS;
        e.IPAddress.cbData = 4;
        e.IPAddress.pbData = ip.data();
        alt.push_back(e);
    }
    CERT_ALT_NAME_INFO altInfo{DWORD(alt.size()), alt.data()};
    QByteArray altEnc = encode(X509_ALTERNATE_NAME, &altInfo);
    LPSTR eku[] = {const_cast<LPSTR>(szOID_PKIX_KP_SERVER_AUTH)};
    CERT_ENHKEY_USAGE ekuInfo{1, eku};
    QByteArray ekuEnc = encode(X509_ENHANCED_KEY_USAGE, &ekuInfo);
    CERT_EXTENSION ext[2] = {
        {const_cast<LPSTR>(szOID_SUBJECT_ALT_NAME2), FALSE, {DWORD(altEnc.size()), reinterpret_cast<BYTE *>(altEnc.data())}},
        {const_cast<LPSTR>(szOID_ENHANCED_KEY_USAGE), FALSE, {DWORD(ekuEnc.size()), reinterpret_cast<BYTE *>(ekuEnc.data())}}};
    CERT_EXTENSIONS exts{2, ext};

    CRYPT_KEY_PROV_INFO kpi{};
    kpi.pwszContainerName = const_cast<wchar_t *>(container);
    kpi.pwszProvName = const_cast<wchar_t *>(MS_KEY_STORAGE_PROVIDER);
    kpi.dwProvType = 0; // CNG
    CRYPT_ALGORITHM_IDENTIFIER alg{};
    alg.pszObjId = const_cast<LPSTR>(szOID_RSA_SHA256RSA);
    SYSTEMTIME from, to;
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER t;
    t.LowPart = ft.dwLowDateTime;
    t.HighPart = ft.dwHighDateTime;
    t.QuadPart -= 24ULL * 3600 * 10000000; // вчера — на случай расхождения часов
    ft.dwLowDateTime = t.LowPart;
    ft.dwHighDateTime = t.HighPart;
    FileTimeToSystemTime(&ft, &from);
    t.QuadPart += 801ULL * 24 * 3600 * 10000000;
    ft.dwLowDateTime = t.LowPart;
    ft.dwHighDateTime = t.HighPart;
    FileTimeToSystemTime(&ft, &to);

    PCCERT_CONTEXT ctx = CertCreateSelfSignCertificate(key, &subject, 0, &kpi, &alg, &from, &to, &exts);
    NCryptFreeObject(key);
    NCryptFreeObject(prov);
    if (!ctx) {
        *err = QObject::tr("не удалось создать сертификат (0x%1)").arg(quint32(GetLastError()), 8, 16, QChar('0'));
        return nullptr;
    }
    PCCERT_CONTEXT stored = nullptr;
    CertAddCertificateContextToStore(my, ctx, CERT_STORE_ADD_REPLACE_EXISTING, &stored);
    CertFreeCertificateContext(ctx);
    if (stored) {
        const wchar_t *friendly = L"DNO.CAM Viewer — сервер";
        CRYPT_DATA_BLOB fb{DWORD((wcslen(friendly) + 1) * sizeof(wchar_t)), reinterpret_cast<BYTE *>(const_cast<wchar_t *>(friendly))};
        CertSetCertificateContextProperty(stored, CERT_FRIENDLY_NAME_PROP_ID, 0, &fb);
        StreamLog::write("Сервер DNO.CAM: создан самоподписанный сертификат HTTPS");
    }
    return stored;
}

bool hasKey(PCCERT_CONTEXT c)
{
    DWORD sz = 0;
    return CertGetCertificateContextProperty(c, CERT_KEY_PROV_INFO_PROP_ID, nullptr, &sz) ||
           CertGetCertificateContextProperty(c, CERT_KEY_CONTEXT_PROP_ID, nullptr, &sz);
}

std::unique_ptr<WinCert> loadCert()
{
    auto c = std::make_unique<WinCert>();
    const QString pfx = TlsServer::pfxSetting();
    if (!pfx.isEmpty()) {
        c->selfSigned = false;
        QFile f(pfx);
        if (!f.open(QIODevice::ReadOnly)) {
            c->error = QObject::tr("не удалось открыть файл сертификата %1").arg(pfx);
            return c;
        }
        QByteArray data = f.readAll();
        CRYPT_DATA_BLOB blob{DWORD(data.size()), reinterpret_cast<BYTE *>(data.data())};
        const std::wstring pass = TlsServer::pfxPasswordSetting().toStdWString();
        c->store = PFXImportCertStore(&blob, pass.c_str(), CRYPT_USER_KEYSET);
        if (!c->store) {
            c->error = QObject::tr("файл сертификата не открылся (неверный пароль или не PFX)");
            return c;
        }
        PCCERT_CONTEXT it = nullptr;
        while ((it = CertEnumCertificatesInStore(c->store, it)))
            if (hasKey(it)) {
                c->ctx = CertDuplicateCertificateContext(it);
                CertFreeCertificateContext(it);
                break;
            }
        if (!c->ctx)
            c->error = QObject::tr("в файле нет сертификата с закрытым ключом");
        return c;
    }
    c->store = CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0, CERT_SYSTEM_STORE_CURRENT_USER, L"MY");
    if (!c->store) {
        c->error = QObject::tr("не удалось открыть хранилище сертификатов");
        return c;
    }
    // Уже созданный и ещё не истёкший (за 30 дней до конца — новый)
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    ULARGE_INTEGER soon;
    soon.LowPart = now.dwLowDateTime;
    soon.HighPart = now.dwHighDateTime;
    soon.QuadPart += 30ULL * 24 * 3600 * 10000000;
    FILETIME soonFt{soon.LowPart, soon.HighPart};
    PCCERT_CONTEXT it = nullptr;
    while ((it = CertFindCertificateInStore(c->store, X509_ASN_ENCODING, 0, CERT_FIND_SUBJECT_STR_A, kSubjectA, it)))
        if (CompareFileTime(&it->pCertInfo->NotAfter, &soonFt) > 0 && hasKey(it)) {
            c->ctx = CertDuplicateCertificateContext(it);
            CertFreeCertificateContext(it);
            return c;
        }
    c->ctx = createSelfSigned(c->store, &c->error);
    return c;
}

TlsServer::CertInfo describe(const WinCert &c)
{
    TlsServer::CertInfo i;
    i.selfSigned = c.selfSigned;
    i.error = c.error;
    if (!c.ctx)
        return i;
    i.ok = true;
    wchar_t buf[512];
    CertGetNameStringW(c.ctx, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, nullptr, buf, 512);
    i.subject = QString::fromWCharArray(buf);
    SYSTEMTIME st;
    FileTimeToSystemTime(&c.ctx->pCertInfo->NotAfter, &st);
    i.validTo = QDate(st.wYear, st.wMonth, st.wDay).toString("dd.MM.yyyy");
    const QByteArray der(reinterpret_cast<const char *>(c.ctx->pbCertEncoded), int(c.ctx->cbCertEncoded));
    i.sha256 = QString::fromLatin1(QCryptographicHash::hash(der, QCryptographicHash::Sha256).toHex(':').toUpper());
    return i;
}

} // namespace

TlsServer::CertInfo TlsServer::certificate()
{
    auto c = loadCert();
    return describe(*c);
}

// ================= Windows: соединение (Schannel) =================
class TlsConn : public QObject {
public:
    TlsConn(TlsServer *srv, QTcpSocket *client, CredHandle *cred, quint16 inner, quint16 publicPort)
        : QObject(client), srv_(srv), client_(client), cred_(cred), inner_(inner), port_(publicPort)
    {
        client_->setReadBufferSize(1 << 20);
        connect(client_, &QTcpSocket::readyRead, this, &TlsConn::onClient);
        connect(client_, &QTcpSocket::bytesWritten, this, &TlsConn::onInner);
        connect(client_, &QTcpSocket::disconnected, this, &TlsConn::close);
    }
    ~TlsConn() override
    {
        if (haveCtx_)
            DeleteSecurityContext(&ctx_);
        if (srv_ && innerPort_)
            srv_->peers_.remove(innerPort_);
    }

private:
    void close()
    {
        if (inner_sock_)
            inner_sock_->disconnectFromHost();
        if (client_ && client_->state() == QAbstractSocket::ConnectedState)
            client_->disconnectFromHost();
    }

    void onClient()
    {
        in_.append(client_->readAll());
        if (!started_) {
            if (in_.isEmpty())
                return;
            started_ = true;
            if (uchar(in_[0]) != 0x16) { // не TLS — обычный http://
                if (!in_.contains("\r\n\r\n") && in_.size() < 8192) {
                    started_ = false;
                    return;
                }
                redirectPlain(client_, in_, port_);
                in_.clear();
                return;
            }
        }
        if (!done_)
            handshake();
        if (done_)
            decrypt();
    }

    void handshake()
    {
        for (;;) {
            SecBuffer inB[2] = {{ULONG(in_.size()), SECBUFFER_TOKEN, in_.data()}, {0, SECBUFFER_EMPTY, nullptr}};
            SecBufferDesc inD{SECBUFFER_VERSION, 2, inB};
            SecBuffer outB[1] = {{0, SECBUFFER_TOKEN, nullptr}};
            SecBufferDesc outD{SECBUFFER_VERSION, 1, outB};
            ULONG attrs = 0;
            const ULONG req = ASC_REQ_SEQUENCE_DETECT | ASC_REQ_REPLAY_DETECT | ASC_REQ_CONFIDENTIALITY |
                              ASC_REQ_EXTENDED_ERROR | ASC_REQ_ALLOCATE_MEMORY | ASC_REQ_STREAM;
            const SECURITY_STATUS st =
                AcceptSecurityContext(cred_, haveCtx_ ? &ctx_ : nullptr, &inD, req, 0, &ctx_, &outD, &attrs, nullptr);
            if (st == SEC_E_INCOMPLETE_MESSAGE)
                return; // ждём остальное
            if (st == SEC_E_OK || st == SEC_I_CONTINUE_NEEDED || (FAILED(st) && (attrs & ASC_RET_EXTENDED_ERROR)))
                haveCtx_ = true;
            if (outB[0].cbBuffer && outB[0].pvBuffer) {
                client_->write(static_cast<const char *>(outB[0].pvBuffer), outB[0].cbBuffer);
                FreeContextBuffer(outB[0].pvBuffer);
            }
            if (inB[1].BufferType == SECBUFFER_EXTRA && inB[1].cbBuffer)
                in_ = in_.right(int(inB[1].cbBuffer));
            else
                in_.clear();
            if (st == SEC_I_CONTINUE_NEEDED) {
                if (in_.isEmpty())
                    return;
                continue;
            }
            if (st == SEC_E_OK) {
                done_ = true;
                QueryContextAttributesW(&ctx_, SECPKG_ATTR_STREAM_SIZES, &sizes_);
                openInner();
                return;
            }
            close(); // рукопожатие не удалось (браузер отверг сертификат, старый протокол)
            return;
        }
    }

    void decrypt()
    {
        while (!in_.isEmpty()) {
            SecBuffer b[4] = {{ULONG(in_.size()), SECBUFFER_DATA, in_.data()},
                              {0, SECBUFFER_EMPTY, nullptr},
                              {0, SECBUFFER_EMPTY, nullptr},
                              {0, SECBUFFER_EMPTY, nullptr}};
            SecBufferDesc d{SECBUFFER_VERSION, 4, b};
            const SECURITY_STATUS st = DecryptMessage(&ctx_, &d, 0, nullptr);
            if (st == SEC_E_INCOMPLETE_MESSAGE)
                return;
            if (st != SEC_E_OK) { // закрытие сеанса, повторное согласование (не поддерживаем), ошибка
                close();
                return;
            }
            QByteArray plain, extra;
            for (auto &x : b) {
                if (x.BufferType == SECBUFFER_DATA && x.cbBuffer)
                    plain.append(static_cast<const char *>(x.pvBuffer), int(x.cbBuffer));
                else if (x.BufferType == SECBUFFER_EXTRA && x.cbBuffer)
                    extra = QByteArray(static_cast<const char *>(x.pvBuffer), int(x.cbBuffer));
            }
            in_ = extra;
            if (!plain.isEmpty()) {
                if (inner_sock_ && inner_sock_->state() == QAbstractSocket::ConnectedState)
                    inner_sock_->write(plain);
                else
                    pending_.append(plain);
            }
        }
    }

    void openInner()
    {
        inner_sock_ = new QTcpSocket(this);
        inner_sock_->setReadBufferSize(1 << 20);
        connect(inner_sock_, &QTcpSocket::connected, this, [this] {
            innerPort_ = inner_sock_->localPort();
            if (srv_)
                srv_->peers_.insert(innerPort_, client_->peerAddress().toString());
            if (!pending_.isEmpty())
                inner_sock_->write(pending_);
            pending_.clear();
        });
        connect(inner_sock_, &QTcpSocket::readyRead, this, &TlsConn::onInner);
        connect(inner_sock_, &QTcpSocket::disconnected, this, [this] {
            onInner();
            if (client_)
                client_->disconnectFromHost();
        });
        inner_sock_->connectToHost(QHostAddress::LocalHost, inner_);
    }

    // От внутреннего сервера — зашифровать и отправить браузеру (если он успевает забирать)
    void onInner()
    {
        if (!inner_sock_ || !client_ || !done_)
            return;
        while (client_->bytesToWrite() < kClientBacklog) {
            const qint64 avail = inner_sock_->bytesAvailable();
            if (avail <= 0)
                return;
            const int n = int(std::min<qint64>(avail, sizes_.cbMaximumMessage));
            QByteArray msg(int(sizes_.cbHeader) + n + int(sizes_.cbTrailer), Qt::Uninitialized);
            if (inner_sock_->read(msg.data() + sizes_.cbHeader, n) != n)
                return;
            SecBuffer b[4] = {{sizes_.cbHeader, SECBUFFER_STREAM_HEADER, msg.data()},
                              {ULONG(n), SECBUFFER_DATA, msg.data() + sizes_.cbHeader},
                              {sizes_.cbTrailer, SECBUFFER_STREAM_TRAILER, msg.data() + sizes_.cbHeader + n},
                              {0, SECBUFFER_EMPTY, nullptr}};
            SecBufferDesc d{SECBUFFER_VERSION, 4, b};
            if (EncryptMessage(&ctx_, 0, &d, 0) != SEC_E_OK) {
                close();
                return;
            }
            client_->write(msg.constData(), int(b[0].cbBuffer + b[1].cbBuffer + b[2].cbBuffer));
        }
    }

    QPointer<TlsServer> srv_;
    QPointer<QTcpSocket> client_;
    QTcpSocket *inner_sock_ = nullptr;
    CredHandle *cred_;
    quint16 inner_, port_;
    quint16 innerPort_ = 0;
    CtxtHandle ctx_{};
    bool haveCtx_ = false, done_ = false, started_ = false;
    SecPkgContext_StreamSizes sizes_{};
    QByteArray in_, pending_;
};

TlsServer::TlsServer(QObject *parent) : QObject(parent) {}
TlsServer::~TlsServer() { stop(); }

bool TlsServer::start(quint16 publicPort, quint16 innerPort, QString *error)
{
    stop();
    auto cert = loadCert();
    if (!cert->ctx) {
        if (error)
            *error = QObject::tr("сертификат HTTPS: %1").arg(cert->error);
        return false;
    }
    SCHANNEL_CRED sc{};
    sc.dwVersion = SCHANNEL_CRED_VERSION;
    sc.cCreds = 1;
    PCCERT_CONTEXT certs[1] = {cert->ctx};
    sc.paCred = certs;
    sc.grbitEnabledProtocols = SP_PROT_TLS1_2_SERVER;
    sc.dwFlags = SCH_USE_STRONG_CRYPTO;
    auto *cred = new CredHandle{};
    TimeStamp expiry;
    const SECURITY_STATUS st = AcquireCredentialsHandleW(nullptr, const_cast<wchar_t *>(UNISP_NAME_W), SECPKG_CRED_INBOUND,
                                                         nullptr, &sc, nullptr, nullptr, cred, &expiry);
    if (st != SEC_E_OK) {
        delete cred;
        if (error)
            *error = QObject::tr("Windows не приняла сертификат для HTTPS (0x%1)").arg(quint32(st), 8, 16, QChar('0'));
        return false;
    }
    server_ = new QTcpServer(this);
    if (!server_->listen(QHostAddress::Any, publicPort)) {
        if (error)
            *error = server_->errorString();
        FreeCredentialsHandle(cred);
        delete cred;
        delete server_;
        server_ = nullptr;
        return false;
    }
    cred_ = cred;
    inner_ = innerPort;
    connect(server_, &QTcpServer::newConnection, this, &TlsServer::onConnection);
    return true;
}

void TlsServer::stop()
{
    if (server_) {
        server_->close();
        delete server_;
        server_ = nullptr;
    }
    if (cred_) {
        FreeCredentialsHandle(static_cast<CredHandle *>(cred_));
        delete static_cast<CredHandle *>(cred_);
        cred_ = nullptr;
    }
    peers_.clear();
}

void TlsServer::onConnection()
{
    while (QTcpSocket *s = server_->nextPendingConnection()) {
        connect(s, &QTcpSocket::disconnected, s, &QObject::deleteLater);
        new TlsConn(this, s, static_cast<CredHandle *>(cred_), inner_, server_->serverPort());
    }
}

#else
// ================= Linux: QSslSocket =================
namespace {

QString certPath() { return configDir() + "/web.crt"; }
QString keyPath() { return configDir() + "/web.key"; }

bool ensureSelfSigned(QString *err)
{
    if (QFile::exists(certPath()) && QFile::exists(keyPath())) {
        const auto list = QSslCertificate::fromPath(certPath());
        if (!list.isEmpty() && list.first().expiryDate() > QDateTime::currentDateTime().addDays(30))
            return true;
    }
    QStringList san{"DNS:localhost"};
    for (const QString &ip : localIps())
        san << "IP:" + ip;
    QProcess p;
    p.start("openssl", {"req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "800", "-subj", "/CN=DNO.CAM Viewer web",
                        "-addext", "subjectAltName=" + san.join(','), "-keyout", keyPath(), "-out", certPath()});
    if (!p.waitForFinished(30000) || p.exitCode() != 0) {
        *err = QObject::tr("не удалось создать сертификат (нужна программа openssl)");
        return false;
    }
    QFile::setPermissions(keyPath(), QFile::ReadOwner | QFile::WriteOwner);
    return true;
}

struct LinuxCert {
    QSslCertificate cert;
    QSslKey key;
    bool selfSigned = true;
    QString error;
};

LinuxCert loadCert()
{
    LinuxCert c;
    const QString pfx = TlsServer::pfxSetting();
    if (!pfx.isEmpty()) {
        c.selfSigned = false;
        QFile f(pfx);
        QList<QSslCertificate> chain;
        if (!f.open(QIODevice::ReadOnly) ||
            !QSslCertificate::importPkcs12(&f, &c.key, &c.cert, &chain, TlsServer::pfxPasswordSetting().toUtf8()))
            c.error = QObject::tr("файл сертификата не открылся (неверный пароль или не PFX)");
        return c;
    }
    if (!ensureSelfSigned(&c.error))
        return c;
    QFile k(keyPath());
    k.open(QIODevice::ReadOnly);
    c.key = QSslKey(&k, QSsl::Rsa);
    const auto list = QSslCertificate::fromPath(certPath());
    if (!list.isEmpty())
        c.cert = list.first();
    if (c.cert.isNull() || c.key.isNull())
        c.error = QObject::tr("не удалось прочитать сертификат");
    return c;
}

class SslTcpServer : public QTcpServer {
public:
    LinuxCert cert;

protected:
    void incomingConnection(qintptr fd) override
    {
        auto *s = new QSslSocket(this);
        if (!s->setSocketDescriptor(fd)) {
            delete s;
            return;
        }
        s->setLocalCertificate(cert.cert);
        s->setPrivateKey(cert.key);
        s->setProtocol(QSsl::TlsV1_2OrLater);
        addPendingConnection(s);
        s->startServerEncryption();
    }
};

} // namespace

TlsServer::CertInfo TlsServer::certificate()
{
    const LinuxCert c = loadCert();
    CertInfo i;
    i.selfSigned = c.selfSigned;
    i.error = c.error;
    if (c.cert.isNull())
        return i;
    i.ok = true;
    i.subject = c.cert.subjectInfo(QSslCertificate::CommonName).join(", ");
    i.validTo = c.cert.expiryDate().toString("dd.MM.yyyy");
    i.sha256 = QString::fromLatin1(c.cert.digest(QCryptographicHash::Sha256).toHex(':').toUpper());
    return i;
}

TlsServer::TlsServer(QObject *parent) : QObject(parent) {}
TlsServer::~TlsServer() { stop(); }

bool TlsServer::start(quint16 publicPort, quint16 innerPort, QString *error)
{
    stop();
    auto *srv = new SslTcpServer;
    srv->setParent(this);
    srv->cert = loadCert();
    if (srv->cert.cert.isNull() || srv->cert.key.isNull()) {
        if (error)
            *error = QObject::tr("сертификат HTTPS: %1").arg(srv->cert.error);
        delete srv;
        return false;
    }
    if (!srv->listen(QHostAddress::Any, publicPort)) {
        if (error)
            *error = srv->errorString();
        delete srv;
        return false;
    }
    server_ = srv;
    inner_ = innerPort;
    connect(server_, &QTcpServer::newConnection, this, &TlsServer::onConnection);
    return true;
}

void TlsServer::stop()
{
    if (server_) {
        server_->close();
        delete server_;
        server_ = nullptr;
    }
    peers_.clear();
}

void TlsServer::onConnection()
{
    while (QTcpSocket *s = server_->nextPendingConnection()) {
        auto *ssl = static_cast<QSslSocket *>(s);
        connect(ssl, &QSslSocket::disconnected, ssl, &QObject::deleteLater);
        auto *inner = new QTcpSocket(ssl);
        QPointer<TlsServer> self(this);
        connect(ssl, &QSslSocket::encrypted, inner, [inner, this] { inner->connectToHost(QHostAddress::LocalHost, inner_); });
        connect(inner, &QTcpSocket::connected, ssl, [self, inner, ssl] {
            if (self)
                self->peers_.insert(inner->localPort(), ssl->peerAddress().toString());
            inner->write(ssl->readAll());
        });
        connect(ssl, &QSslSocket::readyRead, inner, [inner, ssl] {
            if (inner->state() == QAbstractSocket::ConnectedState)
                inner->write(ssl->readAll());
        });
        connect(inner, &QTcpSocket::readyRead, ssl, [inner, ssl] { ssl->write(inner->readAll()); });
        connect(inner, &QTcpSocket::disconnected, ssl, [ssl] { ssl->disconnectFromHost(); });
        connect(ssl, &QSslSocket::disconnected, inner, [inner, self] {
            if (self)
                self->peers_.remove(inner->localPort());
            inner->disconnectFromHost();
        });
    }
}
#endif
