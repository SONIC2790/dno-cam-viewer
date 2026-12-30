#pragma once
#include <QByteArray>
#include <QHash>
#include <QString>

// Шифрование паролей устройств.
//
// 1. Хранение на этом компьютере (camviewer.json): AES-256-CBC + HMAC-SHA256 ключом компьютера.
//    Ключ лежит рядом с настройками в файле secret.key:
//      Windows — защищён DPAPI (расшифровать может только этот пользователь Windows на этом компьютере);
//      Linux   — права 0600 (читает только владелец).
//    Скопированный на другой компьютер camviewer.json паролей не раскрывает.
//
// 2. Перенос (экспорт CSV): тот же AES, ключ из пароля переноса (PBKDF2-HMAC-SHA256).
namespace Crypto {

QByteArray randomBytes(int n);
QByteArray pbkdf2(const QByteArray &password, const QByteArray &salt, int iterations); // 32 байта

// ---- Ключ этого компьютера ----
bool localKeyAvailable();
QString protectLocal(const QString &plain);                        // "enc1:…"; пустая строка → пустая
QString unprotectLocal(const QString &blob, bool *ok = nullptr);

// ---- Пароль переноса ----
struct PassKey {
    QByteArray salt; // 16 байт
    QByteArray key;  // 32 байта
};
PassKey deriveKey(const QString &passphrase, const QByteArray &salt = QByteArray()); // пустая соль → новая
QString seal(const QString &plain, const PassKey &k);                                 // "pwd1:…"
// cache: соль → ключ, чтобы не считать PBKDF2 для каждой строки файла
QString unseal(const QString &blob, const QString &passphrase, bool *ok, QHash<QByteArray, QByteArray> *cache);
bool isSealed(const QString &s);

} // namespace Crypto
