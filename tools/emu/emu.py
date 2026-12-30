# Имитаторы камер и регистраторов для проверки DNO.CAM Viewer (только stdlib).
# Каждое устройство — свой адрес 127.0.0.x со стандартными портами производителя.
# Запуск: python emu.py  (журнал запросов — emu.log рядом)
import base64, datetime, hashlib, json, os, random, re, socket, struct, sys, threading, time, urllib.parse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

HERE = os.path.dirname(os.path.abspath(__file__))
USER, PASS = 'admin', 'Test12345'
LOG_LOCK = threading.Lock()
LOGF = open(os.path.join(HERE, 'emu.log'), 'a', encoding='utf-8')


def log(dev, msg):
    with LOG_LOCK:
        LOGF.write(f'{datetime.datetime.now():%H:%M:%S} [{dev}] {msg}\n')
        LOGF.flush()


def md5(s):
    return hashlib.md5(s.encode()).hexdigest()


# ---------------------------------------------------------------- видео
def load_aus(path):
    data = open(path, 'rb').read()
    # NAL по стартовым кодам
    idx = [m.start() for m in re.finditer(b'\x00\x00\x01', data)]
    nals = []
    for i, p in enumerate(idx):
        end = idx[i + 1] if i + 1 < len(idx) else len(data)
        n = data[p + 3:end]
        while n.endswith(b'\x00'):
            n = n[:-1]
        if n:
            nals.append(n)
    aus, cur = [], []
    sps = pps = None
    for n in nals:
        t = n[0] & 0x1f
        if t == 7: sps = n
        if t == 8: pps = n
        if t == 9:  # AUD — граница кадра
            if cur: aus.append(cur)
            cur = []
            continue
        cur.append(n)
    if cur: aus.append(cur)
    return sps, pps, aus


SPS, PPS, AUS = load_aus(os.path.join(HERE, 'test.h264'))


def au_is_key(au):
    return any((n[0] & 0x1f) == 5 for n in au)


# ---------------------------------------------------------------- RTSP
class RtspServer:
    """RTSP 1.0: Digest/Basic, TCP interleaved и UDP, H.264 (FU-A). accept(path, query) -> bool."""

    def __init__(self, name, ip, port, accept, auth='digest'):
        self.name, self.ip, self.port, self.accept, self.auth = name, ip, port, accept, auth
        self.realm = 'IP Camera(' + name + ')'
        s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        s.bind((ip, port)); s.listen(64)
        threading.Thread(target=self.loop, args=(s,), daemon=True).start()

    def loop(self, s):
        while True:
            c, a = s.accept()
            threading.Thread(target=self.client, args=(c, a), daemon=True).start()

    def check_auth(self, method, hdr):
        if self.auth is None:
            return True
        a = hdr.get('authorization', '')
        if a.startswith('Basic '):
            return base64.b64decode(a[6:]).decode() == f'{USER}:{PASS}'
        if a.startswith('Digest '):
            p = dict(re.findall(r'(\w+)="?([^",]*)"?', a[7:]))
            ha1 = md5(f"{p.get('username')}:{p.get('realm')}:{PASS}")
            ha2 = md5(f"{method}:{p.get('uri')}")
            return p.get('username') == USER and p.get('response') == md5(f"{ha1}:{p.get('nonce')}:{ha2}")
        return False

    def client(self, c, addr):
        buf = b''
        sess = {'tcp': None, 'udp': None, 'play': False, 'stop': threading.Event()}
        nonce = '%032x' % random.getrandbits(128)
        try:
            while True:
                while b'\r\n\r\n' not in buf:
                    d = c.recv(65536)
                    if not d: raise ConnectionError
                    # кадры RTCP от клиента ($...) пропускаем
                    buf += d
                    while buf.startswith(b'$') and len(buf) >= 4:
                        ln = struct.unpack('>H', buf[2:4])[0]
                        if len(buf) < 4 + ln: break
                        buf = buf[4 + ln:]
                head, buf = buf.split(b'\r\n\r\n', 1)
                lines = head.decode('latin1').split('\r\n')
                method, url, _ = lines[0].split(' ', 2)
                hdr = {}
                for l in lines[1:]:
                    if ':' in l:
                        k, v = l.split(':', 1); hdr[k.strip().lower()] = v.strip()
                cl = int(hdr.get('content-length', 0))
                while len(buf) < cl: buf += c.recv(65536)
                buf = buf[cl:]
                cseq = hdr.get('cseq', '0')

                def reply(code, text, extra='', body=''):
                    msg = f'RTSP/1.0 {code} {text}\r\nCSeq: {cseq}\r\nServer: emu\r\n{extra}'
                    if body: msg += f'Content-Length: {len(body)}\r\n'
                    c.sendall((msg + '\r\n' + body).encode())

                u = urllib.parse.urlsplit(url)
                path = urllib.parse.unquote(u.path)
                query = u.query
                if method == 'OPTIONS':
                    reply(200, 'OK', 'Public: OPTIONS, DESCRIBE, SETUP, PLAY, TEARDOWN, GET_PARAMETER\r\n'); continue
                if method in ('DESCRIBE', 'SETUP', 'PLAY') and not self.check_auth(method, hdr):
                    log(self.name, f'RTSP {method} 401 {path}')
                    reply(401, 'Unauthorized', f'WWW-Authenticate: Digest realm="{self.realm}", nonce="{nonce}"\r\n'); continue
                if method == 'DESCRIBE':
                    base = url.split('?')[0]
                    if not self.accept(path, query):
                        log(self.name, f'RTSP DESCRIBE 404 {path}?{query}')
                        reply(404, 'Not Found'); continue
                    log(self.name, f'RTSP DESCRIBE OK {path}?{query}')
                    sprop = base64.b64encode(SPS).decode() + ',' + base64.b64encode(PPS).decode()
                    sdp = ('v=0\r\no=- 0 0 IN IP4 %s\r\ns=emu\r\nc=IN IP4 0.0.0.0\r\nt=0 0\r\n'
                           'm=video 0 RTP/AVP 96\r\na=rtpmap:96 H264/90000\r\n'
                           'a=fmtp:96 packetization-mode=1;profile-level-id=4d401e;sprop-parameter-sets=%s\r\n'
                           'a=control:trackID=0\r\n') % (self.ip, sprop)
                    reply(200, 'OK', f'Content-Type: application/sdp\r\nContent-Base: {url}/\r\n', sdp); continue
                if method == 'SETUP':
                    tr = hdr.get('transport', '')
                    if 'TCP' in tr:
                        sess['tcp'] = 0
                        reply(200, 'OK', 'Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\nSession: 12345678;timeout=60\r\n')
                    else:
                        m = re.search(r'client_port=(\d+)', tr)
                        sess['udp'] = (addr[0], int(m.group(1)))
                        reply(200, 'OK', f'Transport: RTP/AVP;unicast;client_port={m.group(1)}-{int(m.group(1)) + 1};'
                                         f'server_port=6970-6971\r\nSession: 12345678;timeout=60\r\n')
                    continue
                if method == 'PLAY':
                    scale = hdr.get('scale', '1')
                    sess['scale'] = float(scale) if scale in ('2.0', '4.0', '8.0', '16.0', '32.0') else 1
                    if hdr.get("rate-control") == "no":
                        sess["scale"] = 16
                    log(self.name, f'RTSP PLAY Range: {hdr.get("range", "-")} Scale: {scale}')
                    reply(200, 'OK', f'Session: 12345678\r\nRange: npt=0.000-\r\nRTP-Info: url={url};seq=1;rtptime=0\r\n')
                    if not sess['play']:
                        sess['play'] = True
                        threading.Thread(target=self.send, args=(c, sess), daemon=True).start()
                    continue
                if method == 'TEARDOWN':
                    reply(200, 'OK'); break
                reply(200, 'OK', 'Session: 12345678\r\n')
        except Exception:
            pass
        sess['stop'].set()
        try: c.close()
        except Exception: pass

    def send(self, c, sess):
        seq, ts, ssrc = random.randint(0, 60000), random.randint(0, 1 << 30), random.getrandbits(32)
        us = None
        if sess['udp']:
            us = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); us.bind((self.ip, 0))
        t0 = time.time(); i = 0
        while not sess['stop'].is_set():
            au = AUS[i % len(AUS)]
            if getattr(self, 'nokey', False) and au_is_key(au):
                au = [n for n in au if (n[0] & 0x1f) in (7, 8)] + [AUS[1][-1]]
            if i % len(AUS) == 0 and i > 0:
                pass
            pkts = []
            for k, n in enumerate(au):
                last = k == len(au) - 1
                if len(n) <= 1400:
                    pkts.append((n, last))
                else:
                    hdr0 = n[0]; payload = n[1:]; off = 0
                    while off < len(payload):
                        chunk = payload[off:off + 1398]
                        s_bit = 0x80 if off == 0 else 0
                        e_bit = 0x40 if off + 1398 >= len(payload) else 0
                        pkts.append((bytes([(hdr0 & 0xe0) | 28, s_bit | e_bit | (hdr0 & 0x1f)]) + chunk, last and e_bit))
                        off += 1398
            try:
                for p, mark in pkts:
                    rtp = struct.pack('>BBHII', 0x80, (0x80 if mark else 0) | 96, seq & 0xffff, ts & 0xffffffff, ssrc) + p
                    seq += 1
                    if us:
                        us.sendto(rtp, sess['udp'])
                    else:
                        c.sendall(b'$\x00' + struct.pack('>H', len(rtp)) + rtp)
            except Exception:
                break
            i += 1; ts += 3600
            dt = t0 + i / (25.0 * sess["scale"]) - time.time()
            if dt > 0: time.sleep(dt)
        if us: us.close()


