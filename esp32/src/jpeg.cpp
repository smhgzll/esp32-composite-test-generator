#include "jpeg.h"

#include <string.h>

#include "cvbs_core.h"

namespace {

struct Huff {
  uint16_t fast[512];     // 9-bit lookup: length << 8 | symbol, 0 = longer code
  int32_t maxcode[18];    // left aligned to 16 bits
  int16_t delta[17];
  uint8_t sym[256];
  bool ok;
};

struct Comp {
  uint8_t id, h, v, tq, td, ta;
  int pred;
};

// One decoder at a time; keeping this static saves heap and stack.
Huff huff[2][2];          // [dc/ac][id]
uint16_t quant[4][64];    // zigzag order
Comp comp[3];
uint8_t blockY[4][64], blockC[2][64];
int16_t coef[64];

const volatile uint32_t *words;   // volatile: never narrow to a byte access
size_t src, srcEnd;               // byte offsets
inline uint8_t at(size_t i) { return words[i >> 2] >> (i & 3) * 8; }
uint32_t bitBuf;
int bitCnt;

const uint8_t zigzag[64] = {
    0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,  12, 19, 26, 33, 40, 48,
    41, 34, 27, 20, 13, 6,  7,  14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23,
    30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};

inline void refill() {
  while (bitCnt <= 24) {
    uint32_t b = 0;
    if (src < srcEnd) {
      b = at(src);
      if (b != 0xFF) src++;
      else if (src + 1 < srcEnd && at(src + 1) == 0) src += 2;
      else b = 0;                       // marker or end of data: feed zeros
    }
    bitBuf |= b << (24 - bitCnt);
    bitCnt += 8;
  }
}

inline int decodeSym(const Huff &h) {
  refill();
  const int f = h.fast[bitBuf >> 23];
  if (f) {
    bitBuf <<= f >> 8;
    bitCnt -= f >> 8;
    return f & 255;
  }
  const int32_t v = bitBuf >> 16;
  int n = 10;
  while (n <= 16 && v >= h.maxcode[n]) n++;
  if (n > 16) return -1;
  const int s = h.sym[((bitBuf >> (32 - n)) + h.delta[n]) & 255];
  bitBuf <<= n;
  bitCnt -= n;
  return s;
}

inline int receive(int n) {             // n = 1..15, sign extended
  refill();
  const int v = bitBuf >> (32 - n);
  const bool pos = bitBuf >> 31;
  bitBuf <<= n;
  bitCnt -= n;
  return pos ? v : v - (1 << n) + 1;
}

bool buildHuff(Huff &h, size_t bits, int count) {   // offset of the 16 counts
  memset(&h, 0, sizeof h);
  for (int i = 0; i < count; i++) h.sym[i] = at(bits + 16 + i);
  int code = 0, k = 0;
  for (int n = 1; n <= 16; n++) {
    h.delta[n] = k - code;
    for (int i = 0; i < at(bits + n - 1); i++, k++, code++) {
      if (code >= 1 << n) return false;
      if (n <= 9)
        for (int j = 0; j < 1 << (9 - n); j++) h.fast[(code << (9 - n)) + j] = n << 8 | h.sym[k];
    }
    h.maxcode[n] = code << (16 - n);
    code <<= 1;
  }
  return h.ok = true;
}

// Real coefficients stay below 1024 plus rounding; more only comes from damaged
// data and would overflow the IDCT.
inline int16_t limit(int v) { return v < -1535 ? -1535 : v > 1535 ? 1535 : v; }
inline uint8_t clamp(int v) { return (unsigned)v > 255 ? (v < 0 ? 0 : 255) : v; }

// Integer IDCT after Loeffler/Ligtenberg/Moschytz, 12-bit constants.
#define F(x) ((int)((x) * 4096 + 0.5))
#define IDCT_1D(s0, s1, s2, s3, s4, s5, s6, s7)                              \
  int p2 = s2, p3 = s6, p1 = (p2 + p3) * F(0.5411961f);                       \
  int t2 = p1 - p3 * F(1.847759065f), t3 = p1 + p2 * F(0.765366865f);         \
  p2 = s0; p3 = s4;                                                           \
  int t0 = (p2 + p3) * 4096, t1 = (p2 - p3) * 4096;                           \
  const int x0 = t0 + t3, x3 = t0 - t3, x1 = t1 + t2, x2 = t1 - t2;           \
  t0 = s7; t1 = s5; t2 = s3; t3 = s1;                                         \
  p3 = t0 + t2;                                                               \
  int p4 = t1 + t3;                                                           \
  p1 = t0 + t3; p2 = t1 + t2;                                                 \
  const int p5 = (p3 + p4) * F(1.175875602f);                                 \
  t0 *= F(0.298631336f); t1 *= F(2.053119869f);                               \
  t2 *= F(3.072711026f); t3 *= F(1.501321110f);                               \
  p1 = p5 - p1 * F(0.899976223f); p2 = p5 - p2 * F(2.562915447f);             \
  p3 = -p3 * F(1.961570560f); p4 = -p4 * F(0.390180644f);                     \
  t3 += p1 + p4; t2 += p2 + p3; t1 += p2 + p4; t0 += p1 + p3;

void idct(uint8_t *out, int last) {
  if (last == 0) {
    memset(out, clamp(((coef[0] + 4) >> 3) + 128), 64);
    return;
  }
  int tmp[64];
  for (int i = 0; i < 8; i++) {
    const int16_t *d = coef + i;
    int *v = tmp + i;
    if (!(d[8] | d[16] | d[24] | d[32] | d[40] | d[48] | d[56])) {
      const int dc = d[0] * 4;
      for (int j = 0; j < 64; j += 8) v[j] = dc;
      continue;
    }
    IDCT_1D(d[0], d[8], d[16], d[24], d[32], d[40], d[48], d[56])
    const int r = 512;
    v[0] = (x0 + t3 + r) >> 10;  v[56] = (x0 - t3 + r) >> 10;
    v[8] = (x1 + t2 + r) >> 10;  v[48] = (x1 - t2 + r) >> 10;
    v[16] = (x2 + t1 + r) >> 10; v[40] = (x2 - t1 + r) >> 10;
    v[24] = (x3 + t0 + r) >> 10; v[32] = (x3 - t0 + r) >> 10;
  }
  for (int i = 0; i < 8; i++, out += 8) {
    const int *v = tmp + i * 8;
    IDCT_1D(v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7])
    const int r = 65536 + (128 << 17);
    out[0] = clamp((x0 + t3 + r) >> 17); out[7] = clamp((x0 - t3 + r) >> 17);
    out[1] = clamp((x1 + t2 + r) >> 17); out[6] = clamp((x1 - t2 + r) >> 17);
    out[2] = clamp((x2 + t1 + r) >> 17); out[5] = clamp((x2 - t1 + r) >> 17);
    out[3] = clamp((x3 + t0 + r) >> 17); out[4] = clamp((x3 - t0 + r) >> 17);
  }
}

