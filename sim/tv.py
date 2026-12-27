"""Software TV: decodes raw composite samples back to a picture.

Written against the PAL / NTSC / SECAM specifications, not against the firmware:
everything (sync, line rate, burst, PAL switch, SECAM line identity) is measured
from the signal itself.
"""
import numpy as np
from scipy import fft as sfft
from scipy import signal

SPEC = {
    'pal':   dict(lines=625, fsc=4433618.75, fh=15625.0, color='pal', setup=0, sync=300, burst=300),
    'secam': dict(lines=625, fsc=None, fh=15625.0, color='secam', setup=0, sync=300, burst=None),
    'ntsc':  dict(lines=525, fsc=315e6 / 88, fh=15734.266, color='ntsc', setup=53.6, sync=286, burst=286),
    'ntscj': dict(lines=525, fsc=315e6 / 88, fh=15734.266, color='ntsc', setup=0, sync=286, burst=286),
    'palm':  dict(lines=525, fsc=3575611.49, fh=15734.266, color='pal', setup=53.6, sync=286, burst=286),
    'paln':  dict(lines=625, fsc=3582056.25, fh=15625.0, color='pal', setup=0, sync=300, burst=300),
    'pal60': dict(lines=525, fsc=4433618.75, fh=15734.266, color='pal', setup=0, sync=300, burst=300),
}
FS = {'pal': 4 * 4433618.75, 'pal60': 4 * 4433618.75, 'secam': 17.75e6, 'ntsc': 4 * 315e6 / 88,
      'ntscj': 4 * 315e6 / 88, 'palm': 4 * 3575611.49, 'paln': 4 * 3582056.25}


def fir_lp(x, fs, fc, n=65, axis=-1):
    h = signal.firwin(n, fc, fs=fs)
    return signal.fftconvolve(x, h.reshape([-1 if a == (axis % x.ndim) else 1 for a in range(x.ndim)]),
                              mode='same', axes=axis)