def tcp_listener(ip, port):
    """Открытый порт без протокола (закрытый протокол производителя, 8000/37777): принимаем и закрываем."""
    s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind((ip, port)); s.listen(16)

    def loop():
        while True:
            c, _ = s.accept(); c.close()
    threading.Thread(target=loop, daemon=True).start()


# ---------------------------------------------------------------- HTTP (Digest)
def day_segments(day, ch):
    """Записи суток: часовые куски с разрывами, у канала 2 — движение."""
    out = []
    for h in range(0, 24):
        if h in (3, 4) or (ch == 3 and h % 2):
            continue
        a = datetime.datetime.combine(day, datetime.time(h, 0, 0))
        b = a + datetime.timedelta(minutes=59, seconds=58)
        out.append((a, b, 'Motion' if ch == 2 and h % 3 == 0 else 'Timing'))
    return out


class Http:
    def __init__(self, name, ip, port, handler, digest=True, basic=False):
        self.name, self.digest, self.handler = name, digest, handler
        dev = self

        class H(BaseHTTPRequestHandler):
            protocol_version = 'HTTP/1.1'

            def log_message(self, *a):
                pass

            def do(self, method):
                ln = int(self.headers.get('Content-Length') or 0)
                body = self.rfile.read(ln) if ln else b''
                if dev.digest and not dev.auth_ok(method, self.headers.get('Authorization', '')):
                    log(dev.name, f'HTTP {method} {self.path} 401')
                    nonce = '%032x' % random.getrandbits(128)
                    self.send_response(401)
                    if basic:  # как у камер HiChip / CamHi (hi3510)
                        self.send_header('WWW-Authenticate', 'Basic realm="emu"')
                    else:
                        self.send_header('WWW-Authenticate', f'Digest realm="emu", qop="auth", nonce="{nonce}", algorithm=MD5')
                    self.send_header('Content-Length', '0'); self.end_headers(); return
                r = dev.handler(method, self.path, body, self)
                if r is None:
                    return  # обработчик ответил сам (поток)
                code, ctype, data = r
                if isinstance(data, str): data = data.encode()
                log(dev.name, f'HTTP {method} {self.path} {code}')
                self.send_response(code)
                self.send_header('Content-Type', ctype)
                self.send_header('Content-Length', str(len(data))); self.end_headers()
                self.wfile.write(data)

            def do_GET(self): self.do('GET')
            def do_POST(self): self.do('POST')
            def do_PUT(self): self.do('PUT')

        srv = ThreadingHTTPServer((ip, port), H)
        srv.daemon_threads = True
        threading.Thread(target=srv.serve_forever, daemon=True).start()

    def auth_ok(self, method, a):
        if a.startswith('Basic '):
            return base64.b64decode(a[6:]).decode() == f'{USER}:{PASS}'
        if not a.startswith('Digest '):
            return False
        p = dict(re.findall(r'(\w+)="?([^",]*)"?', a[7:]))
        ha1 = md5(f"{p.get('username')}:{p.get('realm')}:{PASS}")
        ha2 = md5(f"{method}:{p.get('uri')}")
        if p.get('qop'):
            exp = md5(f"{ha1}:{p['nonce']}:{p['nc']}:{p['cnonce']}:{p['qop']}:{ha2}")
        else:
            exp = md5(f"{ha1}:{p.get('nonce')}:{ha2}")
        return p.get('username') == USER and p.get('response') == exp