bool decodeBlock(Comp &c, uint8_t *out) {
  const uint16_t *q = quant[c.tq];
  memset(coef, 0, sizeof coef);
  int s = decodeSym(huff[0][c.td]);
  if (s < 0 || s > 11) return false;
  if (s) c.pred += receive(s);
  c.pred = c.pred < -32768 ? -32768 : c.pred > 32767 ? 32767 : c.pred;
  coef[0] = limit(c.pred * q[0]);
  int last = 0;
  const Huff &ac = huff[1][c.ta];
  for (int k = 1; k < 64; k++) {
    const int rs = decodeSym(ac);
    if (rs < 0) return false;
    s = rs & 15;
    if (!s) {
      if (rs != 0xF0) break;
      k += 15;
      continue;
    }
    k += rs >> 4;
    if (k > 63) return false;
    coef[zigzag[k]] = limit(receive(s) * q[k]);
    last = k;
  }
  idct(out, last);
  return true;
}

// Copies one decoded MCU to the framebuffer at (x, y), clipped.
void storeMcu(int x, int y, int H, int V, bool gray) {
  for (int b = 0; b < H * V; b++) {
    const int bx = x + (b % H) * 8, by = y + (b / H) * 8;
    if (bx <= -8 || bx >= fb.w) continue;
    const int x0 = bx < 0 ? -bx : 0, x1 = bx + 8 > fb.w ? fb.w - bx : 8;
    for (int j = 0; j < 8; j++)
      if (by + j >= 0 && by + j < fb.h)
        memcpy(fb.y[by + j] + bx + x0, blockY[b] + j * 8 + x0, x1 - x0);
  }
  // One framebuffer chroma sample covers 4 x 2 luma pixels.
  const int nx = 4 / H, ny = 2 / V, shift = (H == 1 ? 2 : 1) + (V == 1 ? 1 : 0);
  for (int j = 0; j < 4 * V; j++) {
    const int cy = y / 2 + j;
    if (cy < 0 || cy >= fb.h / 2) continue;
    for (int i = 0; i < 2 * H; i++) {
      const int cx = x / 4 + i;
      if (cx < 0 || cx >= fb.w / 4) continue;
      uint8_t *d = fb.c[cy] + 2 * cx;
      if (gray) { d[0] = d[1] = 128; continue; }
      int cb = 0, cr = 0;
      for (int v = 0; v < ny; v++)
        for (int u = 0; u < nx; u++) {
          const int k = (j * ny + v) * 8 + i * nx + u;
          cb += blockC[0][k];
          cr += blockC[1][k];
        }
      d[0] = (cb + (1 << shift >> 1)) >> shift;
      d[1] = (cr + (1 << shift >> 1)) >> shift;
    }
  }
}

}  // namespace

