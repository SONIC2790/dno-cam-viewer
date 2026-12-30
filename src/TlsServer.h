#pragma once
#include <QHash>
#include <QObject>
#include <QString>

class QTcpServer;

// HTTPS для веб-интерфейса: принимает TLS на внешнем порту и передаёт расшифрованное внутреннему HTTP-серверу
// (127.0.0.1:<внутренний порт>). Windows — Schannel (средства самой Windows, без OpenSSL), Linux — QSslSocket.
// Сертификат: самоподписанный (создаётся сам, хранится в хранилище «Личные» пользователя Windows /
// в папке настроек на Linux) или свой файл PFX (например, Let's Encrypt через win-acme).
// Обычный http:// на этом порту получает переадресацию на https://.
class TlsServer : public QObject {
    Q_OBJECT
public:
    explicit TlsServer(QObject *parent = nullptr);
    ~TlsServer() override;

    bool start(quint16 publicPort, quint16 innerPort, QString *error);
    void stop();
    // Настоящий адрес клиента для внутреннего соединения (по его исходящему порту)
    QString realPeer(quint16 innerClientPort) const { return peers_.value(innerClientPort); }

    struct CertInfo {
        bool ok = false;
        bool selfSigned = true;
        QString subject, validTo, sha256, error;
    };
    // Сертификат по текущим настройкам (самоподписанный при необходимости создаётся)
    static CertInfo certificate();

    // Настройки (на этом компьютере)
    static bool httpsSetting();
    static QString pfxSetting();
    static QString pfxPasswordSetting(); // расшифрованный
    static void saveHttpsSettings(bool https, const QString &pfx, const QString &pfxPassword);

private:
    void onConnection();
    friend class TlsConn;

    QTcpServer *server_ = nullptr;
    quint16 inner_ = 0;
    QHash<quint16, QString> peers_;
    void *cred_ = nullptr; // Windows: CredHandle*
};
