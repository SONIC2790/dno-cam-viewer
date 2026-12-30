#include "EchdImport.h"

#include <QFile>
#include <QMap>
#include <QObject>
#include <QTextStream>
#include <QUrl>
#include <QUrlQuery>
#include <QXmlStreamReader>
#include <algorithm>

namespace EchdImport {
namespace {

QVector<QStringList> readSpreadsheetMl(QFile &f, QString *error)
{
    QVector<QStringList> rows;
    QXmlStreamReader x(&f);
    int sheets = 0;
    QStringList row;
    int col = 0;
    bool inData = false;
    QString data;
    while (!x.atEnd()) {
        x.readNext();
        if (x.isStartElement()) {
            const auto n = x.name();
            if (n == QLatin1String("Worksheet") && ++sheets > 1)
                break; // только первый лист
            if (n == QLatin1String("Row")) {
                row.clear();
                col = 0;
            } else if (n == QLatin1String("Cell")) {
                // ss:Index — номер колонки с 1, если перед ячейкой пустые пропущены
                const QString idx = x.attributes().value(QLatin1String("urn:schemas-microsoft-com:office:spreadsheet"),
                                                         QLatin1String("Index")).toString();
                if (!idx.isEmpty())
                    col = idx.toInt() - 1;
                while (row.size() < col)
                    row << QString();
            } else if (n == QLatin1String("Data")) {
                inData = true;
                data.clear();
            }
        } else if (x.isCharacters() && inData) {
            data += x.text();
        } else if (x.isEndElement()) {
            const auto n = x.name();
            if (n == QLatin1String("Data")) {
                inData = false;
                while (row.size() < col)
                    row << QString();
                if (row.size() == col)
                    row << data.trimmed();
                else
                    row[col] = data.trimmed();
            } else if (n == QLatin1String("Cell")) {
                ++col;
            } else if (n == QLatin1String("Row")) {
                rows << row;
            }
        }
    }
    if (x.hasError() && rows.isEmpty() && error)
        *error = QObject::tr("Не удалось прочитать XML: %1").arg(x.errorString());
    return rows;
}

QStringList csvSplitLine(const QString &line, QChar sep)
{
    QStringList out;
    QString cur;
    bool quoted = false;
    for (int i = 0; i < line.size(); ++i) {
        const QChar c = line[i];
        if (quoted) {
            if (c == '"' && i + 1 < line.size() && line[i + 1] == '"') {
                cur += '"';
                ++i;
            } else if (c == '"') {
                quoted = false;
            } else {
                cur += c;
            }
        } else if (c == '"') {
            quoted = true;
        } else if (c == sep) {
            out << cur.trimmed();
            cur.clear();
        } else {
            cur += c;
        }
    }
    out << cur.trimmed();
    return out;
}

// Номер канала в адресе → {ch}: последний сегмент пути или значение параметра, равное номеру канала
QString channelTemplate(const QUrl &u, const QString &ch, bool *found)
{
    *found = false;
    QString path = u.path();
    QStringList seg = path.split('/');
    for (int i = seg.size() - 1; i >= 0 && !ch.isEmpty(); --i)
        if (seg[i] == ch) {
            seg[i] = "{ch}";
            *found = true;
            break;
        }
    path = seg.join('/');
    QString query = u.query(QUrl::FullyDecoded);
    if (!*found && !ch.isEmpty()) {
        QUrlQuery q(u);
        auto items = q.queryItems(QUrl::FullyDecoded);
        for (auto &it : items)
            if (it.second == ch) {
                it.second = "{ch}";
                *found = true;
                break;
            }
        q.setQueryItems(items);
        query = q.query(QUrl::FullyDecoded);
    }
    return path + (query.isEmpty() ? QString() : "?" + query);
}

} // namespace

bool looksLike(const QByteArray &head)
{
    if (head.contains("urn:schemas-microsoft-com:office:spreadsheet"))
        return true;
    const QString t = QString::fromUtf8(head).toLower();
    return t.contains(QStringLiteral("ссылка")) && t.contains("rtsp");
}

QVector<QStringList> readTable(const QString &path, QString *error)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        if (error)
            *error = f.errorString();
        return {};
    }
    const QByteArray head = f.peek(4096);
    if (head.contains("<?xml") || head.contains("<Workbook"))
        return readSpreadsheetMl(f, error);
    QTextStream in(&f);
    in.setCodec(head.startsWith("\xEF\xBB\xBF") || !QString::fromUtf8(head).contains(QChar(0xFFFD)) ? "UTF-8" : "Windows-1251");
    QVector<QStringList> rows;
    QChar sep = ';';
    bool first = true;
    while (!in.atEnd()) {
        const QString l = in.readLine();
        if (l.trimmed().isEmpty())
            continue;
        if (first) {
            sep = l.count(';') >= l.count(',') ? ';' : ',';
            first = false;
        }
        rows << csvSplitLine(l, sep);
    }
    return rows;
}

