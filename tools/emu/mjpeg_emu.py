# Имитатор старой HTTP-камеры с MJPEG (TRENDnet TV-IP121W и подобные: без RTSP и ONVIF).
# Запуск: python mjpeg_emu.py [адрес=127.0.0.21] [порт=80]   логин admin / пароль Test12345 (Basic)
# Адреса: /cgi/mjpg/mjpg.cgi, /cgi/mjpg/mjpeg.cgi, /video.cgi, /mjpeg.cgi — поток MJPEG,
#         /cgi/jpg/image.cgi, /image.jpg — один кадр, /cgi/audio/audio.cgi — звук (WAV PCM 8 кГц, тон 440 Гц).
# Третий аргумент — через запятую: wav0 — в заголовке WAV размер данных 0 (так делают некоторые прошивки), иначе 0x7FFFFFFF;
#   page — звук по нестандартному адресу /cgi/sound/live.cgi?ch=1, указанному только на странице просмотра
#   (/ → рамка view.htm → параметр апплета), как у камер, чей адрес звука программа узнаёт со страниц;
#   mp — звук кусками multipart (--myboundary, audio/basic μ-law, с Content-Length), как у настоящих TV-IP121W;
#   mpnolen — то же без Content-Length; mpwav — в каждой части свой WAV (PCM);
#   camserv / camservbe — как у живых TV-IP121W: части без Content-Type, свой заголовок 28 байт, PCM 16 бит LE / BE.
# ?b=dash — граница в заголовке уже с «--» (так делают некоторые прошивки); ?b=nocrlf — без пустой строки перед границей.
import base64, io, math, struct, sys, threading, time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from PIL import Image, ImageDraw

HOST = sys.argv[1] if len(sys.argv) > 1 else '127.0.0.21'
PORT = int(sys.argv[2]) if len(sys.argv) > 2 else 80
AUTH = 'Basic ' + base64.b64encode(b'admin:Test12345').decode()
STREAMS = ('/cgi/mjpg/mjpg.cgi', '/cgi/mjpg/mjpeg.cgi', '/video.cgi', '/mjpeg.cgi')
STILLS = ('/cgi/jpg/image.cgi', '/image.jpg')
OPTS = sys.argv[3].split(',') if len(sys.argv) > 3 else []
WAV0 = 'wav0' in OPTS
PAGE = 'page' in OPTS
AUDIO = '/cgi/sound/live.cgi' if PAGE else '/cgi/audio/audio.cgi'
MP = next((o for o in OPTS if o in ('mp', 'mpnolen', 'mpwav', 'camserv', 'camservbe')), None)


def audioop_ulaw(v):
    # PCM 16 бит → μ-law (G.711)
    sign = 0x80 if v < 0 else 0
    v = min(abs(v), 32635) + 0x84
    exp = 7
    while exp > 0 and not (v & (0x4000 >> (7 - exp))):
        exp -= 1
    mant = (v >> (exp + 3)) & 0x0F
    return ~(sign | (exp << 4) | mant) & 0xFF


def frame(n):
    im = Image.new('RGB', (640, 480), (30, 60, 90))
    d = ImageDraw.Draw(im)
    x = 40 + (n * 8) % 520
    d.rectangle([x, 200, x + 80, 260], fill=(240, 190, 60))
    d.text((20, 440), 'MJPEG DEMO %d' % n, fill=(255, 255, 255))
    b = io.BytesIO()
    im.save(b, 'JPEG', quality=70)
    return b.getvalue()


