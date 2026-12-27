#!/usr/bin/env python3
"""ESP32 composite video tester - PC side.

  cvbs.py serve                       web page + USB bridge (screen capture lives here)
  cvbs.py image photo.jpg             show an image
  cvbs.py video movie.mp4 [--loop]    play a video (needs ffmpeg)
  cvbs.py cmd std secam               send a command (info, list, pattern bars, ...)

Connection: USB by default (the port is found by itself). For WiFi: --host 192.168.4.1
"""
import argparse
import base64
import hashlib
import io
import json
import os
import socket
import struct
import subprocess
import sys
import threading
import time
import zlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

BAUD = 921600


def packet(kind, seq, payload):
    head = struct.pack('<BBBBI', 0xC5, 0x5B, kind, seq & 255, len(payload))
    check = 0xA5
    for b in head:
        check ^= b
    return head + bytes([check]) + payload + struct.pack('<I', zlib.crc32(payload))


# ---------------------------------------------------------------- links
class SerialLink:
    name = 'USB'

    def __init__(self, port, baud=BAUD):
        try:
            import serial
            from serial.tools import list_ports
        except ImportError:
            sys.exit('pyserial is missing:  pip install pyserial')
        if not port:
            found = [p.device for p in list_ports.comports() if p.vid]
            if not found:
                sys.exit('No USB serial port found. Plug the board in, or give --port / --host.')
            port = found[0]
        self.port = port
        self.s = serial.serial_for_url(port, BAUD, timeout=0.05, do_not_open=True)
        try:                                   # do not hold the board in reset
            self.s.dtr = self.s.rts = False
        except Exception:
            pass
        try:
            self.s.open()
        except serial.SerialException as e:
            sys.exit(f'Could not open {port}: {e}')
        self.baud = baud
        self.rate = baud / 10

    def raise_baud(self):
        """Switches both ends to a faster rate (after the first successful info)."""
        if self.baud != BAUD:
            self.write(b'baud %d\n' % self.baud)
            time.sleep(0.15)
            self.s.baudrate = self.baud
            self.s.reset_input_buffer()

    def write(self, data):
        self.s.write(data)

    def read(self):
        return self.s.read(max(1, self.s.in_waiting))


class WsLink:
    name = 'WiFi'
    rate = 600e3

    def __init__(self, host):
        host, _, port = host.partition(':')
        try:
            self.s = socket.create_connection((host, int(port or 80)), 5)
        except OSError as e:
            sys.exit(f'Could not connect to {host}: {e}')
        self.s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        key = base64.b64encode(os.urandom(16)).decode()
        self.s.sendall((f'GET /ws HTTP/1.1\r\nHost: {host}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n'
                        f'Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n').encode())
        self.f = self.s.makefile('rb')
        status = self.f.readline()
        if b'101' not in status:
            sys.exit(f'WebSocket refused: {status!r}')
        while self.f.readline().strip():
            pass
        self.s.settimeout(None)
        self.lock = threading.Lock()

    def raise_baud(self):
        pass

    def write(self, data):
        with self.lock:
            for i in range(0, len(data), 2048):   # the device takes 2 KB pieces
                self.s.sendall(ws_frame(data[i:i + 2048], 2, mask=True))

    def read(self):
        op, data = ws_read(self.f)
        if op == 8:
            raise ConnectionError('connection closed')
        if op == 9:
            with self.lock:
                self.s.sendall(ws_frame(data, 10, mask=True))
            return b''
        return data + b'\n'