class TV:
    def __init__(self, codes, std, gain=1.0, fs=None):
        self.s = SPEC[std]
        self.fs = fs or FS[std]
        self.x = codes.astype(np.float64) * 3300 / 255 / gain       # mV
        self._sync()

    def us(self, t):
        return t * 1e-6 * self.fs

    # ---- sync separation: pulses at 50 % of the sync amplitude, widths sort them
    def _sync(self):
        x = fir_lp(self.x, self.fs, 1.5e6, 31)
        tip = np.percentile(x, 1)
        # blanking level: median of the back porch end is refined below
        th = tip + self.s['sync'] / 2
        lo = x < th
        d = np.diff(lo.astype(int))
        fall, rise = np.where(d == 1)[0], np.where(d == -1)[0]
        rise = rise[rise > fall[0]]
        fall = fall[:len(rise)]
        # sub-sample edge position
        f = fall + (x[fall] - th) / (x[fall] - x[fall + 1])
        r = rise + (x[rise] - th) / (x[rise] - x[rise + 1])
        w = (r - f) / self.fs * 1e6
        self.pulses = f, w
        kind = np.where(w < 1.2, 'x', np.where(w < 3.5, 'e', np.where(w < 8, 'h', 'b')))
        self.bad = int((kind == 'x').sum())
        self.hs = f[kind == 'h']
        self.w = {k: w[kind == k] for k in 'heb'}
        H = self.fs / self.s['fh']
        self.H = np.median(np.diff(self.hs)[np.abs(np.diff(self.hs) - H) < 0.05 * H])
        # fields start at the first broad pulse of each group
        b = f[kind == 'b']
        self.vs = b[np.insert(np.diff(b) > 5 * H, 0, True)]
        m = [np.median(self.x[int(e + self.us(5.0)):int(e + self.us(5.45))]) for e in self.hs[30:200]]
        self.blank, self.tip = np.median(m), tip

    def fields(self):
        """[(parity, line start positions)] - parity 1: vsync starts mid-line."""
        out = []
        for v0, v1 in zip(self.vs[:-1], self.vs[1:]):
            h = self.hs[(self.hs > v0) & (self.hs < v1 - 0.4 * self.H)]
            ph = ((h[:60] - v0) / self.H) % 1
            half = np.abs(ph - 0.5).mean() < 0.1
            # regular grid from the measured line starts
            n0 = v0 + (0.5 * self.H if half else 0)
            out.append((int(half), n0))
        return out

    def report(self):
        fsc = self.s['fsc']
        r = dict(line_us=self.H / self.fs * 1e6, hsync_us=float(np.median(self.w['h'])),
                 eq_us=float(np.median(self.w['e'])), broad_us=float(np.median(self.w['b'])),
                 sync_mv=self.blank - self.tip, jitter_ns=float(np.std(np.diff(self.hs)[
                     np.abs(np.diff(self.hs) - self.H) < 5]) / self.fs * 1e9), spurious=self.bad)
        v = np.diff(self.vs)
        r['lines_per_field'] = [round(float(a), 2) for a in sorted(set(np.round(v / self.H, 2)))]
        if fsc:
            amp = [abs(self._burst(e)[0]) for e in self.hs[40:200]]
            r['burst_mv'] = 2 * float(np.median(amp))
        return r

    def _burst(self, e, a=5.6, b=7.4):
        i = np.arange(int(np.ceil(e + self.us(a))), int(e + self.us(b)))
        lo = np.exp(-2j * np.pi * self.s['fsc'] / self.fs * i)
        seg = self.x[i] - self.x[i].mean()
        return 2 * np.mean(seg * lo), i

    # ---- picture
    def frame(self, first_field=2, out_w=720):
        """Decodes two consecutive fields into one interlaced RGB frame."""
        n625 = self.s['lines'] == 625
        rows = 288 if n625 else 240
        act0, actlen = (10.5, 52.0) if n625 else (9.4, 52.6)
        fl = self.fields()[first_field:first_field + 2]
        prog = len({p for p, _ in fl}) == 1
        img = np.zeros((2 * rows, out_w, 3))
        # line n (counted from vsync) that carries the first picture row
        first = 22 if n625 else 19
        for idx, (half, v0) in enumerate(fl):
            starts = []
            for r in range(rows + 2):              # two extra for vertical averaging
                p = v0 + (first + r - 1 + (0 if not (half and not n625) else -1)) * self.H
                k = np.argmin(np.abs(self.hs - p))
                starts.append(self.hs[k] if abs(self.hs[k] - p) < 3 else p)
            rgb = self._lines(np.array(starts), act0, actlen, out_w)[1:rows + 1]
            low = half if n625 else 1 - half       # which field is the lower one
            if prog:
                img[0::2], img[1::2] = rgb, rgb
                break
            img[low::2] = rgb
        return np.clip(img, 0, 1)

    def _lines(self, starts, act0, actlen, out_w):
        N = int(self.us(64))
        pad = 64
        base = np.floor(starts).astype(int)
        ix = base[:, None] + np.arange(-pad, N + pad)[None]
        x = self.x[np.clip(ix, 0, len(self.x) - 1)]
        x = np.where((ix >= 0) & (ix < len(self.x)), x, self.blank)
        white = (700 if self.s['sync'] == 300 else 714) - self.s['setup']
        lum = (x - self.blank - self.s['setup']) / white
        color = self.s['color']
        if color == 'secam':
            y, u, v = self._secam(x, ix, base, pad, lum)
        else:
            y, u, v = self._qam(x, ix, base, lum, white)
        # sample the active part
        t = starts[:, None] - base[:, None] + pad + self.us(act0 + actlen * (np.arange(out_w) + 0.5) / out_w)[None]
        i0 = np.floor(t).astype(int)
        fr = t - i0
        rowi = np.arange(len(starts))[:, None]
        g = lambda a: a[rowi, i0] * (1 - fr) + a[rowi, i0 + 1] * fr
        y, u, v = g(y), g(u), g(v)
        r = y + v / 0.877
        b = y + u / 0.492
        gg = (y - 0.299 * r - 0.114 * b) / 0.587
        return np.stack([r, gg, b], -1)

    def _qam(self, x, ix, base, lum, white):
        fsc, fs = self.s['fsc'], self.fs
        lo = np.exp(-2j * np.pi * fsc / fs * ix)
        ph = []
        for e in base:
            z, _ = self._burst(e)
            ph.append(z)
        ph = np.array(ph)
        # band-pass around fsc, then demodulate against the burst
        chroma = 2 * fir_lp((x - self.blank) * lo, fs, 1.1e6, 49) / white
        mag = np.abs(ph)
        ph[mag < 1] = 1                          # a line without burst
        mag = np.maximum(mag, 1)
        killed = np.median(mag) < 30
        self.killed = killed
        if killed:
            return fir_lp(lum, fs, 5.0e6, 33), np.zeros_like(lum), np.zeros_like(lum)
        if self.s['color'] == 'ntsc':
            # burst = -sin -> phasor of "sin" axis (U) = -burst; sin = Im-convention:
            # A sin(wt+p) -> -j A e^{jp};  U sin + V cos -> (V - jU) e^{jp}
            ref = -ph / mag                      # phasor of +sin
            z = chroma * np.conj(ref)[:, None]   # sin -> 1, cos -> j
            u, v = z.real, z.imag
        else:
            # PAL: burst swings +-45 deg around -U. The mean of two neighbouring
            # lines (referred to a common carrier) gives the -U axis.
            a = ph / mag
            nb = np.vstack([a[1:], a[-2:-1]]) if False else np.append(a[1:], a[-2])
            axis = a + nb
            axis /= np.abs(axis)
            ref = -axis
            sw = np.sign((a * np.conj(ref)).imag)      # +1: burst at +135 deg
            self.switch = sw
            z = chroma * np.conj(ref)[:, None]
            u, v = z.real, z.imag * sw[:, None]
            # delay line: average with the previous line
            u[1:] = (u[1:] + u[:-1]) / 2
            v[1:] = (v[1:] + v[:-1]) / 2
        # luma: notch out the subcarrier
        c = fir_lp((x - self.blank) * lo, fs, 0.9e6, 49)
        y = lum - 2 * (c * np.conj(lo)).real / white
        return fir_lp(y, fs, 5.5e6 if fsc > 4e6 else 4.5e6, 33), u, v

    def _secam(self, x, ix, base, pad, lum):
        fs = self.fs
        n = x.shape[1]
        nf = sfft.next_fast_len(n + 256)
        f = np.fft.fftfreq(nf, 1 / fs)
        X = np.fft.fft(x - self.blank, nf, axis=1)
        # receiver "bell" filter, inverse of the transmitter's anti-bell
        fp = np.where(f > 1e5, f, 1e5)
        F = fp / 4286e3 - 4286e3 / fp
        bell = (1 + 1.26j * F) / (1 + 16j * F)
        band = np.exp(-(np.abs(fp - 4.3e6) / 1.3e6) ** 6)
        z = np.fft.ifft(2 * X * bell * band * (f > 1e5), axis=1)[:, :n]
        self.carrier = np.abs(z)
        self.killed = np.median(self.carrier[:, pad + int(self.us(7)):pad + int(self.us(9.8))]) < 20
        if self.killed:                          # no carrier on the back porch: black and white
            return fir_lp(lum, fs, 5.0e6, 33), np.zeros_like(lum), np.zeros_like(lum)
        inst = np.zeros(x.shape)
        inst[:, 1:] = np.angle(z[:, 1:] * np.conj(z[:, :-1])) * fs / 2 / np.pi
        # line identity from the undeviated carrier on the back porch
        a, b = pad + int(self.us(7.0)), pad + int(self.us(9.8))
        porch = inst[:, a:b].mean(1)
        self.porch = porch
        isr = porch > 4328125
        dev = np.where(isr[:, None], inst - 4406250, inst - 4250000)
        dev[:, :pad + int(self.us(6.2))] = 0
        # de-emphasis (1+jf/255k)/(1+jf/85k), then 1.3 MHz low-pass
        w1, w2 = 2 * np.pi * 85e3, 2 * np.pi * 255e3
        bz, az = signal.bilinear([1 / w2, 1], [1 / w1, 1], fs)
        d = signal.lfilter(bz, az, dev, axis=1)
        d = fir_lp(d, fs, 1.0e6, 65)
        dr = d / 280e3
        db = d / 230e3
        L = len(base)
        u, v = np.zeros(x.shape), np.zeros(x.shape)
        for i in range(L):
            j = i - 1 if i else 1
            r, bb = (i, j) if isr[i] else (j, i)
            v[i] = 0.877 * dr[r] / -1.902
            u[i] = 0.492 * db[bb] / 1.505
        self.isr = isr
        # luma: remove the FM carrier with a band-stop
        c = np.fft.ifft(2 * X * np.exp(-(np.abs(fp - 4.3e6) / 0.75e6) ** 4) * (f > 1e5), axis=1)[:, :n].real
        y = lum - c / 700
        return fir_lp(y, fs, 5.0e6, 33), u, v