class H(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.0'  # как у старых камер: поток до закрытия соединения
    server_version = 'Camera Web Server'

    def log_message(self, *a):
        pass

    def do_GET(self):
        path, _, query = self.path.partition('?')
        if path not in STREAMS + STILLS + (AUDIO, '/', '/view.htm') or (path == AUDIO and PAGE and query != 'ch=1'):
            self.send_error(404)
            return
        if self.headers.get('Authorization') != AUTH:
            self.send_response(401)
            self.send_header('WWW-Authenticate', 'Basic realm="TV-IP121W"')
            self.send_header('Content-Length', '0')
            self.end_headers()
            return
        if path in ('/', '/view.htm'):
            body = b'<html><title>TV-IP121W</title></html>'
            if PAGE and path == '/':
                body = b'<html><title>TV-IP121W</title><frameset><frame src="view.htm"></frameset></html>'
            elif PAGE:
                body = (b'<html><script src="audio_ctl.js"></script><applet code="Viewer.class">'
                        b'<param name="AudioOn" value="1"><param name="AudioURL" value="/cgi/sound/live.cgi?ch=1">'
                        b'</applet></html>')
            self.send_response(200)
            self.send_header('Content-Type', 'text/html')
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        if path == AUDIO and MP:
            # Звук кусками multipart (как TRENDnet TV-IP1xx): по 0,1 с, граница --myboundary
            self.send_response(200)
            self.send_header('Content-Type', 'multipart/x-mixed-replace;boundary=--myboundary')
            self.end_headers()
            n = 0
            try:
                while True:
                    pcm = [int(8000 * math.sin(2 * math.pi * 440 * (n + i) / 8000)) for i in range(800)]
                    n += 800
                    if MP in ('camserv', 'camservbe'):
                        # Как у живой TV-IP121W: без Content-Type, заголовок 28 байт (счётчик, длина, 0x41, время),
                        # PCM 16 бит 8 кГц по 0,24 с
                        pcm = [int(8000 * math.sin(2 * math.pi * 440 * (n - 800 + i) / 8000)) for i in range(1920)]
                        n += 1920 - 800
                        body = b''.join(struct.pack('>h' if MP == 'camservbe' else '<h', v) for v in pcm)
                        body = struct.pack('<IIII', int(time.time() * 1000) & 0xFFFFFF, len(body), 0x41, int(time.time())) + b'\0' * 12 + body
                        self.wfile.write(b'--myboundary\r\nContent-Length: %d\r\n\r\n' % len(body) + body + b'\r\n')
                        self.wfile.flush()
                        time.sleep(0.24)
                        continue
                    if MP == 'mpwav':
                        body = b''.join(struct.pack('<h', v) for v in pcm)
                        body = (b'RIFF' + struct.pack('<I', len(body) + 36) + b'WAVEfmt ' +
                                struct.pack('<IHHIIHH', 16, 1, 1, 8000, 16000, 2, 16) + b'data' + struct.pack('<I', len(body)) + body)
                        ctype = 'audio/x-wav'
                    else:
                        body = bytes(audioop_ulaw(v) for v in pcm)
                        ctype = 'audio/basic'
                    hdr = '--myboundary\r\nContent-Type: %s\r\n' % ctype
                    if MP != 'mpnolen':
                        hdr += 'Content-Length: %d\r\n' % len(body)
                    self.wfile.write(hdr.encode() + b'\r\n' + body + b'\r\n')
                    self.wfile.flush()
                    time.sleep(0.1)
            except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError):
                pass
            return
        if path == AUDIO:
            self.send_response(200)
            self.send_header('Content-Type', 'audio/x-wav')
            self.end_headers()
            size = 0 if WAV0 else 0x7FFFFFFF
            hdr = b'RIFF' + struct.pack('<I', 0 if WAV0 else size + 36) + b'WAVEfmt ' +                 struct.pack('<IHHIIHH', 16, 1, 1, 8000, 16000, 2, 16) + b'data' + struct.pack('<I', size)
            n = 0
            try:
                self.wfile.write(hdr)
                while True:  # по 0,1 с, в темпе реального времени
                    pcm = b''.join(struct.pack('<h', int(8000 * math.sin(2 * math.pi * 440 * (n + i) / 8000))) for i in range(800))
                    n += 800
                    self.wfile.write(pcm)
                    self.wfile.flush()
                    time.sleep(0.1)
            except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError):
                pass
            return
        if path in STILLS:
            body = frame(0)
            self.send_response(200)
            self.send_header('Content-Type', 'image/jpeg')
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        dash = 'b=dash' in query
        nocrlf = 'b=nocrlf' in query
        bnd = '--video boundary--' if dash else 'video boundary--'
        self.send_response(200)
        self.send_header('Content-Type', 'multipart/x-mixed-replace;boundary=' + bnd)
        self.end_headers()
        n = 0
        try:
            while True:
                j = frame(n)
                sep = ('' if nocrlf or n == 0 else '\r\n') + ('' if dash else '--') + bnd + '\r\n'
                self.wfile.write(sep.encode() + b'Content-Type: image/jpeg\r\nContent-Length: %d\r\n\r\n' % len(j) + j)
                self.wfile.flush()
                n += 1
                time.sleep(0.1)
        except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError):
            pass


print('MJPEG emu on http://%s:%d' % (HOST, PORT), flush=True)
ThreadingHTTPServer((HOST, PORT), H).serve_forever()
