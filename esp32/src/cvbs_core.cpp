#include "cvbs_core.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include <initializer_list>

// ---------------------------------------------------------------- standards
// PAL / NTSC run at exactly 4 x subcarrier, so a chroma sample is just +-U or
// +-V and needs no multiplication. SECAM is FM, so any clock will do: 17.75 MHz
// gives exactly 1136 samples per 64 us line.
#define T625 4.7f, 2.35f, 27.3f, 5.6f
#define T525 4.7f, 2.3f, 27.1f, 5.3f
const StdInfo kStd[STD_COUNT] = {
    {"pal", "PAL B/G/I 625/50", 4 * 4433618.75, 1135, 625, COL_PAL, 3, 304, 288,
     300, 700, 0, 300, T625, 10, 10.5f, 52.0f},
    {"secam", "SECAM 625/50", 1136 * 15625.0, 1136, 625, COL_SECAM, 3, 304, 288,
     300, 700, 0, 161, T625, 0, 10.5f, 52.0f},
    {"ntsc", "NTSC-M 525/60", 4 * 315e6 / 88, 910, 525, COL_NTSC, 2, 368, 240,
     286, 714, 53.6f, 286, T525, 9, 9.4f, 52.6f},
    {"ntscj", "NTSC-J 525/60", 4 * 315e6 / 88, 910, 525, COL_NTSC, 2, 368, 240,
     286, 714, 0, 286, T525, 9, 9.4f, 52.6f},
    {"palm", "PAL-M 525/60", 4 * 3575611.49, 909, 525, COL_PAL, 2, 368, 240,
     286, 714, 53.6f, 286, 4.7f, 2.3f, 27.1f, 5.8f, 9, 9.4f, 52.6f},
    {"paln", "PAL-N 625/50", 4 * 3582056.25, 917, 625, COL_PAL, 3, 248, 288,
     300, 700, 0, 300, T625, 9, 10.5f, 52.0f},
    {"pal60", "PAL-60 525/60", 4 * 4433618.75, 1127, 525, COL_PAL, 3, 304, 240,
     300, 700, 0, 300, T525, 10, 9.4f, 52.6f},
};

// -------------------------------------------------------------------- state
enum : uint8_t {
  PULSE_NONE = 0, PULSE_HSYNC = 1, PULSE_EQ = 2, PULSE_BROAD = 3,  // bits 0-1,
  L_BURST = 0x10, L_ACTIVE = 0x20, L_IDENT = 0x40, L_FIELD = 0x80  // 2-3: 2nd half
};

static const int SYNC_OFS = 8;       // sync leading edge, samples into the line
static const int AMP_LEVELS = 26, PHASE_STEPS = 64;

FrameBuf fb;
volatile uint32_t cvbsField;
volatile int cvbsBeamRow;

static CvbsConfig cfg;
// Everything the interrupt touches must be in RAM (flash may be unavailable
// while settings are being written), hence no const tables below.
static int16_t rowRef[CVBS_MAX_ROWS];   // luma row (chroma row = half), -1: raw line
static uint16_t rawLine[CVBS_MAX_RAW];
static uint8_t lineType[626];
static int16_t lineRow[626];
static uint16_t tabY[256];
static int16_t tabU[256], tabUn[256], tabV[256], tabVn[256];
static uint32_t tabYY[2][256];              // SECAM: two dithered samples in one word
static int32_t tabDr[256], tabDb[256];      // SECAM: phase increments
static int32_t identDr[76], identDb[76];
static uint8_t identC[152];
static uint32_t fmLut[AMP_LEVELS * PHASE_STEPS];   // two consecutive samples each

static struct {
  int spl, odd, lines, active, actStart, actEnd, blkStart, blkEnd;
  int px, groups, half, burst, burstLen, h;
  int width[4];
  ColorSys sys;
  bool color;
  uint16_t sync, blank, black, edge[3];
  int16_t burstU, burstV, burstVn;
  int32_t incR, incB, incMin, incMax, preGain, preK;
  // running
  uint32_t count;
  int line, quad, tri, field;
  uint32_t phase;
} g;

