#include "Model.h"
#include "Crypto.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QMessageAuthenticationCode>
#include <QMutex>
#include <QRandomGenerator>
#include <QSaveFile>
#include <QStandardPaths>

extern "C" {
#include <libavutil/aes.h>
#include <libavutil/mem.h>
}

#ifdef Q_OS_WIN
#include <windows.h>
#include <wincrypt.h>
#endif

namespace {

constexpr int kPassIterations = 60000;
const char kLocalPrefix[] = "enc1:";
const char kPassPrefix[] = "pwd1:";

QByteArray hmac(const QByteArray &key, const QByteArray &data)
{
    return QMessageAuthenticationCode::hash(data, key, QCryptographicHash::Sha256);
}

bool sameBytes(const QByteArray &a, const QByteArray &b)
{
    if (a.size() != b.size())
        return false;
    char diff = 0;
    for (int i = 0; i < a.size(); ++i)
        diff |= char(a[i] ^ b[i]);
    return diff == 0;
}

QByteArray aesCbc(const QByteArray &key32, const QByteArray &iv16, const QByteArray &in, bool decrypt)
{
    AVAES *aes = av_aes_alloc();
    if (!aes)
        return QByteArray();
    av_aes_init(aes, reinterpret_cast<const uint8_t *>(key32.constData()), 256, decrypt ? 1 : 0);
    QByteArray out(in.size(), '\0');
    QByteArray iv = iv16; // av_aes_crypt меняет вектор
    av_aes_crypt(aes, reinterpret_cast<uint8_t *>(out.data()), reinterpret_cast<const uint8_t *>(in.constData()),
                 in.size() / 16, reinterpret_cast<uint8_t *>(iv.data()), decrypt ? 1 : 0);
    av_free(aes);
    return out;
}

// iv(16) | шифротекст | hmac(32); ключи шифрования и подписи выводятся из одного мастер-ключа
QByteArray encrypt(const QByteArray &master, const QByteArray &plain)
{
    const QByteArray encKey = hmac(master, "enc"), macKey = hmac(master, "mac");
    const QByteArray iv = Crypto::randomBytes(16);
    QByteArray padded = plain;
    const int pad = 16 - plain.size() % 16; // PKCS#7
    padded.append(QByteArray(pad, char(pad)));
    const QByteArray body = iv + aesCbc(encKey, iv, padded, false);
    return body + hmac(macKey, body);
}

bool decrypt(const QByteArray &master, const QByteArray &blob, QByteArray *plain)
{
    if (blob.size() < 16 + 16 + 32 || (blob.size() - 48) % 16 != 0)
        return false;
    const QByteArray encKey = hmac(master, "enc"), macKey = hmac(master, "mac");
    const QByteArray body = blob.left(blob.size() - 32);
    if (!sameBytes(hmac(macKey, body), blob.right(32)))
        return false; // чужой ключ или файл испорчен
    QByteArray p = aesCbc(encKey, body.left(16), body.mid(16), true);
    const int pad = p.isEmpty() ? 0 : uchar(p.back());
    if (pad < 1 || pad > 16 || pad > p.size())
        return false;
    p.chop(pad);
    *plain = p;
    return true;
}

// ---------------- Ключ компьютера ----------------

QString keyPath()
{
    const QString dir = configDir();
    QDir().mkpath(dir);
    return dir + "/secret.key";
}

#ifdef Q_OS_WIN
QByteArray dpapi(const QByteArray &in, bool protect)
{
    DATA_BLOB src{DWORD(in.size()), reinterpret_cast<BYTE *>(const_cast<char *>(in.constData()))};
    DATA_BLOB dst{0, nullptr};
    const BOOL ok = protect ? CryptProtectData(&src, L"DNO.CAM Viewer", nullptr, nullptr, nullptr,
                                               CRYPTPROTECT_UI_FORBIDDEN, &dst)
                            : CryptUnprotectData(&src, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &dst);
    if (!ok)
        return QByteArray();
    QByteArray out(reinterpret_cast<const char *>(dst.pbData), int(dst.cbData));
    SecureZeroMemory(dst.pbData, dst.cbData);
    LocalFree(dst.pbData);
    return out;
}
#endif

QByteArray readKeyFile(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return QByteArray();
    const QByteArray raw = f.readAll();
#ifdef Q_OS_WIN
    const QByteArray key = dpapi(raw, false);
#else
    const QByteArray key = raw;
#endif
    return key.size() == 32 ? key : QByteArray();
}

bool writeKeyFile(const QString &path, const QByteArray &key)
{
#ifdef Q_OS_WIN
    const QByteArray data = dpapi(key, true);
    if (data.isEmpty())
        return false;
#else
    const QByteArray data = key;
#endif
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly))
        return false;
    f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    f.write(data);
    if (!f.commit())
        return false;
    QFile::setPermissions(path, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    return true;
}

