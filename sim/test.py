#!/usr/bin/env python3
"""Checks the firmware's signal on the PC: renders it, decodes it with an
independent software TV (tv.py) and compares levels, timing and pictures.

  python3 sim/test.py            all checks, in parallel
  python3 sim/test.py --png DIR  also keep the decoded pictures
  python3 sim/test.py --only secam      only checks whose name contains this
"""
import base64
import io
import json
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
from concurrent.futures import ProcessPoolExecutor

import numpy as np
from PIL import Image, ImageDraw

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(HERE, '..', 'esp32', 'src')
sys.path[:0] = [HERE, os.path.join(HERE, '..', 'pc')]
from tv import SPEC, TV  # noqa: E402

T = os.environ.get('CVBS_TMP') or tempfile.mkdtemp(prefix='cvbs-')
SIZE = {'pal': (304, 288), 'secam': (304, 288), 'ntsc': (368, 240), 'ntscj': (368, 240), 'palm': (368, 240),
        'paln': (248, 288), 'pal60': (304, 240)}
ONLY = sys.argv[sys.argv.index('--only') + 1] if '--only' in sys.argv else ''
PNG = sys.argv[sys.argv.index('--png') + 1] if '--png' in sys.argv else None


def build():
    core = [os.path.join(SRC, f) for f in ('cvbs_core.cpp', 'jpeg.cpp', 'patterns.cpp')]
    dev = [os.path.join(HERE, 'device.cpp'), os.path.join(SRC, 'app.cpp')] + core
    ren = [os.path.join(HERE, 'render.cpp')] + core
    jobs = [['g++', '-O2', '-o', T + '/render'] + ren]
    san = ['clang++', '-O1', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=undefined']
    if shutil.which('clang++'):
        jobs += [san + ['-o', T + '/render_asan'] + ren, san + ['-o', T + '/device'] + dev]
    else:
        print('clang++ not found: running without memory checks')
        jobs += [['g++', '-O2', '-o', T + '/render_asan'] + ren, ['g++', '-O2', '-o', T + '/device'] + dev]
    for p in [subprocess.Popen(j) for j in jobs]:
        if p.wait():
            sys.exit('build failed')


def signal(std, what, *extra, frames=4, tool='render', env=None):
    out = f'{T}/{std}_{os.path.basename(what)}_{"_".join(extra)}.u8'
    r = subprocess.run([f'{T}/{tool}', std, what, str(frames), out, *extra], capture_output=True, text=True,
                       env={**os.environ, **(env or {})})
    assert r.returncode == 0, r.stderr[-1500:]
    data = np.fromfile(out, np.uint8)
    os.remove(out)
    return data


def keep(name, img):
    if PNG:
        os.makedirs(PNG, exist_ok=True)
        Image.fromarray((img * 255 + 0.5).astype(np.uint8)).resize((768, 576)).save(f'{PNG}/{name}.png')


def near(what, got, want, tol):
    assert abs(got - want) <= tol, f'{what}: {got:.4g}, expected {want:.4g} +-{tol:.2g}'


def t_timing(std, scan):
    tv = TV(signal(std, 'bars', scan), std)
    r, s = tv.report(), SPEC[std]
    n625 = s['lines'] == 625
    near('line period', r['line_us'], 1e6 / s['fh'], 0.01)
    near('sync width', r['hsync_us'], 4.7, 0.1)
    if scan == 'i' or n625:
        near('equalizing pulse', r['eq_us'], 2.35 if n625 else 2.3, 0.1)
    near('broad pulse', r['broad_us'], 27.3 if n625 else 27.1, 0.2)
    near('sync level', r['sync_mv'], s['sync'], 9)
    assert r['spurious'] == 0 and r['jitter_ns'] < 1, r
    want = s['lines'] / 2 if scan == 'i' else s['lines'] // 2
    assert r['lines_per_field'] == [want], r['lines_per_field']
    if s['fsc']:
        near('burst', r['burst_mv'], s['burst'], 0.12 * s['burst'])
    return f"line {r['line_us']:.3f} us, sync {r['sync_mv']:.0f} mV, {want} lines/field"


BARS = [(1, 1, 1), (.75, .75, 0), (0, .75, .75), (0, .75, 0), (.75, 0, .75), (.75, 0, 0), (0, 0, .75), (0, 0, 0)]


def t_bars(std, scan, gain='1'):
    img = TV(signal(std, 'bars', scan, gain), std, float(gain)).frame()
    keep(f'bars_{std}_{scan}_{gain}', img)
    h, w, _ = img.shape
    worst = 0
    for i, want in enumerate(BARS):
        x = int((i + 0.6) * w / 8)
        got = img[h // 8:h * 7 // 8, x - 12:x + 12].mean((0, 1))
        worst = max(worst, np.abs(got - want).max())
    assert worst < (0.06 if std == 'secam' else 0.03), f'colour error {worst:.3f}'
    return f'largest colour error {worst:.3f}'


def photo(w, h):
    """Synthetic scene: gradients, soft colour blobs, text."""
    y, x = np.mgrid[0:h, 0:w] / [[[h]], [[w]]]
    a = np.stack([0.3 + 0.4 * x, 0.3 + 0.3 * y, 0.6 - 0.3 * x * y], -1)
    for cx, cy, r, c in ((.3, .4, .15, (.8, .3, .2)), (.7, .3, .2, (.2, .6, .3)), (.6, .75, .15, (.8, .7, .2))):
        m = np.exp(-(((x - cx) * 4 / 3) ** 2 + (y - cy) ** 2) / r ** 2)[..., None]
        a = a * (1 - m) + m * np.array(c)
    im = Image.fromarray((a * 255).astype(np.uint8))
    ImageDraw.Draw(im).text((w // 10, h // 8), 'COMPOSITE TEST', fill=(255, 255, 255))
    return im


def t_photo(std):
    w, h = SIZE[std]
    im = photo(w, h)
    name = f'{T}/photo_{std}.jpg'
    im.save(name, quality=90)
    img = TV(signal(std, name), std).frame()
    keep(f'photo_{std}', img)
    act = (52.0 if SPEC[std]['lines'] == 625 else 52.6)
    from tv import FS
    pic = w * (2 if w == 368 else 3) / FS[std] * 1e6 / act        # width of the picture in the active line
    n = round(720 * pic)
    ref = np.asarray(im.resize((n, img.shape[0]), Image.BILINEAR), float) / 255
    x0 = (720 - n) // 2
    best = max(10 * np.log10(1 / np.mean((np.roll(img, d, 1)[16:-16, x0 + 24:x0 + n - 24] - ref[16:-16, 24:n - 24]) ** 2))
               for d in range(-4, 5))
    assert best > 25, f'PSNR {best:.1f} dB'
    return f'PSNR {best:.1f} dB'


def t_mono(std):
    raw = signal(std, 'bars', 'i', '1', 'bw')
    img = TV(raw, std).frame()
    sat = (img.max(-1) - img.min(-1))[20:-20, 20:-20]
    assert np.percentile(sat, 99) < 0.06, f'colour left: {np.percentile(sat, 99):.2f}'
    return 'no colour'


def t_torture(std):
    """Saturated noise: the signal must never disturb sync or wrap around."""
    w, h = SIZE[std]
    rnd = np.random.default_rng(1).integers(0, 2, (h // 4, w // 4, 3), np.uint8) * 255
    im = Image.fromarray(rnd).resize((w, h), Image.NEAREST)
    ImageDraw.Draw(im).rectangle((w // 3, 0, w // 3 + 1, h), fill=(0, 0, 0))
    im.save(f'{T}/noise_{std}.jpg', quality=40)
    raw = signal(std, f'{T}/noise_{std}.jpg', 'i', '2.6', tool='render_asan')
    r = TV(raw, std, 2.6).report()
    assert r['spurious'] == 0 and r['jitter_ns'] < 1, r
    d = np.abs(np.diff(raw.astype(int))).max()
    assert d < 250, 'sample wrapped around'
    return f"no false sync pulses, largest step {d} of 255"


def t_patterns(std):
    names = [l.split('"')[1] for l in open(SRC + '/patterns.cpp') if l.startswith('    {"') and ('[]' in l or '", ' in l)]
    names = sorted(set(names) - {''})
    for n in names + ['12AB9F']:
        r = TV(signal(std, n, tool='render_asan', frames=2), std).report()
        assert r['spurious'] == 0 and r['jitter_ns'] < 1, (n, r)
    return f'{len(names) + 1} patterns'


def t_jpeg():
    """Decoder output against libjpeg for all subsamplings, sizes, restarts."""
    n = 0
    for sub in (0, 1, 2):
        for size, kw in (((304, 288), {}), ((160, 100), {}), ((333, 301), {}), ((304, 288), {'restart_marker_blocks': 5}),
                         ((304, 288), {'optimize': True})):
            for q in (30, 90):
                f = f'{T}/j_{sub}_{n}.jpg'
                photo(*size).save(f, quality=q, subsampling=sub, **kw)
                signal('pal', f, tool='render_asan', frames=1, env={'FB_DUMP': f + '.fb'})
                raw = np.fromfile(f + '.fb', np.uint8)
                y = raw[:304 * 288].reshape(288, 304).astype(int)
                c = raw[304 * 288:].reshape(144, 76, 2).astype(int)
                im = Image.open(f)
                im.draft('YCbCr', im.size)          # no detour through (clipped) RGB
                ref = np.asarray(im).astype(int)
                w, h = size
                ox, oy = ((304 - w) >> 3) * 4, ((288 - h) >> 2) * 2
                x0, y0 = max(0, ox), max(0, oy)
                x1, y1 = min(304, ox + w) & ~3, min(288, oy + h) & ~1
                part = ref[y0 - oy:y1 - oy, x0 - ox:x1 - ox]
                e = np.abs(y[y0:y1, x0:x1] - part[..., 0])
                assert e.max() <= 3, (f, 'luma', e.max())
                cc = part[..., 1:].reshape((y1 - y0) // 2, 2, (x1 - x0) // 4, 4, 2).mean((1, 3))
                e = np.abs(c[y0 // 2:y1 // 2, x0 // 4:x1 // 4] - cc)[1:-1, 1:-1]
                assert e.mean() < 1.5, (f, 'chroma', e.mean())
                n += 1
    photo(304, 288).convert('L').save(f'{T}/gray.jpg')
    signal('pal', f'{T}/gray.jpg', tool='render_asan', frames=1)
    return f'{n + 1} files match libjpeg'


def t_fuzz():
    photo(304, 288).save(f'{T}/fuzz.jpg', quality=60)
    r = subprocess.run([T + '/render_asan', 'fuzz', T + '/fuzz.jpg', '4000'], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr[-2000:]
    return r.stdout.strip()


def t_protocol():
    """The real PC client against the firmware's protocol code on a pty."""
    import cvbs
    p = subprocess.Popen([T + '/device', T + '/dev'], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        d = cvbs.Device(cvbs.SerialLink(p.stdout.readline().strip()))
        d.connect()
        assert d.command('std secam')['std'] == 'secam'
        assert d.command('std nope')['type'] == 'error'
        assert d.command('gain 150')['gain'] == 150 and d.command('gain 100')['gain'] == 100
        assert len(d.command('list')['patterns']) > 15
        assert d.command('pattern grid')['mode'] == 'grid'
        b = io.BytesIO()
        photo(304, 288).save(b, 'JPEG', quality=80)
        jpg = b.getvalue()
        assert d.send_frame(jpg, wait=True) and d.command('info')['mode'] == 'stream'
        # damage: wrong checksum, oversize, noise between packets
        bad = bytearray(cvbs.packet(1, 200, jpg))
        bad[500] ^= 1
        d.link.write(bytes(bad))
        time.sleep(0.3)
        assert d.last_error == 'crc', d.last_error
        d.link.write(cvbs.packet(1, 201, bytes(30000)))
        time.sleep(0.3)
        assert d.last_error == 'too big', d.last_error
        d.link.write(b'\xc5\x5b\x01' + os.urandom(40) + b'\n')
        time.sleep(0.7)
        assert d.command('info')['type'] == 'info'
        assert d.send_frame(jpg, wait=True), d.last_error
        d.link.write(cvbs.packet(1, 7, jpg)[:3000])      # link drops mid-frame
        time.sleep(0.7)
        assert d.send_frame(jpg, wait=True), d.last_error
        n = d.shown
        for _ in range(40):
            d.send_frame(jpg)
        time.sleep(0.5)
        assert d.shown == n + 40, (d.shown - n, d.last_error)
        assert p.poll() is None, p.stderr.read()
    finally:
        p.kill()
    return 'commands, frames, damaged packets'


def t_bridge():
    """Two pages on one bridge: one streams, the other keeps asking for info."""
    import cvbs
    dev = subprocess.Popen([T + '/device', T + '/bridge'], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
    with socket.socket() as s:
        s.bind(('127.0.0.1', 0))
        port = s.getsockname()[1]
    srv = subprocess.Popen([sys.executable, os.path.join(HERE, '..', 'pc', 'cvbs.py'), '--port', dev.stdout.readline().strip(),
                            'serve', '--http', str(port)], stdout=subprocess.PIPE, text=True)

    def page():
        s = socket.create_connection(('127.0.0.1', port), 5)
        s.sendall(f'GET /ws HTTP/1.1\r\nHost: x:{port}\r\nOrigin: http://x:{port}\r\nUpgrade: websocket\r\n'
                  'Connection: Upgrade\r\nSec-WebSocket-Key: AAAAAAAAAAAAAAAAAAAAAA==\r\n\r\n'.encode())
        f = s.makefile('rb')
        assert b'101' in f.readline()
        while f.readline().strip():
            pass
        return s, f

    try:
        while 'Ctrl+C' not in srv.stdout.readline():
            assert srv.poll() is None, 'bridge did not start'
        (a, fa), (b, fb) = page(), page()
        done = threading.Event()

        def ask():
            while not done.wait(0.004):
                b.sendall(cvbs.ws_frame(b'info\n', 2, True))
        for f in (ask, lambda: [None for _ in iter(lambda: fb.read(4096), b'')]):
            threading.Thread(target=f, daemon=True).start()
        jpg = io.BytesIO()
        photo(304, 288).save(jpg, 'JPEG', quality=60)
        ack = nak = info = 0
        for seq in range(60):
            data = cvbs.packet(1, seq, jpg.getvalue())
            for i in range(0, len(data), 2048):
                a.sendall(cvbs.ws_frame(data[i:i + 2048], 2, True))
                time.sleep(0.001)
            while ack + nak <= seq:
                m = json.loads(cvbs.ws_read(fa)[1])
                ack, nak, info = ack + ('ack' in m), nak + ('nak' in m), info + (m.get('type') == 'info')
        done.set()
        assert nak == 0, f'{nak} of 60 frames damaged by the other page'
        assert info > 20, f'only {info} info replies'
    finally:
        srv.kill()
        dev.kill()
    return f'60 frames, {info} info requests in between'


def t_preview(std):
    """The page draws the patterns itself: is that what the TV shows?"""
    node = shutil.which('node')
    if not node:
        return 'skipped, needs node'
    html = open(os.path.join(HERE, '..', 'web', 'index.html')).read()
    code = html[html.index('// <pattern>'):html.index('// </pattern>')]
    ids = re.findall(r'^    \{"(\w+)", (?:\[|\w+\})', open(SRC + '/patterns.cpp').read(), re.M) + ['12AB9F']
    assert len(ids) == 22, ids
    w, h = SIZE[std]
    name = re.search(r'\{"%s", "([^"]+)"' % std, open(SRC + '/cvbs_core.cpp').read())[1]
    o = dict(w=w, h=h, lines=625 if h == 288 else 525, std=std, name=name, scan='i', color=True)
    code += """
      for (const id of %s) { const p = drawPattern(id, %s, 0);
        require('fs').writeSync(1, JSON.stringify([id, p.w, p.h, Buffer.from(p.d).toString('base64')]) + '\\n'); }
      if (drawPattern('nope', %s, 0)) throw 1;""" % (json.dumps(ids), json.dumps(o), json.dumps(o))
    r = subprocess.run([node, '-e', code], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr[-800:]
    worst = (0, '')
    for line in r.stdout.splitlines():
        id_, pw, ph, data = json.loads(line)
        tv = TV(signal(std, id_), std).frame()
        # the picture is a little narrower than the 52 us the TV shows
        th, tw = tv.shape[:2]
        us = 51.9 if std == 'paln' else 51.4
        iw = round(tw * us / (52.0 if h == 288 else 52.6))
        page = Image.new('RGB', (tw, th))
        page.paste(Image.frombytes('RGBA', (pw, ph), base64.b64decode(data)).convert('RGB').resize((iw, th), Image.BILINEAR),
                   ((tw - iw) // 2, 0))
        page = np.asarray(page) / 255
        keep(f'preview_{std}_{id_}', np.concatenate([tv, page], 1))
        # Compare 24 x 18 tiles: fine detail depends on the TV's filters. It also
        # takes fine luma lines for colour, so only their brightness is compared.
        if id_ in ('multiburst', 'sweep', 'pulsebar', 'grid'):
            tv, page = [np.repeat((x @ [.299, .587, .114])[..., None], 3, 2) for x in (tv, page)]
        a, b = [np.asarray(Image.fromarray((x * 255).astype(np.uint8)).resize((24, 18), Image.BOX), float) / 255 for x in (tv, page)]
        e = float(np.abs(a - b).max(2).mean())       # colour edges are softer on the TV
        worst = max(worst, (e, id_))
    assert worst[0] < 0.04, worst
    return f'{len(ids)} patterns, largest difference {worst[0]:.3f} ({worst[1]})'


def t_nano(std, key):
    """Needs NANO_SIM=<compiled nano_sim.c> and a built nano/ project."""
    out = f'{T}/nano_{std}_{key}.u8'
    elf = os.path.join(HERE, '..', 'nano', '.pio', 'build', 'nano', 'firmware.elf')
    r = subprocess.run([os.environ['NANO_SIM'], elf, out, '260', {'pal': 'p', 'ntsc': 'n'}[std] + key],
                       capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    t = TV(np.fromfile(out, np.uint8)[16000 * 130:], std, fs=16e6)   # skip start-up and redraw
    os.remove(out)
    r = t.report()
    near('line period', r['line_us'], 64 if std == 'pal' else 63.5, 0.01)
    near('sync width', r['hsync_us'], 4.7, 0.1)
    near('sync level', r['sync_mv'], 300, 10)
    assert r['spurious'] == 0 and r['jitter_ns'] < 1, r
    assert r['lines_per_field'] == [SPEC[std]['lines'] / 2], r['lines_per_field']
    start = set()                                            # first bright pixel in every line
    for e in t.hs[:400]:
        k = np.flatnonzero(t.x[int(round(e)) + 160:int(round(e)) + 1000] > t.blank + 150)
        if len(k):
            start.add(int(k[0]))
    keep(f'nano_{std}_{key}', t.frame(2))
    if key == 'b':
        assert len(start) == 1, f'pixel jitter: {start}'
    if key == 'f':
        f = t.frame(2)[20:-20, 100:-100]
        dark, bright = sorted((f[0::2].mean(), f[1::2].mean()))   # the order depends on the standard
        near('dark field', dark, 0, 0.03)
        near('bright field', bright, 1, 0.05)
    return f"line {r['line_us']:.2f} us, sync {r['sync_mv']:.0f} mV"


def run(job):
    f, args = job
    name = ' '.join([f[2:], *map(str, args)])
    t = time.time()
    try:
        return True, f'{name:22} {globals()[f](*args)}  [{time.time() - t:.1f}s]'
    except (AssertionError, Exception) as e:
        return False, f'{name:22} FAILED: {type(e).__name__}: {e}'


def main():
    t = time.time()
    os.environ['CVBS_TMP'] = T
    build()
    jobs = [('t_jpeg', ()), ('t_fuzz', ()), ('t_protocol', ()), ('t_bridge', ())]
    if 'NANO_SIM' in os.environ:
        jobs += [('t_nano', (s, k)) for s in ('pal', 'ntsc') for k in 'abcdefghijk']
    jobs += [('t_preview', (s,)) for s in ('pal', 'ntsc', 'paln', 'pal60')]     # one per picture size
    for s in SPEC:
        jobs += [('t_patterns', (s,)), ('t_photo', (s,)), ('t_mono', (s,)), ('t_torture', (s,)), ('t_bars', (s, 'i', '2.5'))]
        jobs += [(f, (s, scan)) for scan in 'ip' for f in ('t_timing', 't_bars')]
    jobs = [j for j in jobs if ONLY in ' '.join([j[0][2:], *map(str, j[1])])]
    bad = 0
    # numpy threads would fight over the cores; half of them is plenty
    with ProcessPoolExecutor(max(2, (os.cpu_count() or 4) // 2)) as ex:
        for ok, text in ex.map(run, jobs):
            bad += not ok
            print(('  ok  ' if ok else ' FAIL ') + text, flush=True)
    print(f'{len(jobs) - bad} of {len(jobs)} passed in {time.time() - t:.0f} s')
    shutil.rmtree(T, ignore_errors=True)
    return bad > 0


if __name__ == '__main__':
    for v in ('OMP_NUM_THREADS', 'OPENBLAS_NUM_THREADS', 'MKL_NUM_THREADS'):
        os.environ.setdefault(v, '1')
    sys.exit(main())