# ---------------------------------------------------------------- Hikvision
def hik_device(ip, channels=4):
    name = 'hik@' + ip
    tcp_listener(ip, 8000)

    def rtsp_ok(path, q):
        m = re.fullmatch(r'/Streaming/Channels/(\d+)0([123])', path)
        if m: return 1 <= int(m.group(1)) <= channels
        m = re.fullmatch(r'/Streaming/tracks/(\d+)01', path)
        if m: return 1 <= int(m.group(1)) <= channels and 'starttime=' in q
        return False
    RtspServer(name, ip, 554, rtsp_ok)

    def handler(method, path, body, req):
        p = path.split('?')[0]
        if p == '/ISAPI/System/deviceInfo':
            return 200, 'application/xml', ('<?xml version="1.0" encoding="UTF-8"?><DeviceInfo version="2.0" '
                'xmlns="http://www.hikvision.com/ver20/XMLSchema"><deviceName>NVR</deviceName><model>DS-7604NI-K1</model>'
                '<serialNumber>DS-7604NI-K10420201234CCRR</serialNumber><firmwareVersion>V4.30.085</firmwareVersion>'
                '<deviceType>NVR</deviceType></DeviceInfo>')
        if p == '/ISAPI/Streaming/channels':
            items = ''.join(f'<StreamingChannel><id>{c}0{s}</id><channelName>{c}01</channelName><enabled>true</enabled></StreamingChannel>'
                            for c in range(1, channels + 1) for s in (1, 2))
            return 200, 'application/xml', f'<StreamingChannelList version="2.0" xmlns="http://www.hikvision.com/ver20/XMLSchema">{items}</StreamingChannelList>'
        # Диски: EMU_HDD — состояние второго диска (ok / error / unformatted / smartfailed), EMU_SMART=fail — SMART первого
        if p == '/ISAPI/ContentMgmt/Storage':
            st2 = os.environ.get('EMU_HDD', 'ok')
            hdd = lambda i, st: (f'<hdd><id>{i}</id><hddName>hdd{i}</hddName><hddType>SATA</hddType><status>{st}</status>'
                                 f'<capacity>3815447</capacity><freeSpace>120000</freeSpace><property>RW</property></hdd>')
            return 200, 'application/xml', (f'<storage version="2.0" xmlns="http://www.hikvision.com/ver20/XMLSchema"><hddList>'
                                            f'{hdd(1, "ok")}{hdd(2, st2)}</hddList></storage>')
        m = re.fullmatch(r'/ISAPI/ContentMgmt/Storage/hdd/(\d+)/SMARTTest/status', p)
        if m:
            bad = m.group(1) == '1' and os.environ.get('EMU_SMART') == 'fail'
            return 200, 'application/xml', ('<SMARTTestStatus version="2.0"><temprature>41</temprature><powerOnDay>1200</powerOnDay>'
                                            f'<selfEvaluaingStatus>{"error" if bad else "ok"}</selfEvaluaingStatus>'
                                            f'<allEvaluaingStatus>{"notFunctional" if bad else "functional"}</allEvaluaingStatus>'
                                            '</SMARTTestStatus>')
        if p == '/ISAPI/ContentMgmt/InputProxy/channels':
            items = ''.join(f'<InputProxyChannel><id>{c}</id><name>R5-3-{c}</name><sourceInputPortDescriptor><ipAddress>10.0.0.{c}</ipAddress>'
                            f'<srcInputPort>1</srcInputPort></sourceInputPortDescriptor></InputProxyChannel>' for c in range(1, channels + 1))
            return 200, 'application/xml', f'<InputProxyChannelList version="2.0">{items}</InputProxyChannelList>'
        if p == '/ISAPI/ContentMgmt/search' and method == 'POST':
            b = body.decode()
            track = int(re.search(r'<trackID>(\d+)</trackID>', b).group(1))
            st = re.search(r'<startTime>([^<]+)</startTime>', b).group(1)
            pos = int((re.search(r'<searchResultPostion>(\d+)', b) or re.search(r'<searchResultPosition>(\d+)', b)).group(1))
            mx = int(re.search(r'<maxResults>(\d+)', b).group(1))
            day = datetime.datetime.strptime(st[:10], '%Y-%m-%d').date()
            segs = day_segments(day, track // 100)
            page = segs[pos:pos + mx]
            more = pos + mx < len(segs)
            items = ''.join(
                f'<searchMatchItem><sourceID>{{0000}}</sourceID><trackID>{track}</trackID><timeSpan>'
                f'<startTime>{a:%Y-%m-%dT%H:%M:%S}Z</startTime><endTime>{e:%Y-%m-%dT%H:%M:%S}Z</endTime></timeSpan>'
                f'<mediaSegmentDescriptor><contentType>video</contentType><codecType>H.264-BP</codecType>'
                f'<playbackURI>rtsp://{ip}/Streaming/tracks/{track}?starttime={a:%Y%m%dT%H%M%S}Z&amp;endtime={e:%Y%m%dT%H%M%S}Z</playbackURI>'
                f'</mediaSegmentDescriptor><metadataMatches><metadataDescriptor>recordType.meta.std-cgi.com/{"VMD" if k == "Motion" else "CMR"}'
                f'</metadataDescriptor></metadataMatches></searchMatchItem>' for a, e, k in page)
            return 200, 'application/xml', (f'<?xml version="1.0" encoding="UTF-8"?><CMSearchResult version="2.0" '
                f'xmlns="http://www.hikvision.com/ver20/XMLSchema"><searchID>x</searchID><responseStatus>true</responseStatus>'
                f'<responseStatusStrg>{"MORE" if more else "OK"}</responseStatusStrg><numOfMatches>{len(page)}</numOfMatches>'
                f'<matchList>{items}</matchList></CMSearchResult>')
        if p == '/ISAPI/Event/notification/alertStream':
            req.send_response(200)
            req.send_header('Content-Type', 'multipart/mixed; boundary=boundary')
            req.send_header('Connection', 'close'); req.end_headers()
            log(name, 'alertStream opened')
            try:
                n = 0
                while True:
                    active = (n // 5) % 3 == 0  # 5 с движение, 10 с тишина
                    x = (f'<EventNotificationAlert version="2.0" xmlns="http://www.hikvision.com/ver20/XMLSchema">'
                         f'<ipAddress>{ip}</ipAddress><channelID>1</channelID><dateTime>{datetime.datetime.now():%Y-%m-%dT%H:%M:%S}</dateTime>'
                         f'<activePostCount>1</activePostCount><eventType>{"VMD" if active else "videoloss"}</eventType>'
                         f'<eventState>{"active" if active else "inactive"}</eventState><eventDescription>Motion alarm</eventDescription>'
                         f'</EventNotificationAlert>')
                    part = f'--boundary\r\nContent-Type: application/xml; charset="UTF-8"\r\nContent-Length: {len(x)}\r\n\r\n{x}\r\n'
                    req.wfile.write(part.encode()); req.wfile.flush()
                    n += 1; time.sleep(1)
            except Exception:
                pass
            return None
        m = re.fullmatch(r'/ISAPI/PTZCtrl/channels/(\d+)/(capabilities|continuous|presets|presets/(\d+)/goto|presets/(\d+))', p)
        if m and int(m.group(1)) == 1:
            what = m.group(2)
            if what == 'capabilities':
                return 200, 'application/xml', '<PTZChanelCap version="2.0" xmlns="http://www.hikvision.com/ver20/XMLSchema"><ContinuousPanTiltSpace/><ContinuousZoomSpace/></PTZChanelCap>'
            if what == 'presets' and method == 'GET':
                items = ''.join(f'<PTZPreset><id>{i}</id><presetName>Preset {i}</presetName><enabled>true</enabled></PTZPreset>' for i in (1, 2))
                return 200, 'application/xml', f'<PTZPresetList version="2.0" xmlns="http://www.hikvision.com/ver20/XMLSchema">{items}</PTZPresetList>'
            log(name, f'PTZ {method} {what} {body.decode()[:200]}')
            return 200, 'application/xml', '<ResponseStatus version="2.0"><statusCode>1</statusCode><statusString>OK</statusString></ResponseStatus>'
        if '/ISAPI/PTZCtrl/' in p:
            return 404, 'application/xml', '<ResponseStatus><statusCode>4</statusCode><statusString>Invalid Operation</statusString></ResponseStatus>'
        return 404, 'text/plain', 'not found'
    Http(name, ip, 80, handler)


# ---------------------------------------------------------------- XMeye (DVRIP)
def sofia(pw):
    h = hashlib.md5(pw.encode()).digest()
    chars = '0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz'
    return ''.join(chars[(h[i] + h[i + 1]) % 62] for i in range(0, 16, 2))


def xm_frames():
    """Кадры в упаковке XMeye: I — 00 00 01 FC (16 байт), P — 00 00 01 FD (8 байт)."""
    out = []
    for au in AUS:
        nals = au
        if au_is_key(au) and not any((n[0] & 0x1f) == 7 for n in au):
            nals = [SPS, PPS] + au
        es = b''.join(b'\x00\x00\x00\x01' + n for n in nals)
        if au_is_key(au):
            hdr = b'\x00\x00\x01\xfc' + bytes([2, 25, 640 // 8, 360 // 8]) + struct.pack('<I', 0) + struct.pack('<I', len(es))
        else:
            hdr = b'\x00\x00\x01\xfd' + struct.pack('<I', len(es))
        out.append(hdr + es)
    return out


XM_FRAMES = xm_frames()


def xmeye_device(ip, channels=4, onvif_port=8899, download=True):
    name = 'xmeye@' + ip

    def rtsp_ok(path, q):
        m = re.fullmatch(r'/user=([^&_]+)[&_]password=([^&_]*)[&_]channel=(\d+)[&_]stream=([01])\.sdp', path)
        return bool(m) and m.group(1) == USER and m.group(2) == PASS and 1 <= int(m.group(3)) <= channels
    RtspServer(name, ip, 554, rtsp_ok, auth=None)
    srv = socket.socket(); srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind((ip, 34567)); srv.listen(16)

    def send(c, sid, seq, msgid, payload):
        if isinstance(payload, dict):
            payload = json.dumps(payload).encode() + b'\x0a\x00'
        c.sendall(struct.pack('<BB2xII2xHI', 0xff, 1, sid, seq, msgid, len(payload)) + payload)

    def client(c):
        sid = random.randint(1, 0x7fffffff); logged = False; buf = b''
        try:
            while True:
                while len(buf) < 20:
                    d = c.recv(65536)
                    if not d: return
                    buf += d
                head, ver, s, seq, msgid, ln = struct.unpack('<BB2xII2xHI', buf[:20])
                while len(buf) < 20 + ln:
                    buf += c.recv(65536)
                body = buf[20:20 + ln].rstrip(b'\x00\n'); buf = buf[20 + ln:]
                j = json.loads(body) if body.startswith(b'{') else {}
                log(name, f'DVRIP {msgid} {json.dumps(j, ensure_ascii=False)[:160] if msgid != 1000 else "login " + j.get("UserName", "")}')
                if msgid == 1000:
                    ok = j.get('UserName') == USER and j.get('PassWord') == sofia(PASS)
                    logged = ok
                    send(c, sid, seq, 1001, {'Ret': 100 if ok else 203, 'SessionID': f'0x{sid:08X}', 'AliveInterval': 20,
                                             'ChannelNum': channels, 'DeviceType ': 'DVR', 'ExtraChannel': 0})
                    continue
                if not logged:
                    send(c, sid, seq, msgid + 1, {'Ret': 205}); continue
                if msgid == 1006:
                    send(c, sid, seq, 1007, {'Ret': 100, 'Name': 'KeepAlive'})
                elif msgid == 1020:
                    send(c, sid, seq, 1021, {'Ret': 100, 'Name': 'SystemInfo', 'SystemInfo': {
                        'HardWare': 'HI3520D_V300', 'DeviceModel': 'AHB7004T-LM', 'SerialNo': '0123456789abcdef',
                        'SoftWareVersion': 'V4.02.R11.A6420144.10001.130000', 'VideoInChannel': channels, 'DigChannel': 0}})
                elif msgid == 1048:
                    send(c, sid, seq, 1049, {'Ret': 100, 'Name': 'ChannelTitle', 'ChannelTitle': [f'CAM0{i + 1}' for i in range(channels)]})
                elif msgid == 1440:
                    q = j['OPFileQuery']; ch = q['Channel'] + 1
                    begin = datetime.datetime.strptime(q['BeginTime'], '%Y-%m-%d %H:%M:%S')
                    end = datetime.datetime.strptime(q['EndTime'], '%Y-%m-%d %H:%M:%S')
                    files = []
                    date = begin.date()
                    while date <= end.date() and len(files) < 64:
                        for a, e, k in day_segments(date, ch):
                            for mi in range(0, 60, 15):  # файлы по 15 минут
                                fa = a + datetime.timedelta(minutes=mi); fe = fa + datetime.timedelta(minutes=14, seconds=59)
                                if fe >= begin and fa <= end:
                                    files.append({'BeginTime': f'{fa:%Y-%m-%d %H:%M:%S}', 'EndTime': f'{fe:%Y-%m-%d %H:%M:%S}',
                                                  'DiskNo': 0, 'SerialNo': 0, 'FileLength': '0x00001000',
                                                  'FileName': f'/idea0/{fa:%Y-%m-%d}/{ch:03}/{fa:%H.%M.%S}-{fe:%H.%M.%S}[{"M" if k == "Motion" else "R"}][@{ch}][0].h264'})
                        date += datetime.timedelta(days=1)
                    if not files:
                        send(c, sid, seq, 1441, {'Ret': 119, 'Name': 'OPFileQuery'})
                    else:
                        send(c, sid, seq, 1441, {'Ret': 100, 'Name': 'OPFileQuery', 'OPFileQuery': files[:64]})
                elif msgid == 1424:
                    param = j['OPPlayBack']['Parameter']
                    ch = param['Channel'] + 1
                    valid = (param['PlayMode'] == 'ByName' and f'/{ch:03}/' in param['FileName']) or (
                        param['PlayMode'] == 'ByTime' and ch == 1)
                    send(c, sid, seq, 1425, {'Ret': 100 if valid else 119, 'Name': 'OPPlayBack'})
                elif msgid == 1420:
                    act = j.get('OPPlayBack', {}).get('Action')
                    if act == 'DownloadStart' and not download:
                        send(c, sid, seq, 1421, {'Ret': 119, 'Name': 'OPPlayBack'})
                        continue
                    send(c, sid, seq, 1421, {'Ret': 100, 'Name': 'OPPlayBack'})
                    if act in ('Start', 'DownloadStart'):
                        def stream(fast=act == 'DownloadStart'):
                            t0 = time.time()
                            try:
                                for i in range(25 * 30):  # 30 с записи, чуть быстрее реального времени
                                    send(c, sid, 0, 1426, XM_FRAMES[i % len(XM_FRAMES)])
                                    dt = 0 if fast else t0 + i / 40.0 - time.time()
                                    if dt > 0: time.sleep(dt)
                                send(c, sid, 0, 1426, b'')
                            except Exception:
                                pass
                        threading.Thread(target=stream, daemon=True).start()
                else:
                    send(c, sid, seq, msgid + 1, {'Ret': 100})
        except Exception as e:
            log(name, f'DVRIP closed: {e}')
        finally:
            c.close()

    def loop():
        while True:
            c, _ = srv.accept()
            threading.Thread(target=client, args=(c,), daemon=True).start()
    threading.Thread(target=loop, daemon=True).start()
    if onvif_port:
        onvif_device(ip, onvif_port, 'Xiongmai', 'XM530', channels, lambda ch, s: f'/user={USER}&password={PASS}&channel={ch}&stream={s}.sdp', name='xmeye-onvif')


# ---------------------------------------------------------------- ONVIF
SOAP = ('<?xml version="1.0" encoding="UTF-8"?><s:Envelope xmlns:s="http://www.w3.org/2003/05/soap-envelope" '
        'xmlns:tt="http://www.onvif.org/ver10/schema" xmlns:tds="http://www.onvif.org/ver10/device/wsdl" '
        'xmlns:trt="http://www.onvif.org/ver10/media/wsdl" xmlns:tse="http://www.onvif.org/ver10/search/wsdl" '
        'xmlns:tev="http://www.onvif.org/ver10/events/wsdl" xmlns:wsnt="http://docs.oasis-open.org/wsn/b-2" '
        'xmlns:wsa="http://www.w3.org/2005/08/addressing" xmlns:tns1="http://www.onvif.org/ver10/topics" '
        'xmlns:tptz="http://www.onvif.org/ver20/ptz/wsdl"><s:Body>%s</s:Body></s:Envelope>')


def fault(text):
    return 400, 'application/soap+xml', SOAP % (f'<s:Fault><s:Code><s:Value>s:Sender</s:Value><s:Subcode><s:Value>ter:NotAuthorized</s:Value>'
                                               f'</s:Subcode></s:Code><s:Reason><s:Text xml:lang="en">{text}</s:Text></s:Reason></s:Fault>')


def utc(t):
    return t.astimezone(datetime.timezone.utc).strftime('%Y-%m-%dT%H:%M:%SZ')


def onvif_device(ip, port, manufacturer, model, channels, rtsp_path, name=None, rtsp_port=554, ptz=False, search=True):
    name = name or f'onvif@{ip}:{port}'
    base = f'http://{ip}:{port}/onvif'
    subs = {}

    def ws_ok(b):
        m = re.search(rb'<[^>]*Username>([^<]*)<', b)
        if not m: return False
        pw = re.search(rb'<[^>]*Password[^>]*>([^<]*)<', b).group(1)
        nonce = base64.b64decode(re.search(rb'<[^>]*Nonce[^>]*>([^<]*)<', b).group(1))
        created = re.search(rb'<[^>]*Created[^>]*>([^<]*)<', b).group(1)
        exp = base64.b64encode(hashlib.sha1(nonce + created + PASS.encode()).digest())
        return m.group(1).decode() == USER and pw == exp

    def handler(method, path, body, req):
        m = re.search(rb'<s:Body[^>]*>\s*<(?:\w+:)?(\w+)', body) or re.search(rb'Body>\s*<(?:\w+:)?(\w+)', body)
        act = m.group(1).decode() if m else '?'
        log(name, f'ONVIF {path} {act}')
        if act == 'GetSystemDateAndTime':
            n = datetime.datetime.now(datetime.timezone.utc)
            return 200, 'application/soap+xml', SOAP % (
                f'<tds:GetSystemDateAndTimeResponse><tds:SystemDateAndTime><tt:DateTimeType>NTP</tt:DateTimeType><tt:UTCDateTime>'
                f'<tt:Time><tt:Hour>{n.hour}</tt:Hour><tt:Minute>{n.minute}</tt:Minute><tt:Second>{n.second}</tt:Second></tt:Time>'
                f'<tt:Date><tt:Year>{n.year}</tt:Year><tt:Month>{n.month}</tt:Month><tt:Day>{n.day}</tt:Day></tt:Date></tt:UTCDateTime>'
                f'</tds:SystemDateAndTime></tds:GetSystemDateAndTimeResponse>')
        if not ws_ok(body):
            log(name, f'ONVIF {act}: не авторизован')
            return fault('Sender not authorized')
        if act == 'GetCapabilities':
            ext = f'<tt:Extension><tt:Search><tt:XAddr>{base}/search_service</tt:XAddr></tt:Search></tt:Extension>' if search else ''
            ptzx = f'<tt:PTZ><tt:XAddr>{base}/ptz_service</tt:XAddr></tt:PTZ>' if ptz else ''
            return 200, 'application/soap+xml', SOAP % (
                f'<tds:GetCapabilitiesResponse><tds:Capabilities><tt:Device><tt:XAddr>{base}/device_service</tt:XAddr></tt:Device>'
                f'<tt:Events><tt:XAddr>{base}/event_service</tt:XAddr></tt:Events>'
                f'<tt:Media><tt:XAddr>{base}/media_service</tt:XAddr></tt:Media>{ptzx}{ext}</tds:Capabilities></tds:GetCapabilitiesResponse>')
        if act == 'GetServices':
            sv = [('http://www.onvif.org/ver10/device/wsdl', 'device_service'), ('http://www.onvif.org/ver10/media/wsdl', 'media_service'),
                  ('http://www.onvif.org/ver10/events/wsdl', 'event_service')]
            if search: sv.append(('http://www.onvif.org/ver10/search/wsdl', 'search_service'))
            if ptz: sv.append(('http://www.onvif.org/ver20/ptz/wsdl', 'ptz_service'))
            items = ''.join(f'<tds:Service><tds:Namespace>{ns}</tds:Namespace><tds:XAddr>{base}/{p}</tds:XAddr>'
                            f'<tds:Version><tt:Major>2</tt:Major><tt:Minor>60</tt:Minor></tds:Version></tds:Service>' for ns, p in sv)
            return 200, 'application/soap+xml', SOAP % f'<tds:GetServicesResponse>{items}</tds:GetServicesResponse>'
        if act == 'GetDeviceInformation':
            return 200, 'application/soap+xml', SOAP % (
                f'<tds:GetDeviceInformationResponse><tds:Manufacturer>{manufacturer}</tds:Manufacturer><tds:Model>{model}</tds:Model>'
                f'<tds:FirmwareVersion>1.0.0</tds:FirmwareVersion><tds:SerialNumber>SN{port}{ip[-2:]}</tds:SerialNumber>'
                f'<tds:HardwareId>HW1</tds:HardwareId></tds:GetDeviceInformationResponse>')
        if act == 'GetProfiles':
            items = ''
            for ch in range(1, channels + 1):
                for s, (w, h) in enumerate([(1920, 1080), (640, 360)]):
                    items += (f'<trt:Profiles token="ch{ch}_{s}" fixed="true"><tt:Name>ch{ch}_{s}</tt:Name>'
                              f'<tt:VideoSourceConfiguration token="vsc{ch}"><tt:Name>vsc</tt:Name><tt:UseCount>2</tt:UseCount>'
                              f'<tt:SourceToken>VideoSource_{ch}</tt:SourceToken><tt:Bounds x="0" y="0" width="{w}" height="{h}"/></tt:VideoSourceConfiguration>'
                              f'<tt:VideoEncoderConfiguration token="vec{ch}{s}"><tt:Name>v</tt:Name><tt:UseCount>1</tt:UseCount>'
                              f'<tt:Encoding>H264</tt:Encoding><tt:Resolution><tt:Width>{w}</tt:Width><tt:Height>{h}</tt:Height></tt:Resolution>'
                              f'</tt:VideoEncoderConfiguration>'
                              + (f'<tt:PTZConfiguration token="ptz1"><tt:Name>ptz</tt:Name><tt:UseCount>1</tt:UseCount><tt:NodeToken>n1</tt:NodeToken></tt:PTZConfiguration>' if ptz and ch == 1 else '')
                              + '</trt:Profiles>')
            return 200, 'application/soap+xml', SOAP % f'<trt:GetProfilesResponse>{items}</trt:GetProfilesResponse>'
        if act == 'GetStreamUri':
            tok = re.search(rb'ProfileToken>([^<]+)<', body).group(1).decode()
            ch, s = int(tok[2:].split('_')[0]), int(tok.split('_')[1])
            uri = f'rtsp://{ip}:{rtsp_port}' + rtsp_path(ch, s)
            return 200, 'application/soap+xml', SOAP % (
                f'<trt:GetStreamUriResponse><trt:MediaUri><tt:Uri>{uri.replace("&", "&amp;")}</tt:Uri><tt:InvalidAfterConnect>false</tt:InvalidAfterConnect>'
                f'<tt:InvalidAfterReboot>false</tt:InvalidAfterReboot><tt:Timeout>PT0S</tt:Timeout></trt:MediaUri></trt:GetStreamUriResponse>')
        # --- Поиск записей (Profile G)
        if act == 'FindRecordings':
            return 200, 'application/soap+xml', SOAP % '<tse:FindRecordingsResponse><tse:SearchToken>rec-search</tse:SearchToken></tse:FindRecordingsResponse>'
        if act == 'GetRecordingSearchResults':
            today = datetime.datetime.now()
            items = ''.join(f'<tt:RecordingInformation><tt:RecordingToken>Record_{ch:03d}</tt:RecordingToken><tt:Source><tt:SourceId>VideoSource_{ch}</tt:SourceId>'
                            f'<tt:Name>Cam{ch}</tt:Name><tt:Location/><tt:Description/><tt:Address/></tt:Source>'
                            f'<tt:EarliestRecording>{utc(today - datetime.timedelta(days=7))}</tt:EarliestRecording>'
                            f'<tt:LatestRecording>{utc(today)}</tt:LatestRecording><tt:Content/><tt:RecordingStatus>Recording</tt:RecordingStatus>'
                            f'</tt:RecordingInformation>' for ch in range(1, channels + 1))
            return 200, 'application/soap+xml', SOAP % (f'<tse:GetRecordingSearchResultsResponse><tse:ResultList><tt:SearchState>Completed</tt:SearchState>'
                                                        f'{items}</tse:ResultList></tse:GetRecordingSearchResultsResponse>')
        if act == 'FindEvents':
            st = re.search(rb'StartPoint>([^<]+)<', body).group(1).decode()
            rec = re.search(rb'IncludedRecordings[^>]*>([^<]+)<', body).group(1).decode()
            subs['ev'] = (st, rec)
            return 200, 'application/soap+xml', SOAP % '<tse:FindEventsResponse><tse:SearchToken>ev-search</tse:SearchToken></tse:FindEventsResponse>'
        if act == 'GetEventSearchResults':
            st, rec = subs.get('ev', ('', 'Record_001'))
            start = datetime.datetime.strptime(st, '%Y-%m-%dT%H:%M:%SZ').replace(tzinfo=datetime.timezone.utc).astimezone()
            ch = int(re.search(r'(\d+)$', rec).group(1))
            res = ''
            for a, e, k in day_segments(start.date(), ch):
                for t, present in ((a, 'true'), (e, 'false')):
                    res += (f'<tt:Result><tt:RecordingToken>{rec}</tt:RecordingToken><tt:TrackToken>VIDEO001</tt:TrackToken>'
                            f'<tt:Time>{utc(t.astimezone())}</tt:Time><tt:Event><wsnt:Topic Dialect="http://www.onvif.org/ver10/tev/topicExpression/ConcreteSet">'
                            f'tns1:RecordingHistory/Track/State</wsnt:Topic><wsnt:Message><tt:Message UtcTime="{utc(t.astimezone())}"><tt:Source>'
                            f'<tt:SimpleItem Name="RecordingToken" Value="{rec}"/></tt:Source><tt:Data><tt:SimpleItem Name="IsDataPresent" Value="{present}"/>'
                            f'</tt:Data></tt:Message></wsnt:Message></tt:Event><tt:StartStateEvent>false</tt:StartStateEvent></tt:Result>')
            return 200, 'application/soap+xml', SOAP % (f'<tse:GetEventSearchResultsResponse><tse:ResultList><tt:SearchState>Completed</tt:SearchState>'
                                                        f'{res}</tse:ResultList></tse:GetEventSearchResultsResponse>')
        if act == 'EndSearch':
            return 200, 'application/soap+xml', SOAP % '<tse:EndSearchResponse><tse:Endpoint>2026-01-01T00:00:00Z</tse:Endpoint></tse:EndSearchResponse>'
        # --- События
        if act == 'CreatePullPointSubscription':
            n = datetime.datetime.now(datetime.timezone.utc)
            return 200, 'application/soap+xml', SOAP % (
                f'<tev:CreatePullPointSubscriptionResponse><tev:SubscriptionReference><wsa:Address>{base}/subscription_1</wsa:Address>'
                f'</tev:SubscriptionReference><wsnt:CurrentTime>{utc(n)}</wsnt:CurrentTime><wsnt:TerminationTime>{utc(n + datetime.timedelta(seconds=120))}'
                f'</wsnt:TerminationTime></tev:CreatePullPointSubscriptionResponse>')
        if act == 'PullMessages':
            if b'<wsa:To>' not in body and b'To>' not in body:
                log(name, 'PullMessages без WS-Addressing To')
            time.sleep(1)
            phase = int(time.time()) // 6 % 2 == 0  # 6 с движение, 6 с нет
            n = datetime.datetime.now(datetime.timezone.utc)
            msg = (f'<wsnt:NotificationMessage><wsnt:Topic Dialect="http://www.onvif.org/ver10/tev/topicExpression/ConcreteSet">'
                   f'tns1:RuleEngine/CellMotionDetector/Motion</wsnt:Topic><wsnt:Message><tt:Message UtcTime="{utc(n)}" PropertyOperation="Changed">'
                   f'<tt:Source><tt:SimpleItem Name="VideoSourceConfigurationToken" Value="VideoSource_1"/><tt:SimpleItem Name="Rule" Value="MyMotion"/></tt:Source>'
                   f'<tt:Data><tt:SimpleItem Name="IsMotion" Value="{"true" if phase else "false"}"/></tt:Data></tt:Message></wsnt:Message></wsnt:NotificationMessage>')
            return 200, 'application/soap+xml', SOAP % (f'<tev:PullMessagesResponse><tev:CurrentTime>{utc(n)}</tev:CurrentTime>'
                                                        f'<tev:TerminationTime>{utc(n + datetime.timedelta(seconds=60))}</tev:TerminationTime>{msg}</tev:PullMessagesResponse>')
        if act in ('Renew', 'Unsubscribe'):
            return 200, 'application/soap+xml', SOAP % f'<wsnt:{act}Response/>'
        # --- PTZ
        if act == 'GetPresets':
            items = ''.join(f'<tptz:Preset token="{i}"><tt:Name>Точка {i}</tt:Name></tptz:Preset>' for i in (1, 2, 3))
            return 200, 'application/soap+xml', SOAP % f'<tptz:GetPresetsResponse>{items}</tptz:GetPresetsResponse>'
        if act in ('ContinuousMove', 'Stop', 'GotoPreset', 'SetPreset', 'RelativeMove', 'AbsoluteMove'):
            log(name, f'PTZ {act}: {body.decode(errors="ignore")[-260:]}')
            extra = '<tptz:PresetToken>4</tptz:PresetToken>' if act == 'SetPreset' else ''
            return 200, 'application/soap+xml', SOAP % f'<tptz:{act}Response>{extra}</tptz:{act}Response>'
        return 400, 'application/soap+xml', SOAP % '<s:Fault><s:Code><s:Value>s:Receiver</s:Value></s:Code><s:Reason><s:Text>not implemented</s:Text></s:Reason></s:Fault>'
    Http(name, ip, port, handler, digest=False)


# ---------------------------------------------------------------- RTSP-только (проверка шаблонов адресов)
def rtsp_only(ip, name, patterns, port=554, auth='digest', http80=True):
    regs = [re.compile(p) for p in patterns]

    def ok(path, q):
        full = path + ('?' + q if q else '')
        return any(r.fullmatch(full) or r.fullmatch(path) for r in regs)
    RtspServer(name + '@' + ip, ip, port, ok, auth)
    if http80:
        Http(name + '@' + ip, ip, 80, lambda m, p, b, r: (404, 'text/plain', 'no api'))


DEVICES = {}


# ---------------------------------------------------------------- Сервер ЕЦХД, 2-й тип интеграции (регламент ДИТ, прил. 3, разд. 9)
def echd_device(ip):
    name = 'echd@' + ip
    cams = [(1436032739073932, 1, 'Вход'), (54344202566252, 2, 'Парковка'), (2119062008322342, 3, 'Коридор')]
    ids = {str(c[0]) for c in cams}

    def rtsp_ok(path, q):
        m = re.fullmatch(r'/liveurl/(\d+)/?', path)
        if m: return m.group(1) in ids
        m = re.fullmatch(r'/archiveurl/(\d+)/(\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d)-(\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d)/?', path)
        if m:
            log(name, f'RTSP архив камеры {m.group(1)} с {m.group(2)} по {m.group(3)} (UTC)')
            return m.group(1) in ids
        return False
    RtspServer(name, ip, 555, rtsp_ok)

    def handler(method, path, body, req):
        u = urllib.parse.urlsplit(path)
        q = dict(urllib.parse.parse_qsl(u.query))
        if u.path == '/getcameras':
            return 200, 'application/json', json.dumps({'cameras': [
                {'channel': str(c[1]), 'channel_name': c[2], 'id': str(c[0]), 'status': 'working'} for c in cams]}, ensure_ascii=False)
        cid = q.get('cameraid', '')
        if u.path in ('/getliveurl', '/getarchiveurl', '/getarchiveranges') and cid not in ids:
            return 404, 'application/json', json.dumps({'error': 'camera not found'})
        if u.path == '/getliveurl':
            return 200, 'application/json', json.dumps({'rtspurl': f'rtsp://{ip}:555/liveurl/{cid}/'})
        if u.path == '/getarchiveranges':
            # записи: сегодня 00:00–03:00 и 08:00–сейчас (UNIX-секунды)
            t0 = datetime.datetime.combine(datetime.date.today(), datetime.time(0, 0))
            r = [(t0, t0 + datetime.timedelta(hours=3)), (t0 + datetime.timedelta(hours=8), datetime.datetime.now())]
            return 200, 'application/json', json.dumps({'cameraid': cid, 'ranges': [
                {'from': int(a.timestamp()), 'to': int(b.timestamp())} for a, b in r]})
        if u.path == '/getarchiveurl':
            log(name, f'getarchiveurl {cid} {q.get("fromdatetime")} .. {q.get("todatetime")}')
            # строгий сервер: конец в будущем или начало вне записи — 404
            fr = datetime.datetime.strptime(q.get('fromdatetime', ''), '%Y-%m-%dT%H:%M:%S').replace(tzinfo=datetime.timezone.utc)
            to = datetime.datetime.strptime(q.get('todatetime', ''), '%Y-%m-%dT%H:%M:%S').replace(tzinfo=datetime.timezone.utc)
            t0 = datetime.datetime.combine(datetime.date.today(), datetime.time(0, 0)).astimezone()
            rec = [(t0, t0 + datetime.timedelta(hours=3)), (t0 + datetime.timedelta(hours=8), datetime.datetime.now().astimezone())]
            if to > datetime.datetime.now(datetime.timezone.utc) or not any(a <= fr < b for a, b in rec):
                log(name, 'getarchiveurl 404 (конец в будущем или начало вне записи)')
                return 404, 'application/json', json.dumps({'error': 'no archive'})
            return 200, 'application/json', json.dumps(
                {'rtspurl': f'rtsp://{ip}:555/archiveurl/{cid}/{q.get("fromdatetime")}-{q.get("todatetime")}/'})
        return 404, 'text/plain', 'not found'
    Http(name, ip, 80, handler, digest=False)


# ---------------------------------------------------------------- HiChip / CamHi (карта памяти по HTTP)
def hichip_files(day):
    """Записи суток: каждые 10 минут файл на 2 минуты (P — по расписанию, каждый третий — A, тревога)."""
    out = []
    for h in range(24):
        if h in (3, 4):
            continue
        for m in range(0, 60, 10):
            a = datetime.datetime.combine(day, datetime.time(h, m, 0))
            b = a + datetime.timedelta(minutes=2)
            kind = 'A' if (h * 6 + m // 10) % 3 == 0 else 'P'
            out.append(f'{kind}{a:%y%m%d}_{a:%H%M%S}_{b:%H%M%S}.264')
    return out


def hichip_file(name):
    """Файл HXVS: заголовок 16 байт, кадры HXVF (16 байт: метка, размер, время мс, номер) + Annex B; звук HXAF."""
    a = datetime.datetime.strptime(name[1:14], '%y%m%d_%H%M%S')
    b = datetime.datetime.strptime(name[1:7] + '_' + name[15:21], '%y%m%d_%H%M%S')
    frames = int((b - a).total_seconds() * 25)
    out = bytearray(b'HXVS' + struct.pack('<III', 640, 360, 0))
    base = random.randint(1000, 100000000)  # время кадров — с произвольного начала (у камеры — от включения)
    for i in range(frames):
        au = AUS[i % len(AUS)]
        nals = au
        if au_is_key(au) and not any((n[0] & 0x1f) == 7 for n in au):
            nals = [SPS, PPS] + au
        es = b''.join(b'\x00\x00\x00\x01' + n for n in nals)
        ts = base + i * 40
        out += b'HXVF' + struct.pack('<III', len(es), ts, i) + es
        if i % 2 == 0:  # звук G.711 a-law 8 кГц: 4 байта подзаголовка + 640 байт на 80 мс (8 байт на 1 мс)
            aud = b'\x00\x01\x50\x00' + b'\xd5' * 640
            out += b'HXAF' + struct.pack('<III', len(aud), ts, 0) + aud
    return bytes(out)


def hichip_device(ip):
    name = 'hichip@' + ip
    RtspServer(name, ip, 554, lambda path, q: path in ('/11', '/12'))
    cache = {}

    def listing(path, entries):
        links = ''.join(f'<a href="{e}">{e}</a><br>' for e in entries)
        return 200, 'text/html', f'<html><body><h1>Index of {path}</h1><a href="../">../</a><br>{links}</body></html>'

    def handler(method, path, body, req):
        p = urllib.parse.unquote(path.split('?')[0])
        if p == '/sd/':
            today = datetime.date.today()
            return listing(p, [f'{today - datetime.timedelta(days=d):%Y%m%d}/' for d in (1, 0)])
        m = re.fullmatch(r'/sd/(\d{8})/', p)
        if m:
            return listing(p, ['record000/'])
        m = re.fullmatch(r'/sd/(\d{8})/record000/', p)
        if m:
            day = datetime.datetime.strptime(m.group(1), '%Y%m%d').date()
            return listing(p, hichip_files(day) if day >= datetime.date.today() - datetime.timedelta(days=1) else [])
        m = re.fullmatch(r'/sd/(\d{8})/record000/([AP]\d{6}_\d{6}_\d{6}\.264)', p)
        if m:
            if m.group(2) not in cache:
                cache.clear()
                cache[m.group(2)] = hichip_file(m.group(2))
            return 200, 'application/octet-stream', cache[m.group(2)]
        return 404, 'text/plain', 'not found'
    Http(name, ip, 80, handler, basic=True)


def main():
    # Сетевые регистраторы / камеры с API
    hik_device('127.0.0.11', 4)
    xmeye_device('127.0.0.12', 4, onvif_port=8899)
    # Uniview NVR: ONVIF на 80, свои адреса RTSP и архив /c<ch>/b<unix>/e<unix>/replay/
    onvif_device('127.0.0.13', 80, 'Uniview', 'NVR301-08S2-P8', 8, lambda ch, s: f'/unicast/c{ch}/s{s}/live', name='uniview')
    rtsp_only('127.0.0.13', 'uniview', [r'/unicast/c[1-8]/s[01]/live', r'/c[1-8]/b\d{10}/e\d{10}/replay/?'], http80=False)
    # Безымянная ONVIF-камера с ONVIF на 8899 (как XMeye) и PTZ
    onvif_device('127.0.0.14', 8899, 'IPCAM', 'PTZ-2MP', 1, lambda ch, s: f'/onvif{s + 1}', name='onvif8899-ptz', ptz=True, search=False)
    rtsp_only('127.0.0.14', 'onvif8899', [r'/onvif[12]'], http80=False)
    # TP-Link VIGI NVR: ONVIF + live /live/<ch>/<1|2>/avm, архив /replay/<ch>/<s>/avm?starttime=…z
    onvif_device('127.0.0.15', 80, 'TP-Link', 'VIGI NVR1008H', 8, lambda ch, s: f'/live/{ch}/{s + 1}/avm', name='vigi')
    rtsp_only('127.0.0.15', 'vigi', [r'/live/[0-8]/[12]/avm', r'/replay/[1-8]/[12]/avm\?starttime=\d{8}t\d{6}z&endtime=\d{8}t\d{6}z'], http80=False)
    # TVT / Provision / Speco NVR
    onvif_device('127.0.0.16', 80, 'TVT', 'NVMS-9000', 8, lambda ch, s: f'/chID={ch}&streamType={"main" if s == 0 else "sub"}', name='tvt')
    rtsp_only('127.0.0.16', 'tvt', [r'/chID=[1-8]&streamType=(main|sub)(&linkType=tcp)?'], http80=False)
    # Milesight NVR
    onvif_device('127.0.0.17', 80, 'Milesight', 'MS-N5008-UC', 8, lambda ch, s: f'/ch_{1 if s == 0 else 4}{ch - 1:02d}', name='milesight')
    rtsp_only('127.0.0.17', 'milesight', [r'/ch_[14]0[0-7]'], http80=False)
    # Hanwha NVR
    onvif_device('127.0.0.18', 80, 'Hanwha Vision', 'XRN-820S', 8, lambda ch, s: f'/LiveChannel/{ch - 1}/media.smp/profile={1 if s == 0 else 3}', name='hanwha')
    rtsp_only('127.0.0.18', 'hanwha', [r'/LiveChannel/[0-7]/media\.smp(/profile=[123])?'], http80=False)
    # Raysharp (Swann, Annke, Zosi, Lorex новые) — без ONVIF-ответа на 80
    rtsp_only('127.0.0.19', 'raysharp', [r'/ch0[1-8]/[01]'])
    # Камеры со статическими адресами (только RTSP): проверка шаблонов профилей программы
    statics = {
        '127.0.0.31': ('activecam', [r'/streaming/video[01]']),
        '127.0.0.32': ('beward', [r'/h264', r'/h264_2']),
        '127.0.0.33': ('beward_b', [r'/av0_[01]']),
        '127.0.0.34': ('polyvision', [r'/live/(main|sub)']),
        '127.0.0.35': ('optimus_p', [r'/[12]']),
        '127.0.0.36': ('satvision', [r'/live/ch00_[01]']),
        '127.0.0.37': ('milesight', [r'/main', r'/sub']),
        '127.0.0.38': ('tvt', [r'/profile[12]']),
        '127.0.0.39': ('reolink', [r'/h264Preview_01_(main|sub)']),
        '127.0.0.40': ('tplink', [r'/stream[12]']),
        '127.0.0.41': ('axis', [r'/axis-media/media\.amp\?camera=1(&resolution=640x360)?']),
        '127.0.0.42': ('vivotek', [r'/live1s[12]\.sdp']),
        '127.0.0.43': ('bosch', [r'/rtsp_tunnel\?inst=[12]']),
        '127.0.0.44': ('grandstream', [r'/0', r'/4']),
        '127.0.0.47': ('trassir', [r'/live/(main|sub)']),
        '127.0.0.48': ('hikvision_old', [r'/h264/ch1/(main|sub)/av_stream']),
        '127.0.0.51': ('tvt_nvr', [r'/chID=1&streamType=(main|sub)']),
        '127.0.0.52': ('milesight_nvr', [r'/ch_[14]00']),
        '127.0.0.53': ('hanwha_nvr', [r'/LiveChannel/0/media\.smp/profile=[13]']),
        '127.0.0.54': ('pelco', [r'/stream[12]']),
        '127.0.0.55': ('hanwha', [r'/profile[23]/media\.smp']),
        '127.0.0.56': ('raysharp', [r'/ch01/[01]']),
    }
    for ip, (n, pats) in statics.items():
        rtsp_only(ip, n, pats)
    rtsp_only('127.0.0.45', 'foscam', [r'/video(Main|Sub)'], port=88, http80=False)
    rtsp_only('127.0.0.46', 'vstarcam', [r'/tcp/av0_[01]'], port=10554)
    # Камеры без профиля: общие адреса из подбора (yi-hack / многие OEM; OEM «Xiaomi» Anits)
    rtsp_only('127.0.0.59', 'generic-ch0', [r'/ch0_[01]\.h264'])
    rtsp_only('127.0.0.66', 'generic-ovf', [r'/cgi-bin/rtspStreamOvf/[01]'])
    echd_device('127.0.0.67')  # сервер ЕЦХД 2-го типа: getcameras / getliveurl / getarchiveranges / getarchiveurl
    hichip_device('127.0.0.58')  # HiChip / CamHi: RTSP /11 /12, карта памяти /sd/…/record000/*.264
    nokey = RtspServer('nokey@127.0.0.57', '127.0.0.57', 554, lambda p, q: p == '/nokey')
    nokey.nokey = True
    log('emu', 'запущено')
    print('emu ready', flush=True)
    while True:
        time.sleep(3600)


if __name__ == '__main__':
    main()