QMutex g_keyMutex;
QByteArray g_key;
bool g_keyTried = false;

QByteArray localKey()
{
    QMutexLocker lock(&g_keyMutex);
    if (g_keyTried)
        return g_key;
    g_keyTried = true;
    const QString path = keyPath();
    g_key = readKeyFile(path);
    if (g_key.isEmpty()) {
        // Ключа нет или он с другого компьютера / пользователя — старый файл сохраняем рядом
        if (QFile::exists(path)) {
            QFile::remove(path + ".old");
            QFile::rename(path, path + ".old");
        }
        const QByteArray k = Crypto::randomBytes(32);
        if (writeKeyFile(path, k) && readKeyFile(path) == k)
            g_key = k;
    }
    return g_key;
}

} // namespace

namespace Crypto {

QByteArray randomBytes(int n)
{
    QByteArray b(n, '\0');
    for (int i = 0; i < n; ++i)
        b[i] = char(QRandomGenerator::system()->bounded(256));
    return b;
}

QByteArray pbkdf2(const QByteArray &password, const QByteArray &salt, int iterations)
{
    // Один блок PBKDF2 (32 байта = длина SHA-256)
    QMessageAuthenticationCode mac(QCryptographicHash::Sha256, password);
    mac.addData(salt);
    mac.addData(QByteArray::fromHex("00000001"));
    QByteArray u = mac.result();
    QByteArray out = u;
    for (int i = 1; i < iterations; ++i) {
        mac.reset();
        mac.addData(u);
        u = mac.result();
        for (int k = 0; k < out.size(); ++k)
            out[k] = char(out[k] ^ u[k]);
    }
    return out;
}

bool localKeyAvailable() { return !localKey().isEmpty(); }

QString protectLocal(const QString &plain)
{
    if (plain.isEmpty())
        return QString();
    const QByteArray key = localKey();
    if (key.isEmpty())
        return QString();
    return QString::fromLatin1(kLocalPrefix) + QString::fromLatin1(encrypt(key, plain.toUtf8()).toBase64());
}

QString unprotectLocal(const QString &blob, bool *ok)
{
    if (ok)
        *ok = true;
    if (blob.isEmpty())
        return QString();
    QByteArray plain;
    const QByteArray key = localKey();
    if (!blob.startsWith(kLocalPrefix) || key.isEmpty() ||
        !decrypt(key, QByteArray::fromBase64(blob.mid(int(sizeof(kLocalPrefix)) - 1).toLatin1()), &plain)) {
        if (ok)
            *ok = false;
        return QString();
    }
    return QString::fromUtf8(plain);
}

PassKey deriveKey(const QString &passphrase, const QByteArray &salt)
{
    PassKey k;
    k.salt = salt.isEmpty() ? randomBytes(16) : salt;
    k.key = pbkdf2(passphrase.toUtf8(), k.salt, kPassIterations);
    return k;
}

QString seal(const QString &plain, const PassKey &k)
{
    if (plain.isEmpty())
        return QString();
    return QString::fromLatin1(kPassPrefix) + QString::fromLatin1((k.salt + encrypt(k.key, plain.toUtf8())).toBase64());
}

bool isSealed(const QString &s) { return s.startsWith(kPassPrefix); }

QString unseal(const QString &blob, const QString &passphrase, bool *ok, QHash<QByteArray, QByteArray> *cache)
{
    *ok = false;
    if (!isSealed(blob))
        return QString();
    const QByteArray raw = QByteArray::fromBase64(blob.mid(int(sizeof(kPassPrefix)) - 1).toLatin1());
    if (raw.size() < 16)
        return QString();
    const QByteArray salt = raw.left(16);
    QByteArray key = cache ? cache->value(salt) : QByteArray();
    if (key.isEmpty()) {
        key = deriveKey(passphrase, salt).key;
        if (cache)
            cache->insert(salt, key);
    }
    QByteArray plain;
    if (!decrypt(key, raw.mid(16), &plain))
        return QString();
    *ok = true;
    return QString::fromUtf8(plain);
}

} // namespace Crypto
