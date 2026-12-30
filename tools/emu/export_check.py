"""Локальная проверка выгрузки. Запуск python export_check.py путь/к/devtest.exe"""
import json
import struct
import urllib.parse
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

import emu


class Download(BaseHTTPRequestHandler):
    attempts = 0
    def do_GET(self):
        # Имитируем закрытие HTTP на границе файлов с завышенным Content-Length.
        query = urllib.parse.parse_qs(urllib.parse.urlsplit(self.path).query)
        start = int(query['startTime'][0][-2:])
        if start and mode == 'interrupted':
            self.send_error(404)
            return
        data = bytearray()
        for i in range(start * 25, (4 if start < 4 else 7 if start < 7 else 10) * 25):
            frame = emu.XM_FRAMES[i % len(emu.XM_FRAMES)]
            key = frame[3] == 0xfc
            video = frame[16 if key else 8:]
            ext = bytes([0x80, 0, 80, 45, 0x81, 0, 8, 25])
            size = 32 + len(ext) + len(video)
            stamp = (26 << 26) | (12 << 22) | (17 << 17) | (10 << 12) | (i // 25)
            data += struct.pack('<4s4BIIIHBB', b'DHAV', 0xfd if key else 0xfc, 0, 11, 0,
                                i, size, stamp, i * 40, len(ext), 0)
            data += ext + video + struct.pack('<4sI', b'dhav', size)
        self.send_response(200)
        self.send_header('Content-Length', str(len(data) + (100000 if start < 7 else 0)))
        self.end_headers()
        self.wfile.write(data)

    def do_POST(self):
        body = self.rfile.read(int(self.headers['Content-Length']))
        if self.path != '/ISAPI/ContentMgmt/download' or not body.startswith(b'<downloadRequest>') or mode == 'reject':
            self.send_error(400)
            return
        Download.attempts += 1
        data = (folder / ('part.ts' if mode in ('parts', 'named-short') else 'source.ts')).read_bytes()
        size = len(data)
        if mode == 'short':
            data = data[:size // 4]
            size = len(data)
        if mode in ('named-broken', 'named-sdk-before-rtsp') or (mode == 'named-retry' and Download.attempts == 1):
            data = data[:size // 4]
        self.send_response(200)
        self.send_header('Content-Length', str(size))
        self.end_headers()
        self.wfile.write(data)


if __name__ == '__main__':
    sys.stdout.reconfigure(errors='replace')
    exe = Path(sys.argv[1]).resolve()
    emu.RtspServer('rt', '127.0.0.13', 8554, lambda *args: True, auth=None)
    emu.RtspServer = lambda *args, **kwargs: None
    emu.xmeye_device('127.0.0.12', 1, None)
    emu.xmeye_device('127.0.0.14', 1, None, download=False)
    http = ThreadingHTTPServer(('127.0.0.13', 8800), Download)
    threading.Thread(target=http.serve_forever, daemon=True).start()
    with tempfile.TemporaryDirectory() as tmp:
        folder = Path(tmp)
        for mode in ('dahua', 'dahua-prefetch', 'interrupted', 'xm', 'fallback', 'rtsp', 'isapi', 'reject', 'short', 'named-short', 'named-retry', 'named-broken', 'named-sdk-first-http', 'named-sdk-before-rtsp', 'parts', 'sdkfallback', 'sdkcancel'):
            Download.attempts = 0
            name = mode + '.mp4'
            start = time.monotonic()
            result = subprocess.run([exe, 'exportcheck', mode, name], cwd=tmp, timeout=40, stdout=subprocess.PIPE)
            log = result.stdout.decode('utf-8', errors='replace')
            print(log, flush=True)
            if mode == 'named-short':
                assert Download.attempts == 1 and 'RTSP' not in log
            if mode in ('named-retry', 'named-broken'):
                assert Download.attempts == 2 and 'повтор запроса' in log
                assert ('RTSP' in log) == (mode == 'named-broken')
            if mode == 'dahua-prefetch':
                assert 'заранее скачано: 2' in result.stdout.decode('utf-8', errors='replace')
            if mode == 'named-sdk-first-http':
                assert Download.attempts == 1 and 'Hikvision SDK' not in log and 'RTSP' not in log
            if mode == 'named-sdk-before-rtsp':
                assert Download.attempts == 2 and 'Hikvision SDK' in log and 'RTSP' in log
                assert log.index('повтор запроса') < log.index('Hikvision SDK') < log.index('RTSP')
            print(mode, round(time.monotonic() - start, 2), flush=True)
            if mode == 'interrupted':
                assert result.returncode == 1 and not (folder / name).exists()
                partial, = folder.glob('interrupted_*.mp4')
                assert int(subprocess.check_output(['ffprobe', '-v', 'error', '-select_streams', 'v',
                    '-show_entries', 'stream=nb_frames', '-of', 'csv=p=0', partial])) == 100
                continue
            if mode in ('short', 'sdkcancel'):
                assert result.returncode == 1 and not (folder / name).exists()
                continue
            result.check_returncode()
            streams = json.loads(subprocess.check_output([
                'ffprobe', '-v', 'error', '-show_entries', 'stream=codec_name,nb_frames,duration',
                '-of', 'json', name], cwd=tmp))['streams']
            expected = {'named-short': 6, 'named-retry': 12, 'named-sdk-first-http': 12}.get(mode, 10)
            assert streams[0]['codec_name'] == 'h264' and int(streams[0]['nb_frames']) == expected * 25, streams
            assert abs(float(streams[0]['duration']) - expected) < 0.05, streams
            if mode in ('parts', 'isapi'):
                assert streams[1]['codec_name'] == 'aac', streams
            if mode == 'xm':
                for target, count in [('part.ts', 150), ('source.ts', 300)]:
                    subprocess.run(['ffmpeg', '-v', 'error', '-stream_loop', '1', '-i', name,
                                    '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=16000',
                                    '-frames:v', str(count), '-c:v', 'copy', '-c:a', 'aac',
                                    '-t', '13', target], cwd=tmp, check=True, timeout=20)
