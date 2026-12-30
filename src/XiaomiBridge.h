#pragma once

#include <QNetworkAccessManager>
#include <QProcess>

class XiaomiBridge : public QObject {
    Q_OBJECT
public:
    static XiaomiBridge &instance();
    ~XiaomiBridge() override;

    void start(const QString &settingsFile);
    bool ready() const { return ready_; }
    QString error() const { return error_; }
    QNetworkRequest apiRequest(const QString &path) const;
    static QString streamKey(const QString &playbackUrl);
    static constexpr int rtspPort = 8554;

signals:
    void stateChanged();

private:
    XiaomiBridge();
    void probe(int attempts);
    void fail(const QString &error);

    QProcess process_;
    QNetworkAccessManager network_;
    QByteArray authorization_;
    QString error_;
    quint16 apiPort_ = 0;
    bool ready_ = false;
};