const CvbsConfig &cvbsConfig() { return cfg; }
const StdInfo &cvbsStd() { return kStd[cfg.std]; }

// -------------------------------------------------------------- framebuffer
// The ESP32 heap is fragmented, so the frame is spread over small chunks.
// 3680 bytes suit the row lengths of all standards best (110 KB in total).
static const int CHUNK = 3680, CHUNKS = 30;
static uint8_t *chunk[CHUNKS];

bool cvbsAllocFrame() {
  for (int i = 0; i < CHUNKS; i++)
    if (!chunk[i] && !(chunk[i] = (uint8_t *)malloc(CHUNK))) return false;
  return true;
}

static void layoutFrame(int w, int h) {
  int n = 0, used = 0;
  auto take = [&](int bytes) {
    if (used + bytes > CHUNK) { n++; used = 0; }
    uint8_t *p = chunk[n] + used;
    used += bytes;
    return p;
  };
  fb.w = w;
  fb.h = h;
  for (int i = 0; i < h; i++) memset(fb.y[i] = take(w), 0, w);
  for (int i = 0; i < h / 2; i++) memset(fb.c[i] = take(w / 2), 128, w / 2);
}

void cvbsShowFrame() {
  for (int r = 0; r < 2 * fb.h; r++) rowRef[r] = r / 2;
}
void cvbsMapRow(int r, int line) { rowRef[r] = 2 * line; }
void cvbsMapRaw(int r) { rowRef[r] = -1; }
int cvbsRawSize() { return g.active; }

// ------------------------------------------------------------ configuration
static float codesPerMv;   // DAC steps (x256) per millivolt

static void buildLines(bool is625, bool interlaced) {
  memset(lineType, 0, sizeof lineType);
  for (int16_t &r : lineRow) r = -1;
  auto set = [](int l, int a, int b) { lineType[l] = a | b << 2; };
  const int E = PULSE_EQ, B = PULSE_BROAD, H = PULSE_HSYNC;
  if (is625) {
    g.lines = interlaced ? 625 : 312;
    for (int l = 1; l <= 625; l++) set(l, H, 0);
    set(1, B, B); set(2, B, B); set(3, B, E); set(4, E, E); set(5, E, E);
    set(311, E, E); set(312, E, E); set(313, E, B); set(314, B, B); set(315, B, B);
    set(316, E, E); set(317, E, E); set(318, E, 0);
    set(623, H, E); set(624, E, E); set(625, E, E);
    for (int l = 7; l <= 310; l++) lineType[l] |= L_BURST;
    for (int l = 320; l <= 622; l++) lineType[l] |= L_BURST;
    for (int r = 0; r < 288; r++) {
      lineRow[23 + r] = 2 * r;
      if (r < 287) lineRow[336 + r] = 2 * r + 1;
    }
    for (int l = 7; l <= 15; l++) lineType[l] |= L_IDENT, lineType[l + 313] |= L_IDENT;
    lineType[1] |= L_FIELD;
    lineType[313] |= L_FIELD;
  } else {
    g.lines = interlaced ? 525 : 262;
    for (int l = 1; l <= 525; l++) set(l, H, 0);
    for (int l : {1, 2, 3, 7, 8, 9, 264, 265, 270, 271}) set(l, E, E);
    for (int l : {4, 5, 6, 267, 268}) set(l, B, B);
    set(263, H, E); set(266, E, B); set(269, B, E); set(272, E, 0);
    for (int l = 10; l <= 525; l++)
      if (l < 264 || l > 272) lineType[l] |= L_BURST;
    for (int r = 0; r < 240; r++) {   // field 2 is the upper one in 525 systems
      lineRow[23 + r] = 2 * r + 1;
      lineRow[285 + r] = 2 * r;
    }
    lineType[1] |= L_FIELD;
    lineType[264] |= L_FIELD;
  }
  for (int l = 1; l <= 625; l++)
    if (lineRow[l] >= 0) lineType[l] |= L_ACTIVE;
}

