#pragma once
#include <QJsonObject>
#include <QUrl>
#include <QJsonArray>
#include <QSet>
#include <atomic>
#include <functional>

struct RemoteSession {
    QUrl address;
    QString user, role, key;
    bool admin = false;
    QJsonObject tree, settings;
    QSet<QString> live, archive, recording;
    QHash<QString, QJsonObject> channels;
    bool deviceArchive() const { return tree["deviceArchive"].toBool(); }
    bool recorder() const { return tree["recorder"].toBool(); }
    void readChannels();
    struct Reply;
    void fetch(QObject *owner, QByteArray path, std::function<void(Reply)> callback, QByteArray body = {}) const;
    QByteArray fingerprint, cookie;
    struct Reply {
        QJsonObject data;
        QByteArray fingerprint, cookie;
        QString error;
        int code = 0;
    };
    Reply request(const QByteArray &path, const QByteArray &body = {}) const;
    using Reader = std::function<int(uint8_t *, int)>;
    Reader video(const QByteArray &path, const std::atomic<bool> &stop, QString &error) const;
};