Plan build(const QVector<QStringList> &rows, QString *error)
{
    Plan plan;
    // Заголовок: первая строка, где есть «ссылка» или «ip»
    int hdr = -1;
    QMap<QString, int> c;
    for (int r = 0; r < rows.size() && r < 10 && hdr < 0; ++r) {
        QMap<QString, int> m;
        for (int i = 0; i < rows[r].size(); ++i) {
            const QString h = rows[r][i].toLower().simplified();
            auto set = [&](const QString &k) {
                if (!m.contains(k))
                    m[k] = i;
            };
            if (h.contains(QStringLiteral("ссылк")) || h == "rtsp" || h.contains(QStringLiteral("адрес потока")))
                set("url");
            else if (h.startsWith("ip"))
                set("ip");
            else if (h.startsWith(QStringLiteral("канал")))
                set("ch");
            else if (h.startsWith(QStringLiteral("логин")))
                set("user");
            else if (h.startsWith(QStringLiteral("пароль")))
                set("pass");
            else if (h.contains(QStringLiteral("имя камеры")) || h == QStringLiteral("имя") || h == QStringLiteral("название"))
                set("name");
            else if (h.contains(QStringLiteral("описание")))
                set("desc");
            else if (h.contains(QStringLiteral("место установки")))
                set("place");
            else if (h.contains(QStringLiteral("адрес")) && !h.contains("ip"))
                set("addr");
            else if (h.contains(QStringLiteral("модель")))
                set("model");
        }
        if (m.contains("url")) {
            hdr = r;
            c = m;
        }
    }
    if (hdr < 0) {
        if (error)
            *error = QObject::tr("В таблице не найдена колонка «Ссылка на видеотрансляцию» (адрес потока RTSP).");
        return plan;
    }
    auto get = [&](const QStringList &row, const char *k) {
        const int i = c.value(k, -1);
        return i >= 0 && i < row.size() ? row[i].trimmed() : QString();
    };

    struct Cam {
        QString name, desc, addr, model, user, pass, ch;
        QUrl url;
    };
    QVector<Cam> cams;
    for (int r = hdr + 1; r < rows.size(); ++r) {
        const QStringList &row = rows[r];
        if (std::all_of(row.begin(), row.end(), [](const QString &s) { return s.trimmed().isEmpty(); }))
            continue;
        Cam cam;
        cam.name = get(row, "name");
        cam.desc = get(row, "desc");
        if (cam.desc.isEmpty())
            cam.desc = get(row, "place");
        cam.addr = get(row, "addr");
        cam.model = get(row, "model");
        cam.ch = get(row, "ch");
        cam.ch = cam.ch.section('.', 0, 0); // «57.0» из Excel
        const QString url = get(row, "url");
        cam.url = QUrl(url, QUrl::TolerantMode);
        if (url.isEmpty() || !cam.url.isValid() || cam.url.host().isEmpty()) {
            ++plan.noUrl;
            continue;
        }
        cam.user = get(row, "user");
        cam.pass = get(row, "pass");
        if (cam.user.isEmpty())
            cam.user = cam.url.userName(QUrl::FullyDecoded);
        if (cam.pass.isEmpty())
            cam.pass = cam.url.password(QUrl::FullyDecoded);
        cams << cam;
    }
    plan.cameras = cams.size();

    // Общие начальные части описания у всех камер («ГБОУ Школа 283; СОШ») — это объект; в имени канала — остальное
    QStringList common;
    if (!cams.isEmpty()) {
        common = cams.first().desc.split(';');
        for (auto &s : common)
            s = s.trimmed();
        for (const Cam &cam : cams) {
            QStringList parts = cam.desc.split(';');
            int n = 0;
            while (n < common.size() && n < parts.size() - 1 && parts[n].trimmed() == common[n])
                ++n;
            common = common.mid(0, n);
        }
    }
    auto shortDesc = [&](const QString &desc) {
        QStringList parts = desc.split(';');
        parts = parts.mid(common.size());
        QString s = parts.join(';').trimmed();
        while (s.endsWith('.'))
            s.chop(1);
        return s;
    };
    auto title = [&](const Cam &cam) {
        const QString d = shortDesc(cam.desc);
        if (cam.name.isEmpty())
            return d;
        return d.isEmpty() ? cam.name : cam.name + QStringLiteral(" — ") + d;
    };
    auto groupOf = [&](const Cam &cam) { return !common.isEmpty() ? common.first() : cam.addr; };

    // Группировка: один сервер и один шаблон адреса (номер канала → {ch})
    struct Dev {
        DeviceInfo d;
        QString group;
        QMap<int, QString> names;
    };
    QVector<Dev> devs;
    QMap<QString, int> byKey;
    for (const Cam &cam : cams) {
        bool hasCh = false;
        const QString tpl = channelTemplate(cam.url, cam.ch, &hasCh);
        const int port = cam.url.port(cam.url.scheme() == "http" ? 80 : 554);
        const QString base = QString("%1://%2:%3").arg(cam.url.scheme(), cam.url.host()).arg(port);
        const QString key = base + tpl + "|" + cam.user;
        if (hasCh && byKey.contains(key)) {
            devs[byKey[key]].names.insert(cam.ch.toInt(), title(cam));
            continue;
        }
        Dev dv;
        DeviceInfo &d = dv.d;
        d.vendor = "custom";
        d.host = cam.url.host();
        d.rtspPort = port;
        d.port = port;
        d.httpPort = 80;
        d.user = cam.user;
        d.password = cam.pass;
        d.model = cam.model;
        d.customMain = base + (hasCh ? tpl : cam.url.path() + (cam.url.hasQuery() ? "?" + cam.url.query(QUrl::FullyDecoded) : QString()));
        // Видеосервер Rubezh (…/live/<канал>): доп. поток камеры — …/live/<канал>/1 (живой 192.0.2.10: 704×576)
        if (hasCh && tpl == "/live/{ch}")
            d.customSub = d.customMain + "/1";
        dv.group = groupOf(cam);
        if (hasCh) {
            dv.names.insert(cam.ch.toInt(), title(cam));
            byKey[key] = devs.size();
        } else {
            d.name = title(cam).isEmpty() ? d.host : title(cam);
        }
        devs << dv;
    }
    for (Dev &dv : devs) {
        DeviceInfo &d = dv.d;
        if (!dv.names.isEmpty()) {
            d.firstChannel = dv.names.firstKey();
            d.channels = dv.names.lastKey() - dv.names.firstKey() + 1;
            d.type = d.channels > 1 ? "NVR" : "IPC";
            for (auto it = dv.names.begin(); it != dv.names.end(); ++it)
                if (!it.value().isEmpty())
                    d.channelAliases.insert(it.key(), it.value());
            const QString model = d.model.isEmpty() ? QObject::tr("Сервер") : d.model;
            d.name = d.channels > 1 ? QString("%1 (%2)").arg(model, d.host) : (dv.names.first().isEmpty() ? d.host : dv.names.first());
        }
        plan.devices << d;
        plan.groups << dv.group;
    }
    return plan;
}

} // namespace EchdImport