static void buildSecam(double fs, double mv) {
  const double U = 4294967296.0 / fs;   // Hz -> phase increment
  g.incR = lround(4406250 * U);         // 282 fH
  g.incB = lround(4250000 * U);         // 272 fH
  g.incMin = lround(3900000 * U);
  g.incMax = lround(4756250 * U);
  for (int i = 0; i < 256; i++) {
    double d = cfg.color ? 2.668 * (i - 128) / 255.0 : 0;
    tabDr[i] = g.incR + lround(-d * 280e3 * U);
    tabDb[i] = g.incB + lround(d * 230e3 * U);
  }
  // Field identification: Dr lines ramp to 4.756 MHz, Db lines to 3.900 MHz.
  for (int i = 0; i < 76; i++) {
    double t = i * 12 / fs / 15e-6;
    if (t > 1) t = 1;
    identDr[i] = g.incR + lround(350e3 * t * U);
    identDb[i] = g.incB + lround(-350e3 * t * U);
    identC[2 * i] = identC[2 * i + 1] = i;
  }
  // Low frequency pre-emphasis (1+jf/85k)/(1+jf/255k), one step = 6 samples.
  double wt = 2 * M_PI * 255e3 * 6 / fs, k = 1 - exp(-wt);
  g.preK = lround(k * 16384);
  g.preGain = lround(2 * k / wt * 16384);
  // "Anti-bell" filter: carrier amplitude and phase depend on the frequency.
  for (int a = 0; a < AMP_LEVELS; a++) {
    double f = ((g.incMin >> 23) + a + 0.5) * (1 << 23) / U;
    double F = f / 4286e3 - 4286e3 / f;
    double amp = mv * 80.5 * sqrt((1 + 256 * F * F) / (1 + 1.5876 * F * F));
    double ph = atan(16 * F) - atan(1.26 * F);
    // Each entry holds this sample and the next one. The table row already
    // tells the frequency closely enough (17 kHz) to know where that one is.
    // Signed halves in one 32-bit sum: fine as long as the total stays positive.
    for (int p = 0; p < PHASE_STEPS; p++) {
      const double x = 2 * M_PI * (p + 0.5) / PHASE_STEPS + ph;
      fmLut[a * PHASE_STEPS + p] = lround(amp * sin(x)) * 65536 + lround(amp * sin(x + 2 * M_PI * f / fs));
    }
  }
}

