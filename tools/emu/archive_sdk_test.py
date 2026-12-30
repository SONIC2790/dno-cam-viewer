"""Проверка SDK и ExportJob. Аргумент — путь к собранному archive_sdk_test."""
import http.server, pathlib, subprocess, sys, tempfile, threading

import emu, struct

def dhav():
    data = bytearray()
    for i in range(50):
        frame = emu.XM_FRAMES[i % len(emu.XM_FRAMES)]
        key = frame[3] == 0xfc
        video = frame[16 if key else 8:]
        ext = bytes([0x80, 0, 80, 45, 0x81, 0, 8, 25])
        size = 32 + len(ext) + len(video)
        stamp = (26 << 26) | (12 << 22) | (17 << 17) | (10 << 12) | (i // 25)
        data += struct.pack('<4s4BIIIHBB', b'DHAV', 0xfd if key else 0xfc, 0, 11, 0,
                            i, size, stamp, i * 40, len(ext), 0)
        data += ext + video + struct.pack('<4sI', b'dhav', size)
    return data

class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        xml = self.rfile.read(int(self.headers['Content-Length']))
        if mode == 'hiklog':
            assert self.path == '/ISAPI/ContentMgmt/logSearch'
            pos = len(seen)
            assert f'<searchResultPostion>{pos}</searchResultPostion>'.encode() in xml
            seen.append('post')
            status = 'MORE' if not pos else 'OK'
            return self.data(f'<CMSearchResult><responseStatusStrg>{status}</responseStatusStrg><matchList><searchMatchItem><timeSpan><startTime>2026-01-02T03:04:0{5+pos}Z</startTime></timeSpan><channelID>2</channelID><metadataDescriptor>log.std-cgi.com/Alarm/VideoLoss</metadataDescriptor></searchMatchItem></matchList></CMSearchResult>'.encode())
        assert self.path == '/ISAPI/ContentMgmt/download' 
        assert b'name=abc&amp;size=100' in xml and b'dummy' not in xml and b'npt' not in xml
        seen.append('post')
        if mode == 'retry' and len(seen)==1:
            self.send_response(200)
            self.send_header('Content-Length', str(len(video)))
            self.end_headers()
            self.wfile.write(video[:1000])
            self.close_connection = True
            return
        if mode in ('fallback', 'reject'):
            self.send_error(404 if mode == 'fallback' else 403)
        else:
            self.data(video)

    def data(self, body):
        self.send_response(200)
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        seen.append(self.path)
        if mode in ('dahlog','badlog','cancelLog'):
            if 'action=startFind' in self.path:
                return self.data(b'token=123')
            if 'action=stopFind&token=123' in self.path:
                return self.data(b'OK')
            assert 'action=doFind&token=123' in self.path
            return self.data(b'Error' if mode=='badlog' else b'found=1\r\nitems[0].Time=2026-01-02 03:04:05\r\nitems[0].Type=VideoLoss\r\nitems[0].Detail.Channel=2\r\n')
        if self.path == '/fallback':
            return self.data(video)
        if mode == 'period':
            assert self.path == '/cgi-bin/loadfile.cgi?action=startLoad&channel=3&startTime=2026-01-02%2003:04:05&endTime=2026-01-02%2003:04:07&subtype=0'
        else:
            assert self.path == '/cgi-bin/RPC_Loadfile/mnt/dvr/test%20file.dav'
        if mode == 'dav':
            return self.data(dhav())
        if mode == 'broken':
            self.send_response(200)
            self.send_header('Content-Length', '1000')
            self.end_headers()
            self.wfile.write(b'abcd')
            self.close_connection = True
            return
        if mode == 'redirect':
            self.send_response(302)
            self.send_header('Location', '/fallback')
            self.end_headers()
        elif mode == 'denied' or (mode == 'digest' and 'Authorization' not in self.headers):
            self.send_response(401)
            self.send_header('WWW-Authenticate', 'Digest realm="local", nonce="test", qop="auth"')
            self.end_headers()
        else:
            if mode == 'digest':
                assert self.headers['Authorization'].startswith('Digest ')
            self.data(b'ab' if mode == 'short' else b'abcd')

with tempfile.TemporaryDirectory() as tmp, http.server.ThreadingHTTPServer(('127.0.0.1', 0), Handler) as server:
    threading.Thread(target=server.serve_forever, daemon=True).start()
    url = f'http://test:dummy@127.0.0.1:{server.server_port}'
    src = pathlib.Path(tmp) / 'src.mp4'
    subprocess.run(['ffmpeg','-loglevel','error','-f','lavfi','-i','testsrc2=size=320x240:rate=25','-t','2','-c:v','mpeg4','-movflags','+faststart',src],check=True)
    video = src.read_bytes()
    clip = pathlib.Path(tmp) / 'motion.mp4'
    subprocess.run(['ffmpeg','-loglevel','error','-f','lavfi','-i','testsrc2=size=160x180:rate=25','-vf','pad=320:180:0:0','-t','2','-c:v','mpeg4',clip],check=True)
    subprocess.run([sys.argv[1], url,'motion',clip],timeout=10,check=True)
    print('motion OK')
    for scenario in ('scan299', 'export299', 'scan295'):
        length = scenario[-3:]
        segment = pathlib.Path(tmp) / (length + '.mp4')
        if not segment.exists():
            subprocess.run(['ffmpeg','-loglevel','error','-f','lavfi','-i','testsrc2=size=128x72:rate=5',
                            '-t',length,'-c:v','mpeg4',segment],check=True)
        target = pathlib.Path(tmp) / (scenario + '.mkv')
        subprocess.run([sys.argv[1],str(segment),scenario,str(target)],timeout=20,check=True)
        assert not target.exists()
        print(scenario,'OK')
    for mode in ('scan','cancelLog','hiklog','dahlog','badlog','retry','file' ,'period','digest','denied','redirect','short','broken','cancel','dav','export','fallback','reject'):
        seen = []
        out = pathlib.Path(tmp) / (mode + '.mp4')
        code = subprocess.run([sys.argv[1], url, mode, out], timeout=15).returncode
        assert code == 0, (mode, code, seen)
        if mode in ('retry','dav','export','fallback'):
            frames = subprocess.check_output(['ffprobe','-v','error','-select_streams','v:0','-count_frames','-show_entries','stream=nb_read_frames','-of','csv=p=0',out])
            assert int(frames) == 50, frames
        elif mode in ('file','period','digest'):
            assert out.read_bytes() == b'abcd'
        else:
            assert not out.exists()
        assert len(seen) == (3 if mode in ('badlog','dahlog') else 2 if mode in ('cancelLog','retry','hiklog','digest','denied','fallback') else 1), seen
        if mode in ('cancelLog','dahlog','badlog'):
            assert 'action=stopFind&token=123' in seen[-1]
        print(mode, 'OK')
    server.shutdown()

