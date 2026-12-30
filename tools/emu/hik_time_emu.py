# Имитатор Hikvision-камеры для проверки толкования времени ISAPI: hik_time_emu.py <ip> <port> utc|local [bogus]
# bogus — отрезок начат 23.02.2004 (камера писала со сбитыми часами до NTP)
import sys, re, datetime, time
from http.server import BaseHTTPRequestHandler, HTTPServer
IP, PORT, MODE = sys.argv[1], int(sys.argv[2]), sys.argv[3]
OFF = datetime.timedelta(seconds=-time.timezone if not time.daylight else -time.altzone)
def nowl(): return datetime.datetime.now().replace(microsecond=0)
class H(BaseHTTPRequestHandler):
    def log_message(self, *a): print(self.command, self.path, flush=True)
    def send(self, body):
        b = body.encode(); self.send_response(200); self.send_header('Content-Type','application/xml')
        self.send_header('Content-Length', str(len(b))); self.end_headers(); self.wfile.write(b)
    def do_GET(self):
        if self.path == '/ISAPI/System/time':
            h = int(OFF.total_seconds()//3600)
            return self.send(f'<Time><timeMode>NTP</timeMode><localTime>{nowl():%Y-%m-%dT%H:%M:%S}+{h:02d}:00</localTime><timeZone>CST-{h}:00:00</timeZone></Time>')
        self.send_error(404)
    def do_POST(self):
        b = self.rfile.read(int(self.headers['Content-Length'])).decode()
        st, et = re.findall(r'<(?:startTime|endTime)>([^<]+)<', b)[:2]
        st = datetime.datetime.strptime(st[:19], '%Y-%m-%dT%H:%M:%S'); et = datetime.datetime.strptime(et[:19], '%Y-%m-%dT%H:%M:%S')
        # запись идёт непрерывно: последние 5 ч местного времени (одним отрезком)
        a, e = nowl() - datetime.timedelta(hours=5), nowl()
        if MODE == 'utc': a, e = a - OFF, e - OFF   # устройство живёт в UTC
        if 'bogus' in sys.argv[4:]: a = datetime.datetime(2004, 2, 23, 19, 51, 50)
        items = ''
        if a < et and e > st:
            items = f'<searchMatchItem><trackID>101</trackID><timeSpan><startTime>{a:%Y-%m-%dT%H:%M:%S}Z</startTime><endTime>{e:%Y-%m-%dT%H:%M:%S}Z</endTime></timeSpan><mediaSegmentDescriptor><playbackURI>rtsp://10.0.0.5/Streaming/tracks/101/?starttime={a:%Y%m%dt%H%M%S}z&amp;endtime={e:%Y%m%dt%H%M%S}z&amp;name=00010000044000000&amp;size=262144000</playbackURI></mediaSegmentDescriptor><metadataMatches><metadataDescriptor>recordType.meta.std-cgi.com/CMR</metadataDescriptor></metadataMatches></searchMatchItem>'
        self.send(f'<CMSearchResult><responseStatusStrg>OK</responseStatusStrg><matchList>{items}</matchList></CMSearchResult>')
HTTPServer((IP, PORT), H).serve_forever()