void cvbsConfigure(const CvbsConfig &c) {
  cfg = c;
  if (cfg.gain < 0.3f) cfg.gain = 0.3f;
  if (cfg.gain > 2.6f) cfg.gain = 2.6f;
  const StdInfo &s = kStd[cfg.std];
  const double us = s.fs * 1e-6;
  g.sys = s.color;
  g.color = cfg.color;
  g.spl = s.spl;
  g.odd = s.spl & 1;
  g.half = SYNC_OFS + s.spl / 2;
  g.px = s.pxSamples;
  g.groups = s.w / 4;
  g.active = s.w * s.pxSamples;
  g.h = s.h;
  g.width[PULSE_NONE] = 0;
  g.width[PULSE_HSYNC] = lround(s.hsyncUs * us);
  g.width[PULSE_EQ] = lround(s.eqUs * us);
  g.width[PULSE_BROAD] = lround(s.broadUs * us);
  g.burst = SYNC_OFS + lround(s.burstUs * us);
  g.burstLen = lround(s.burstCycles * 4);
  g.blkStart = SYNC_OFS + lround(s.actUs * us);
  g.blkEnd = SYNC_OFS + lround((s.actUs + s.actLenUs) * us);
  g.actStart = (g.blkStart + (g.blkEnd - g.blkStart - g.active) / 2) & ~1;
  g.actEnd = g.actStart + g.active;

  // Levels. The DAC spans 0..3.3 V in 255 steps; sync tip sits at code 0.
  const double mv = codesPerMv = 255.0 / 3300 * 256 * cfg.gain;
  g.sync = 0x80;
  g.blank = (int)lround(s.syncMv * mv / 256) * 256 + 0x80;
  g.black = g.blank + lround(s.setupMv * mv);
  const double span = (s.whiteMv - s.setupMv) * mv;
  for (int i = 0; i < 3; i++) g.edge[i] = lround(g.blank - (g.blank - g.sync) * (0.15 + 0.35 * i));
  for (int i = 0; i < 256; i++) {
    // Rounding is done by the dither below, so take 0x80 off again.
    tabY[i] = g.black - 0x80 + lround(span * i / 255);
    double d = cfg.color ? span * (i - 128) / 255 : 0;
    tabU[i] = lround(d * 0.872);    // 0.492/0.564
    tabV[i] = lround(d * 1.230);    // 0.877/0.713
    tabUn[i] = -tabU[i];
    tabVn[i] = -tabV[i];
  }
  const double b = cfg.color ? s.burstMv / 2 * mv : 0;
  if (s.color == COL_PAL) {         // +-135 degrees
    g.burstU = -lround(b * M_SQRT1_2);
    g.burstV = lround(b * M_SQRT1_2);
  } else {                          // 180 degrees
    g.burstU = -lround(b);
    g.burstV = 0;
  }
  g.burstVn = -g.burstV;
  if (s.color == COL_SECAM) {
    buildSecam(s.fs, mv);
    for (int i = 0; i < 256; i++) {
      tabYY[0][i] = tabY[i] * 0x10001u + 0x006000E0;
      tabYY[1][i] = tabY[i] * 0x10001u + 0x002000A0;
    }
  }

  buildLines(s.lines == 625, cfg.interlaced);
  g.count = 0;
  g.line = 1;
  g.quad = 0;
  g.tri = 0;
  g.field = 0;
  layoutFrame(s.w, s.h);
  cvbsShowFrame();
}

void cvbsSetRaw(int i, float luma) {
  const StdInfo &s = kStd[cfg.std];
  if (i >= 0 && i < CVBS_MAX_RAW)
    rawLine[i] = lround(g.black + luma * (s.whiteMv - s.setupMv) * codesPerMv);
}

int cvbsLineLength(int i) { return g.odd ? (i & 1 ? g.spl - 1 : g.spl + 1) : g.spl; }

// ---------------------------------------------------------------- rendering
// The I2S peripheral sends the upper half of each 32-bit word first, so sample
// n lives at index n^1.
#ifdef __clang__
#define FAST IRAM_ATTR
#else
#define FAST __attribute__((optimize("O3"))) IRAM_ATTR
#endif

static inline __attribute__((always_inline)) void put(uint16_t *b, int i, int v) { b[i ^ 1] = v; }

static FAST void fill(uint16_t *b, int from, int to, uint32_t v) {
  if (from >= to) return;
  if (from & 1) put(b, from++, v);
  if (to & 1) put(b, --to, v);
  uint32_t *p = (uint32_t *)(b + from), vv = v | v << 16;
  for (int n = (to - from) >> 1; n > 0; n--) *p++ = vv;
}

static FAST void pulse(uint16_t *b, int at, int width) {
  // 10-90 % edges over three samples, about 200 ns
  put(b, at - 1, g.edge[0]);
  put(b, at, g.edge[1]);
  put(b, at + 1, g.edge[2]);
  fill(b, at + 2, at + width - 1, g.sync);
  put(b, at + width - 1, g.edge[2]);
  put(b, at + width, g.edge[1]);
  put(b, at + width + 1, g.edge[0]);
}

static inline __attribute__((always_inline)) int iabs(int v) { return v < 0 ? -v : v; }
static inline __attribute__((always_inline)) int imin(int a, int b) { return a < b ? a : b; }
static inline __attribute__((always_inline)) int imax(int a, int b) { return a > b ? a : b; }