def ws_frame(data, op, mask=False):
    n = len(data)
    m = 0x80 if mask else 0
    head = bytes([0x80 | op]) + (bytes([m | n]) if n < 126 else bytes([m | 126]) + struct.pack('>H', n)
                                 if n < 65536 else bytes([m | 127]) + struct.pack('>Q', n))
    if not mask:
        return head + data
    key = os.urandom(4)
    pad = (key * (n // 4 + 1))[:n]
    return head + key + (int.from_bytes(data, 'big') ^ int.from_bytes(pad, 'big')).to_bytes(n, 'big')


def ws_read(f):
    h = f.read(2)
    if len(h) < 2:
        raise ConnectionError('connection closed')
    n = h[1] & 127
    if n == 126:
        n = struct.unpack('>H', f.read(2))[0]
    elif n == 127:
        n = struct.unpack('>Q', f.read(8))[0]
    key = f.read(4) if h[1] & 0x80 else None
    data = f.read(n)
    if len(data) < n:
        raise ConnectionError('connection closed')
    if key and n:
        pad = (key * (n // 4 + 1))[:n]
        data = (int.from_bytes(data, 'big') ^ int.from_bytes(pad, 'big')).to_bytes(n, 'big')
    return h[0] & 15, data


# --------------------------------------------------------------------- device
class Device:
    """Request/response and frame pacing on top of a link."""

    def __init__(self, link):
        self.link = link
        self.cond = threading.Condition()
        self.replies = []
        self.inflight = {}
        self.seq = 0
        self.shown = self.failed = 0
        self.last_error = None
        self.dead = None
        self.on_line = None          # bridge hook
        threading.Thread(target=self._reader, daemon=True).start()

    def _reader(self):
        buf = b''
        while True:
            try:
                buf += self.link.read()
            except Exception as e:
                with self.cond:
                    self.dead = e
                    self.cond.notify_all()
                return
            *lines, buf = buf.split(b'\n')
            for line in lines:
                line = line.strip()
                if not line.startswith(b'{'):
                    continue                   # boot messages
                try:
                    msg = json.loads(line)
                except ValueError:
                    continue
                if self.on_line:
                    self.on_line(line)
                with self.cond:
                    if 'ack' in msg:
                        self.inflight.pop(msg['ack'], None)
                        self.shown += 1
                    elif 'nak' in msg:
                        self.inflight.pop(msg['nak'], None)
                        self.failed += 1
                        self.last_error = msg.get('err')
                    else:
                        self.replies.append(msg)
                    self.cond.notify_all()

    def _check(self):
        if self.dead:
            sys.exit(f'Connection lost: {self.dead}')

    def command(self, text, timeout=2.0):
        with self.cond:
            self.replies.clear()
        self.link.write(text.encode() + b'\n')
        end = time.time() + timeout
        with self.cond:
            while not self.replies:
                self._check()
                if not self.cond.wait(max(0, end - time.time())):
                    return None
            return self.replies.pop(0)

    def _settle(self):
        """Lets late answers to repeated questions arrive, so they are not taken
        for the answer to the next command."""
        with self.cond:
            while self.cond.wait(0.3) and not self.dead:
                pass
            self.replies.clear()

    def connect(self):
        for _ in range(12):                    # opening the port may reset the board
            info = self.command('info', 0.6)
            if info and info.get('type') == 'info':
                self._settle()
                self.link.raise_baud()
                if self.link.name == 'USB' and self.link.baud != BAUD:
                    info = self.command('info') or sys.exit('No answer at the new speed, use a lower --baud.')
                self.info = info
                return info
        sys.exit('The board does not answer. Is the firmware on it, and is this the right port?')

    def send_frame(self, jpeg, wait=False):
        """Blocks while two frames are in flight. With wait: until it is shown."""
        with self.cond:
            while len(self.inflight) >= 2:
                self._check()
                self.cond.wait(0.25)
                now = time.time()
                for s in [s for s, t in self.inflight.items() if now - t > 2.0]:
                    del self.inflight[s]       # lost
                    self.failed += 1
                    self.last_error = 'timeout'
            self.seq = (self.seq + 1) & 255
            seq = self.seq
            self.inflight[seq] = time.time()
            failed = self.failed
        self.link.write(packet(1, seq, jpeg))
        if wait:
            end = time.time() + 5
            with self.cond:
                while seq in self.inflight and time.time() < end:
                    self._check()
                    self.cond.wait(0.2)
                return seq not in self.inflight and self.failed == failed


# --------------------------------------------------------------------- images
def fit(img, w, h, mode, aspect):
    """Scales to the framebuffer; its w x h pixels fill a 4:3 (or 16:9) screen."""
    from PIL import Image
    if mode == 'stretch':
        return img.resize((w, h), Image.LANCZOS)
    sx, sy = w / aspect, h                     # framebuffer pixels per unit
    iw, ih = img.size
    pick = min if mode == 'fit' else max
    k = pick(aspect / iw, 1 / ih)
    tw, th = max(1, round(iw * k * sx)), max(1, round(ih * k * sy))
    out = Image.new('RGB', (w, h))
    out.paste(img.resize((tw, th), Image.LANCZOS), ((w - tw) // 2, (h - th) // 2))
    return out


def to_jpeg(img, quality, limit):
    while True:
        b = io.BytesIO()
        img.save(b, 'JPEG', quality=quality, subsampling=2, optimize=False)
        if b.tell() <= limit or quality <= 10:
            return b.getvalue(), quality
        quality -= 5


def cmd_image(dev, a):
    from PIL import Image, ImageOps
    i = dev.info
    try:
        img = ImageOps.exif_transpose(Image.open(a.file)).convert('RGB')
    except OSError as e:
        sys.exit(f'Could not open the image: {e}')
    data, q = to_jpeg(fit(img, i['w'], i['h'], a.fit, a.aspect), 92, i['maxjpeg'])
    ok = dev.send_frame(data, wait=True)
    print(f"{i['name']}: {i['w']}x{i['h']}, {len(data) / 1024:.1f} KB (quality {q}) -",
          'on screen' if ok else f'ERROR: {dev.last_error}')
    return 0 if ok else 1


def cmd_video(dev, a):
    from PIL import Image
    i = dev.info
    w, h = i['w'], i['h']
    fps = a.fps or (25 if dev.link.name == 'WiFi' else 12)
    aspect = a.aspect
    sx, sy = w / aspect, h
    if a.fit == 'stretch':
        vf = f'scale={w}:{h}'
    else:
        big = 'gt' if a.fit == 'fit' else 'lt'
        cw = f"if({big}(dar,{aspect}),{w},{sx}*dar)"
        ch = f"if({big}(dar,{aspect}),{sy}*{aspect}/dar,{h})"
        vf = f"scale=w='trunc(({cw})/2)*2':h='trunc(({ch})/2)*2'," + (
            f'pad={w}:{h}:(ow-iw)/2:(oh-ih)/2' if a.fit == 'fit' else f'crop={w}:{h}')
    cmd = ['ffmpeg', '-v', 'error', '-nostdin'] + (['-stream_loop', '-1'] if a.loop else []) + [
        '-i', a.file, '-an', '-vf', f'fps={fps},{vf},setsar=1', '-f', 'rawvideo', '-pix_fmt', 'rgb24', '-']
    try:
        p = subprocess.Popen(cmd, stdout=subprocess.PIPE)
    except FileNotFoundError:
        sys.exit('ffmpeg not found')
    budget = min(i['maxjpeg'], dev.link.rate * 0.9 / fps)
    q, n, skipped, t0, tstat = 70, 0, 0, time.time(), time.time()
    try:
        while True:
            raw = p.stdout.read(w * h * 3)
            if len(raw) < w * h * 3:
                break
            n += 1
            due = t0 + n / fps
            if time.time() > due + 1.5 / fps:  # behind: drop
                skipped += 1
            else:
                time.sleep(max(0, due - time.time()))
                data, used = to_jpeg(Image.frombytes('RGB', (w, h), raw), q, budget * 1.3)
                q = max(15, min(92, used + (2 if len(data) < budget * 0.9 else -2)))
                dev.send_frame(data)
            if time.time() - tstat > 1:
                tstat = time.time()
                sys.stderr.write(f'\r{dev.shown / (tstat - t0):5.1f} fps  quality {q}  skipped {skipped}'
                                 f'  errors {dev.failed}   ')
    except KeyboardInterrupt:
        pass
    finally:
        p.kill()
    code = p.wait()
    print(f'\n{dev.shown} frames shown, {skipped} skipped, {dev.failed} errors')
    return 0 if dev.shown else code or 1


# ----------------------------------------------------- web page and bridge
class Units:
    """Cuts one page's byte stream into whole packets and command lines, so that
    what several pages send can share the link without landing inside each other."""

    def __init__(self):
        self.buf = b''

    def feed(self, data):
        self.buf += data
        while self.buf:
            if self.buf[0] == 0xC5 and self.buf[1:2] in (b'', b'\x5B'):
                if len(self.buf) < 9:
                    return
                check = 0xA5
                for b in self.buf[:8]:
                    check ^= b
                n = 13 + struct.unpack_from('<I', self.buf, 4)[0]
                if check != self.buf[8] or n > 1 << 20:
                    self.buf = self.buf[1:]        # damaged header: look for the next one
                    continue
            else:
                n = self.buf.find(b'\n') + 1
                if not n and len(self.buf) > 4096:
                    self.buf = b''
                if not n:
                    return
            if len(self.buf) < n:
                return
            unit, self.buf = self.buf[:n], self.buf[n:]
            yield unit


def cmd_serve(dev, a):
    page = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'web', 'index.html')
    clients = set()
    lock = threading.Lock()
    sending = threading.Lock()

    def to_clients(line):
        with lock:
            for c in list(clients):
                try:
                    c.sendall(ws_frame(line, 1))
                except OSError:
                    clients.discard(c)

    if dev:
        dev.on_line = to_clients

    class Handler(BaseHTTPRequestHandler):
        protocol_version = 'HTTP/1.1'

        def log_message(self, *args):
            pass

        def do_GET(self):
            path = self.path.split('?')[0]
            if path == '/ws':
                return self.bridge()
            if path not in ('/', '/index.html'):
                return self.send_error(404)
            with open(page, 'rb') as f:
                body = f.read()
            self.send_response(200)
            self.send_header('Content-Type', 'text/html; charset=utf-8')
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def bridge(self):
            # Only our own page may drive the device through this server.
            origin = self.headers.get('Origin', '')
            if not dev or origin.split('//')[-1] != self.headers.get('Host'):
                return self.send_error(404 if not dev else 403)
            key = self.headers.get('Sec-WebSocket-Key', '')
            accept = base64.b64encode(hashlib.sha1((key + '258EAFA5-E914-47DA-95CA-C5AB0DC85B11').encode())
                                      .digest()).decode()
            self.send_response(101)
            self.send_header('Upgrade', 'websocket')
            self.send_header('Connection', 'Upgrade')
            self.send_header('Sec-WebSocket-Accept', accept)
            self.end_headers()
            self.wfile.flush()
            self.close_connection = True
            with lock:
                clients.add(self.connection)
            units = Units()
            try:
                while True:
                    op, data = ws_read(self.rfile)
                    if op == 8:
                        break
                    if op == 9:
                        with lock:
                            self.connection.sendall(ws_frame(data, 10))
                    elif op <= 2:
                        for unit in units.feed(data):
                            with sending:
                                dev.link.write(unit)
            except (ConnectionError, OSError):
                pass
            finally:
                with lock:
                    clients.discard(self.connection)

    srv = ThreadingHTTPServer(('127.0.0.1', a.http), Handler)
    srv.daemon_threads = True
    print(f'Web page:  http://localhost:{a.http}/')
    print(f"Bridge: {dev.link.name} ({dev.info['name']})" if dev else 'No bridge; enter the WiFi address on the page.')
    print('Press Ctrl+C to stop', flush=True)
    if a.open:
        import webbrowser
        webbrowser.open(f'http://localhost:{a.http}/')
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass
    return 0


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--port', help='serial port, e.g. /dev/ttyUSB0 or COM5')
    p.add_argument('--host', help='WiFi address, e.g. 192.168.4.1 or cvbs.local')
    p.add_argument('--baud', type=int, default=BAUD, help='USB speed; CH340 and CP2102N can do 2000000')
    sub = p.add_subparsers(dest='what', required=True)

    def pic(s):
        s.add_argument('file')
        s.add_argument('--fit', choices=('fit', 'crop', 'stretch'), default='fit')
        s.add_argument('--aspect', type=lambda v: {'4:3': 4 / 3, '16:9': 16 / 9}[v], default=4 / 3,
                       metavar='4:3|16:9', help='shape of the TV screen')
    pic(sub.add_parser('image', help='show an image'))
    v = sub.add_parser('video', help='play a video')
    pic(v)
    v.add_argument('--fps', type=float)
    v.add_argument('--loop', action='store_true')
    s = sub.add_parser('serve', help='web page + bridge')
    s.add_argument('--http', type=int, default=8000)
    s.add_argument('--open', action='store_true', help='open the browser')
    s.add_argument('--no-device', action='store_true', help='only serve the page')
    c = sub.add_parser('cmd', help='send a command')
    c.add_argument('words', nargs='+')
    a = p.parse_args()
    if a.what in ('image', 'video') and not os.path.exists(a.file) and '://' not in a.file:
        sys.exit(f'No such file: {a.file}')

    dev = None
    if not (a.what == 'serve' and a.no_device):
        dev = Device(WsLink(a.host) if a.host else SerialLink(a.port, a.baud))
        dev.connect()
    if a.what == 'cmd':
        r = dev.command(' '.join(a.words), 5)
        print(json.dumps(r, ensure_ascii=False, indent=1))
        return 0 if r and r.get('type') != 'error' else 1
    return {'image': cmd_image, 'video': cmd_video, 'serve': cmd_serve}[a.what](dev, a)


if __name__ == '__main__':
    sys.exit(main())