const char *jpegDecode(const uint32_t *data, size_t end, JpegRowWait wait) {
  words = data;
  if (end < 4 || at(0) != 0xFF || at(1) != 0xD8) return "not a JPEG";
  size_t p = 2;
  int w = 0, h = 0, nc = 0, restart = 0;
  uint8_t haveQ = 0;
  for (auto &t : huff) t[0].ok = t[1].ok = false;

  for (;;) {   // header segments up to SOS
    while (p < end && at(p) != 0xFF) p++;
    while (p < end && at(p) == 0xFF) p++;
    if (p + 3 > end) return "truncated header";
    const int m = at(p++), n = at(p) << 8 | at(p + 1);
    if (n < 2 || p + n > end) return "truncated header";
    size_t s = p + 2;
    const size_t e = p + n;
    p = e;
    if (m == 0xDB) {
      while (s < e) {
        const int t = at(s++), wide = t >> 4;
        if ((t & 15) > 3 || wide > 1 || s + (64 << wide) > e) return "bad DQT";
        for (int i = 0; i < 64; i++, s += 1 + wide) quant[t & 3][i] = wide ? at(s) << 8 | at(s + 1) : at(s);
        haveQ |= 1 << (t & 3);
      }
    } else if (m == 0xC4) {
      while (s < e) {
        const int t = at(s++);
        if (t & 0xEE || s + 16 > e) return "bad DHT";
        int count = 0;
        for (int i = 0; i < 16; i++) count += at(s + i);
        if (count > 256 || s + 16 + count > e) return "bad DHT";
        if (!buildHuff(huff[t >> 4][t & 1], s, count)) return "bad DHT";
        s += 16 + count;
      }
    } else if (m == 0xC0 || m == 0xC1) {
      if (s + 6 > e || at(s) != 8) return "bad SOF";
      h = at(s + 1) << 8 | at(s + 2);
      w = at(s + 3) << 8 | at(s + 4);
      nc = at(s + 5);
      if ((nc != 1 && nc != 3) || s + 6 + 3 * nc > e) return "unsupported components";
      if (!w || !h || w > 2048 || h > 2048) return "bad size";
      for (int i = 0; i < nc; i++) {
        const size_t c = s + 6 + 3 * i;
        comp[i] = {at(c), (uint8_t)(at(c + 1) >> 4), (uint8_t)(at(c + 1) & 15), (uint8_t)(at(c + 2) & 3), 0, 0, 0};
      }
      if (nc == 1) comp[0].h = comp[0].v = 1;
      else if (comp[1].h != 1 || comp[1].v != 1 || comp[2].h != 1 || comp[2].v != 1)
        return "unsupported subsampling";
      if (comp[0].h < 1 || comp[0].h > 2 || comp[0].v < 1 || comp[0].v > 2) return "unsupported subsampling";
    } else if (m > 0xC1 && m < 0xD0 && m != 0xC8 && m != 0xCC) {
      return "progressive JPEG not supported";
    } else if (m == 0xDD) {
      if (s + 2 > e) return "bad DRI";
      restart = at(s) << 8 | at(s + 1);
    } else if (m == 0xDA) {
      if (!nc) return "no SOF";
      if (s + 1 + 2 * nc > e || at(s) != nc) return "bad SOS";
      for (int i = 0; i < nc; i++) {
        if (at(s + 1 + 2 * i) != comp[i].id) return "bad SOS";
        comp[i].td = at(s + 2 + 2 * i) >> 4 & 1;
        comp[i].ta = at(s + 2 + 2 * i) & 1;
        if (!huff[0][comp[i].td].ok || !huff[1][comp[i].ta].ok || !(haveQ >> comp[i].tq & 1))
          return "missing table";
      }
      break;
    } else if (m == 0xD9) {
      return "no image data";
    }
  }

  src = p;
  srcEnd = end;
  bitBuf = 0;
  bitCnt = 0;
  const int H = comp[0].h, V = comp[0].v, mw = 8 * H, mh = 8 * V;
  // Arithmetic shift rounds down for negative (cropped) offsets, keeping the
  // chroma grid aligned.
  const int ox = ((fb.w - w) >> 3) * 4, oy = ((fb.h - h) >> 2) * 2;
  int left = restart;
  for (int y = 0; y < h; y += mh) {
    if (wait) wait(oy + y, oy + y + mh);
    for (int x = 0; x < w; x += mw) {
      if (restart && left-- == 0) {
        while (src + 1 < srcEnd && !(at(src) == 0xFF && at(src + 1) >= 0xD0 && at(src + 1) <= 0xD7)) src++;
        src += 2;
        if (src > srcEnd) return "corrupt data";
        bitBuf = 0;
        bitCnt = 0;
        for (Comp &c : comp) c.pred = 0;
        left = restart - 1;
      }
      for (int b = 0; b < H * V; b++)
        if (!decodeBlock(comp[0], blockY[b])) return "corrupt data";
      for (int c = 1; c < nc; c++)
        if (!decodeBlock(comp[c], blockC[c - 1])) return "corrupt data";
      storeMcu(ox + x, oy + y, H, V, nc == 1);
    }
  }
  return nullptr;
}