// GCC 8 never uses the Xtensa scaled-add and funnel-shift instructions here, and
// it masks values that need no masking. These helpers cut SECAM from 95 % of the
// available time per line to about 60 %.
#ifdef __XTENSA__
static inline __attribute__((always_inline)) uint32_t scaled4(uint32_t i, uint32_t base) {
  uint32_t r;
  asm("addx4 %0, %1, %2" : "=r"(r) : "r"(i), "r"(base));
  return r;
}
static inline __attribute__((always_inline)) uint32_t loHi(uint32_t a, uint32_t b) {
  uint32_t r;
  asm("ssai 16\n src %0, %1, %2" : "=r"(r) : "r"(a), "r"(b));   // GCC sets SAR anew for each of its own shifts
  return r;
}
static inline __attribute__((always_inline)) uint32_t scaled2(uint32_t i, uint32_t base) {
  uint32_t r;
  asm("addx2 %0, %1, %2" : "=r"(r) : "r"(i), "r"(base));
  return r;
}
#define OPAQUE(v) asm("" : "+r"(v))   // hides a value's origin from the optimizer
typedef uint32_t Addr;
#else
typedef uintptr_t Addr;
static inline Addr scaled4(uint32_t i, Addr base) { return base + i * 4; }
static inline Addr scaled2(uint32_t i, Addr base) { return base + i * 2; }
#define OPAQUE(v)
static inline uint32_t loHi(uint32_t a, uint32_t b) { return a << 16 | b >> 16; }
#endif
static inline __attribute__((always_inline)) uint32_t word(Addr table, uint32_t i) {
  return *(const uint32_t *)scaled4(i, table);
}

// PAL / NTSC active line. With four samples per subcarrier cycle the chroma is
// x0, x1, -x0, -x1, ... where x0/x1 are +-U or +-V depending on line phase.
// B = parity of the first sample, PX = samples per pixel (2 or 3).
template <int B, int PX>
static inline __attribute__((always_inline)) void qam(uint16_t *d, const uint8_t *y, const uint8_t *c, int quad,
                                                      bool vneg, int line) {
  const int16_t *tv = vneg ? tabVn : tabV, *tvn = vneg ? tabV : tabVn;
  const int16_t *t0, *t1;
  int o0 = !(quad & 1), o1 = quad & 1;     // which of Cb (0) / Cr (1) comes first
  if (quad == 0) t0 = tv, t1 = tabU;
  else if (quad == 1) t0 = tabU, t1 = tvn;
  else if (quad == 2) t0 = tvn, t1 = tabUn;
  else t0 = tabUn, t1 = tv;
  // Two-level dither at half the sample rate plus a line offset: hides the
  // coarse 8-bit DAC steps without adding anything at the subcarrier.
  const int da = line & 1 ? 0x20 : 0x60, db = da + 0x80;
  const Addr ty = (Addr)tabY;
#define S(j, v) d[(B + (j)) ^ 1] = (v)
#define LUMA(i)                                                      \
  v = imin(imax(*(const uint16_t *)scaled2(y[i], ty), lo), hi);      \
  OPAQUE(v)
  for (int n = g.groups; n > 0; n--) {
    const int x0 = *(const int16_t *)scaled2(c[o0], (Addr)t0), x1 = *(const int16_t *)scaled2(c[o1], (Addr)t1);
    const int a0 = iabs(x0), a1 = iabs(x1);
    // Illegal colours (e.g. black text on red, chroma is low resolution) would
    // reach below sync; lift the luma just enough.
    const int lo = imax(a0, a1) + (imin(a0, a1) * 3 >> 3), hi = 0xFF00 - lo;
    int p0 = x0 + da, p1 = x1 + db, n0 = da - x0, n1 = db - x1, v;
    OPAQUE(p0); OPAQUE(p1); OPAQUE(n0); OPAQUE(n1);
    if (PX == 3) {
      LUMA(0);
      S(0, v + p0); S(1, v + p1); S(2, v + n0);
      LUMA(1);
      S(3, v + n1); S(4, v + p0); S(5, v + p1);
      LUMA(2);
      S(6, v + n0); S(7, v + n1); S(8, v + p0);
      LUMA(3);
      S(9, v + p1); S(10, v + n0); S(11, v + n1);
      d += 12;
    } else {
      LUMA(0);
      S(0, v + p0); S(1, v + p1);
      LUMA(1);
      S(2, v + n0); S(3, v + n1);
      LUMA(2);
      S(4, v + p0); S(5, v + p1);
      LUMA(3);
      S(6, v + n0); S(7, v + n1);
      d += 8;
    }
    y += 4;
    c += 2;
  }
#undef LUMA
}

// GCC ignores section attributes on templates (they would end up in flash), so
// each variant is instantiated inside a plain IRAM function.
#define QAM_LINE(name, B, PX)                                                                                \
  static FAST __attribute__((noinline)) void name(uint16_t *d, const uint8_t *y, const uint8_t *c, int quad, \
                                                  bool vneg, int line) {                                     \
    qam<B, PX>(d, y, c, quad, vneg, line);                                                                   \
  }
QAM_LINE(lineQam03, 0, 3)
QAM_LINE(lineQam13, 1, 3)
QAM_LINE(lineQam02, 0, 2)
QAM_LINE(lineQam12, 1, 2)

// SECAM active line: a numerically controlled oscillator, its frequency set by
// the pre-emphasised Dr or Db and its amplitude by the anti-bell curve. Works on
// steps of 6 samples = 2 pixels, writing two samples (one word) at a time.
static FAST uint32_t lineSecam(uint32_t *d, const uint8_t *y, const uint8_t *c, const int32_t *tab,
                               int32_t lp, uint32_t phase, int line) {
  const int32_t lo = g.incMin, hi = g.incMax, kg = g.preGain, k = g.preK;
  const Addr lut = (Addr)fmLut - (lo >> 23) * (PHASE_STEPS * 4);
  const Addr yy = (Addr)tabYY[line & 1], tb = (Addr)tab;
  uint32_t *const end = d + g.groups * 6;
  do {
    const int32_t x = word(tb, *c);
    c += 2;
#define STEP(Y0, Y1, D)                                                  \
  {                                                                      \
    const int32_t e = (x - lp) >> 14;                                    \
    const uint32_t inc = imin(imax(x + e * kg, lo), hi);                 \
    lp += e * k;                                                         \
    const Addr t = lut + (inc >> 23) * (PHASE_STEPS * 4);                \
    const uint32_t a = word(yy, Y0), b = word(yy, Y1);                   \
    (D)[0] = a + word(t, phase >> 26);                                   \
    phase += 2 * inc;                                                    \
    (D)[1] = loHi(a, b) + word(t, phase >> 26);                          \
    phase += 2 * inc;                                                    \
    (D)[2] = b + word(t, phase >> 26);                                   \
    phase += 2 * inc;                                                    \
  }
    STEP(y[0], y[1], d)
    STEP(y[2], y[3], d + 3)
#undef STEP
    y += 4;
    d += 6;
  } while (d != end);
  return phase;
}

// Carrier of constant frequency on top of `level` or of the raw luma line.
static FAST uint32_t carrier(uint16_t *b, int from, int to, const uint16_t *raw, uint32_t phase, uint32_t inc) {
  const uint32_t *t = fmLut + ((inc >> 23) - (g.incMin >> 23)) * PHASE_STEPS;
  const uint32_t blank = g.blank << 16 | g.blank;
  for (uint32_t *d = (uint32_t *)(b + from); from < to; from += 2) {
    uint32_t v = blank;
    if (raw) v = raw[0] << 16 | raw[1], raw += 2;
    *d++ = v + t[phase >> 26];
    phase += 2 * inc;
  }
  return phase;
}

static FAST void lineRaw(uint16_t *b, int at, int shift) {
  const uint16_t *s = rawLine;
  for (int i = at - shift, e = i + g.active; i < e; i++) put(b, i, *s++);
}

int IRAM_ATTR cvbsRenderLine(uint16_t *buf) {
  const int type = lineType[g.line], row = lineRow[g.line];
  // Lines with an odd sample count: DMA needs whole 32-bit words, so buffers
  // alternate between spl+1 and spl-1 samples and every second line starts one
  // sample "early" in its buffer. The signal itself stays perfectly regular.
  const int shift = g.odd & g.count & 1;
  const int len = g.odd ? g.spl + 1 - 2 * shift : g.spl;
  uint16_t *b = buf;

  if (type & L_FIELD) {
    cvbsBeamRow = -1;
    cvbsField = cvbsField + 1;
    g.field ^= 1;
  }
  const bool ref = type & L_ACTIVE;
  const uint8_t *py = nullptr, *pc = nullptr;   // stays null for a raw line
  if (ref) {
    cvbsBeamRow = row >> 1;
    const int src = rowRef[row];
    if (src >= 0) py = fb.y[src], pc = fb.c[src >> 1];
    fill(b, 0, g.blkStart - shift, g.blank);
    fill(b, g.blkStart - shift, g.actStart - shift, g.black);
    fill(b, g.actEnd - shift, g.blkEnd - shift, g.black);
    fill(b, g.blkEnd - shift, len, g.blank);
  } else {
    fill(b, 0, len, g.blank);
  }
  pulse(b, SYNC_OFS - shift, g.width[type & 3]);
  if (type >> 2 & 3) pulse(b, g.half - shift, g.width[type >> 2 & 3]);

  if (g.sys != COL_SECAM) {
    const bool vneg = g.sys == COL_PAL && (g.count & 1);
    if ((type & L_BURST) && g.color) {
      const int v = vneg ? g.burstVn : g.burstV, u = g.burstU;
      for (int k = g.burst, e = k + g.burstLen; k < e; k++) {
        const int q = (g.quad + k) & 3;
        const int s = q == 0 ? v : q == 1 ? u : q == 2 ? -v : -u;
        // soft start / stop, one sample at half amplitude
        put(b, k - shift, g.blank + (k == g.burst || k == e - 1 ? s >> 1 : s));
      }
    }
    if (ref) {
      if (!py) {
        lineRaw(b, g.actStart, shift);
      } else {
        const int q = (g.quad + g.actStart) & 3;
        uint16_t *d = b + g.actStart - 2 * shift;   // actStart is even
        if (g.px == 3) {
          if (shift) lineQam13(d, py, pc, q, vneg, g.line);
          else lineQam03(d, py, pc, q, vneg, g.line);
        } else {
          if (shift) lineQam12(d, py, pc, q, vneg, g.line);
          else lineQam02(d, py, pc, q, vneg, g.line);
        }
      }
    }
  } else {
    const bool isR = g.count & 1;    // Dr and Db alternate, continuously
    const bool ident = type & L_IDENT;
    if (g.color && (ref || ident)) {
      const int32_t inc = isR ? g.incR : g.incB;
      // Carrier phase is reversed on every third line and every other field to
      // make the dot pattern less visible.
      uint32_t ph = (g.tri == 2) != (g.field != 0) ? 0x80000000u : 0;
      ph = carrier(b, g.burst & ~1, g.actStart, nullptr, ph, inc);
      if (ident) {
        // black luma: any row of zeros would do, tabY[0] is black
        static uint8_t zero[368];
        lineSecam((uint32_t *)(b + g.actStart), zero, identC, isR ? identDr : identDb, inc, ph, g.line);
      } else if (py) {
        lineSecam((uint32_t *)(b + g.actStart), py, pc + isR, isR ? tabDr : tabDb, inc, ph, g.line);
      } else {
        carrier(b, g.actStart, g.actEnd, rawLine, ph, inc);
      }
    } else if (ref) {
      if (!py) lineRaw(b, g.actStart, 0);
      else lineQam03(b + g.actStart, py, pc, 0, false, g.line);  // tables are 0
    }
  }

  g.count++;
  g.quad = (g.quad + g.spl) & 3;
  if (++g.tri == 3) g.tri = 0;
  if (++g.line > g.lines) g.line = 1;
  return len;
}
