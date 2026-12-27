#include "patterns.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cvbs_core.h"

namespace {

struct Ycc { uint8_t y, cb, cr; };

uint8_t u8(float v) { return v < 0 ? 0 : v > 255 ? 255 : (uint8_t)(v + 0.5f); }

Ycc rgb(float r, float g, float b) {   // 0..1
  const float y = 0.299f * r + 0.587f * g + 0.114f * b;
  return {u8(255 * y), u8(128 + 255 * 0.564f * (b - y)), u8(128 + 255 * 0.713f * (r - y))};
}
const Ycc BLACK = {0, 128, 128}, WHITE = {255, 128, 128};

// --- pattern lines (full frame resolution vertically, few distinct lines)
void span(int line, int x0, int x1, Ycc c) {
  x0 = x0 < 0 ? 0 : x0;
  x1 = x1 > fb.w ? fb.w : x1;
  if (x0 >= x1) return;
  memset(patY(line) + x0, c.y, x1 - x0);
  for (int i = x0 / 4; i < (x1 + 3) / 4; i++) patC(line)[2 * i] = c.cb, patC(line)[2 * i + 1] = c.cr;
}
void rows(float from, float to, int line) {   // fractions of the picture height
  const int n = 2 * fb.h;
  for (int r = lroundf(from * n); r < lroundf(to * n); r++) cvbsMapRow(r, line);
}

// Bar edges rounded to the chroma grid so colour and luma change together.
int edge4(int i, int n) { return (i * fb.w / n + 2) & ~3; }

void barLine(int line, float white, float amp) {
  static const uint8_t order[8] = {7, 6, 3, 2, 5, 4, 1, 0};   // bit 2 R, 1 G, 0 B
  for (int i = 0; i < 8; i++) {
    const int c = order[i];
    const float a = i ? amp : white;
    span(line, edge4(i, 8), edge4(i + 1, 8), rgb(c >> 2 & 1 ? a : 0, c >> 1 & 1 ? a : 0, c & 1 ? a : 0));
  }
}

void smpte() {
  static const uint8_t top[7] = {7, 6, 3, 2, 5, 4, 1}, mid[7] = {1, 0, 5, 0, 3, 0, 7};
  for (int i = 0; i < 7; i++) {
    const int x0 = edge4(i, 7), x1 = edge4(i + 1, 7);
    auto c = [](int v) { return rgb(v >> 2 & 1 ? .75f : 0, v >> 1 & 1 ? .75f : 0, v & 1 ? .75f : 0); };
    span(0, x0, x1, c(top[i]));
    span(1, x0, x1, c(mid[i]));
  }
  // -I, 100 % white, +Q, black, PLUGE. Blacker-than-black does not exist in the
  // 8-bit framebuffer, so the PLUGE steps are 0, +2 and +4 %.
  span(2, 0, fb.w, BLACK);
  span(2, 0, edge4(5, 28), {0, 128 + 32, 128 - 35});
  span(2, edge4(5, 28), edge4(10, 28), WHITE);
  span(2, edge4(10, 28), edge4(15, 28), {0, 128 + 49, 128 + 23});
  span(2, edge4(63, 84), edge4(67, 84), {5, 128, 128});
  span(2, edge4(71, 84), edge4(75, 84), {10, 128, 128});
  rows(0, .67f, 0);
  rows(.67f, .75f, 1);
  rows(.75f, 1, 2);
}

void grid() {
  span(0, 0, fb.w, BLACK);
  span(1, 0, fb.w, WHITE);
  for (int i = 0; i <= 16; i++) {
    int x = i * (fb.w - 2) / 16;
    span(0, x, x + 2, WHITE);
  }
  rows(0, 1, 0);
  const int n = 2 * fb.h;
  for (int i = 0; i <= 12; i++) {
    const int r = i * (n - 2) / 12;
    cvbsMapRow(r, 1);          // one line in each field: no flicker
    cvbsMapRow(r + 1, 1);
  }
}

void checker() {
  for (int i = 0; i < 16; i++) {
    span(0, i * fb.w / 16, (i + 1) * fb.w / 16, i & 1 ? WHITE : BLACK);
    span(1, i * fb.w / 16, (i + 1) * fb.w / 16, i & 1 ? BLACK : WHITE);
  }
  for (int i = 0; i < 12; i++) rows(i / 12.f, (i + 1) / 12.f, i & 1);
}

// --- full bandwidth luma lines, generated at the DAC sample rate
double rate() { return cvbsStd().fs; }
void showRaw() { for (int r = 0; r < 2 * fb.h; r++) cvbsMapRaw(r); }

void multiburst() {
  static const float f625[] = {0.5f, 1.0f, 2.0f, 4.0f, 4.8f, 5.8f};
  static const float f525[] = {0.5f, 1.25f, 2.0f, 3.0f, 3.58f, 4.1f};
  const float *f = cvbsStd().lines == 625 ? f625 : f525;
  const int n = cvbsRawSize(), slot = n / 7;
  for (int i = 0; i < n; i++) {
    const int k = i / slot, t = i % slot;
    float v = 0.5f;
    if (k == 0) v = t < slot / 2 ? 1 : t < slot * 3 / 4 ? 0 : 0.5f;
    else if (k < 7 && t > slot / 10 && t < slot * 9 / 10)
      v += 0.35f * sinf(2 * (float)M_PI * f[k - 1] * 1e6f * (t - slot / 10) / rate());
    cvbsSetRaw(i, v);
  }
  showRaw();
}

void sweep() {   // 0.1 .. 6 MHz linear, with markers every 1 MHz
  const int n = cvbsRawSize();
  double ph = 0;
  int mhz = 0;
  for (int i = 0; i < n; i++) {
    const double f = 0.1e6 + 5.9e6 * i / n;
    ph += 2 * M_PI * f / rate();
    float v = 0.5f + 0.35f * sin(ph);
    if ((int)(f / 1e6) != mhz) mhz = f / 1e6, v = 1;
    cvbsSetRaw(i, v);
  }
  showRaw();
}

void pulseBar() {   // 2T pulse and bar: ringing, reflections, group delay
  const double T = cvbsStd().lines == 625 ? 100e-9 : 125e-9, fs = rate();
  const int n = cvbsRawSize();
  const double tp = n / fs * .22, b0 = n / fs * .40, b1 = n / fs * .88, tr = 2 * T;
  auto rise = [&](double t) { return t <= 0 ? 0 : t >= tr ? 1 : 0.5 - 0.5 * cos(M_PI * t / tr); };
  for (int i = 0; i < n; i++) {
    const double t = i / fs, d = fabs(t - tp);
    double v = d < 2 * T ? 0.5 + 0.5 * cos(M_PI * d / (2 * T)) : 0;
    v += rise(t - b0) - rise(t - b1);
    cvbsSetRaw(i, v);
  }
  showRaw();
}

// --- framebuffer drawing (field resolution)
void rect(int x0, int y0, int x1, int y1, Ycc c) {
  x0 = x0 < 0 ? 0 : x0; y0 = y0 < 0 ? 0 : y0;
  x1 = x1 > fb.w ? fb.w : x1; y1 = y1 > fb.h ? fb.h : y1;
  if (x0 >= x1) return;
  for (int y = y0; y < y1; y++) {
    memset(fb.y[y] + x0, c.y, x1 - x0);
    uint8_t *d = fb.c[y / 2];
    for (int i = x0 / 4; i < (x1 + 3) / 4; i++) d[2 * i] = c.cb, d[2 * i + 1] = c.cr;
  }
}
void lumaRect(int x0, int y0, int x1, int y1, uint8_t v) {
  x0 = x0 < 0 ? 0 : x0; y0 = y0 < 0 ? 0 : y0;
  x1 = x1 > fb.w ? fb.w : x1; y1 = y1 > fb.h ? fb.h : y1;
  for (int y = y0; y < y1 && x0 < x1; y++) memset(fb.y[y] + x0, v, x1 - x0);
}

// 5x7 font, column bytes, bit 0 = top
const char fontChars[] = " -./0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ";
const uint8_t font[][5] = {
    {0, 0, 0, 0, 0}, {8, 8, 8, 8, 8}, {0, 96, 96, 0, 0}, {32, 16, 8, 4, 2},
    {62, 81, 73, 69, 62}, {0, 66, 127, 64, 0}, {66, 97, 81, 73, 70}, {33, 65, 69, 75, 49},
    {24, 20, 18, 127, 16}, {39, 69, 69, 69, 57}, {60, 74, 73, 73, 48}, {1, 113, 9, 5, 3},
    {54, 73, 73, 73, 54}, {6, 73, 73, 41, 30}, {126, 17, 17, 17, 126}, {127, 73, 73, 73, 54},
    {62, 65, 65, 65, 34}, {127, 65, 65, 34, 28}, {127, 73, 73, 73, 65}, {127, 9, 9, 9, 1},
    {62, 65, 73, 73, 122}, {127, 8, 8, 8, 127}, {0, 65, 127, 65, 0}, {32, 64, 65, 63, 1},
    {127, 8, 20, 34, 65}, {127, 64, 64, 64, 64}, {127, 2, 12, 2, 127}, {127, 4, 8, 16, 127},
    {62, 65, 65, 65, 62}, {127, 9, 9, 9, 6}, {62, 65, 81, 33, 94}, {127, 9, 25, 41, 70},
    {70, 73, 73, 73, 49}, {1, 1, 127, 1, 1}, {63, 64, 64, 64, 63}, {31, 32, 64, 32, 31},
    {63, 64, 56, 64, 63}, {99, 20, 8, 20, 99}, {7, 8, 112, 8, 7}, {97, 81, 73, 69, 67}};

void text(int cx, int y, int sx, int sy, const char *s, uint8_t v) {
  int x = cx - (int)strlen(s) * 6 * sx / 2;
  for (; *s; s++, x += 6 * sx) {
    const char *p = strchr(fontChars, *s >= 'a' && *s <= 'z' ? *s - 32 : *s);
    if (!p) continue;
    for (int i = 0; i < 5; i++)
      for (int j = 0; j < 7; j++)
        if (font[p - fontChars][i] >> j & 1)
          lumaRect(x + i * sx, y + j * sy, x + (i + 1) * sx, y + (j + 1) * sy, v);
  }
}

void card() {
  const int w = fb.w, h = fb.h;
  // Background: grey with a white grid, 16 x 12 squares on a 4:3 screen
  rect(0, 0, w, h, {96, 128, 128});
  for (int i = 0; i <= 16; i++) lumaRect(i * (w - 2) / 16, 0, i * (w - 2) / 16 + 2, h, 235);
  for (int i = 0; i <= 12; i++) lumaRect(0, i * (h - 1) / 12, w, i * (h - 1) / 12 + 1, 235);
  // Circle, 10 squares in diameter
  const float ry = h * 5 / 12.f, rx = w * 5 / 16.f;
  for (int y = 0; y < h; y++) {
    const float dy = (y + 0.5f - h / 2.f) / ry;
    if (fabsf(dy) >= 1) continue;
    const int hw = lroundf(rx * sqrtf(1 - dy * dy));
    const int x0 = w / 2 - hw, x1 = w / 2 + hw;
    const float v = (dy + 1) / 2;             // 0 top .. 1 bottom
    static const uint8_t order[6] = {6, 3, 2, 5, 4, 1};
    uint8_t *cr = fb.c[y / 2];
    for (int x = x0; x < x1; x++) {
      const float u = (float)(x - w / 2) / (2 * rx) + 0.5f;
      Ycc c = BLACK;
      if (v < .18f) c = WHITE;
      else if (v < .30f) c = BLACK;           // title
      else if (v < .55f) {                    // 75 % colour bars
        const int o = order[u < 0 ? 0 : u >= 1 ? 5 : (int)(u * 6)];
        c = rgb(o >> 2 & 1 ? .75f : 0, o >> 1 & 1 ? .75f : 0, o & 1 ? .75f : 0);
      } else if (v < .70f) c.y = (uint8_t)((int)(u * 6) * 51 > 255 ? 255 : (int)(u * 6) * 51);
      else if (v < .84f) {                    // vertical lines, 1..4 pixels wide
        const int n = 1 + (int)(u * 4);
        c.y = (x / (n > 4 ? 1 : 5 - n)) & 1 ? 255 : 0;
      } else c = rgb(.75f, 0, 0);
      fb.y[y][x] = c.y;
      cr[x / 4 * 2] = c.cb;
      cr[x / 4 * 2 + 1] = c.cr;
    }
  }
  char s[24];
  const int sx = w > 320 ? 2 : w < 280 ? 1 : 2;
  snprintf(s, sizeof s, "%s", cvbsStd().name);
  char *sp = strrchr(s, ' ');                 // "PAL B/G/I 625/50" -> "PAL B/G/I"
  if (sp) *sp = 0;
  text(w / 2, h / 2 - ry + 2 * ry * .30f - 19, sx, 2, s, 255);
  text(w / 2, h / 2 - ry + 2 * ry * .87f, sx, 2, sp ? sp + 1 : "", 255);
}

// --- animation: a bar sweeping sideways and a bouncing box
int motionT = -1;
int tri(int t, int range) { t %= 2 * range; return t < range ? t : 2 * range - t; }
void motionDraw(int t, bool on) {
  const int w = fb.w, h = fb.h, bx = (t * 4) % w & ~3;
  rect(bx, 0, bx + 8, h, on ? WHITE : Ycc{64, 128, 128});
  const int x = tri(t * 2, w - 40) & ~3, y = tri(t, h - 40) & ~1;
  rect(x, y, x + 40, y + 40, on ? rgb(1, .8f, 0) : Ycc{64, 128, 128});
}

struct Entry { const char *id; void (*draw)(); };
void solid(float r, float g, float b) { span(0, 0, fb.w, rgb(r, g, b)); rows(0, 1, 0); }

const Entry kDraw[] = {
    {"bars", [] { barLine(0, 1, .75f); rows(0, 1, 0); }},
    {"bars100", [] { barLine(0, 1, 1); rows(0, 1, 0); }},
    {"smpte", smpte},
    {"barsred", [] { barLine(0, 1, .75f); span(1, 0, fb.w, rgb(.75f, 0, 0)); rows(0, .5f, 0); rows(.5f, 1, 1); }},
    {"card", [] { card(); cvbsShowFrame(); }},
    {"ramp", [] { span(0, 0, fb.w, BLACK); for (int x = 0; x < fb.w; x++) patY(0)[x] = x * 255 / (fb.w - 1); rows(0, 1, 0); }},
    {"steps", [] { for (int i = 0; i < 11; i++) span(0, i * fb.w / 11, (i + 1) * fb.w / 11, {u8(25.5f * i), 128, 128}); rows(0, 1, 0); }},
    {"grid", grid},
    {"checker", checker},
    {"multiburst", multiburst},
    {"sweep", sweep},
    {"pulsebar", pulseBar},
    {"window", [] { span(0, 0, fb.w, BLACK); span(1, 0, fb.w, BLACK); span(1, fb.w / 4, fb.w * 3 / 4, WHITE); rows(0, 1, 0); rows(.25f, .75f, 1); }},
    {"interlace", [] { span(0, 0, fb.w, BLACK); span(1, 0, fb.w, WHITE); for (int r = 0; r < 2 * fb.h; r++) cvbsMapRow(r, r & 1); }},
    {"motion", [] { rect(0, 0, fb.w, fb.h, {64, 128, 128}); cvbsShowFrame(); motionT = 0; motionDraw(0, true); }},
    {"white", [] { solid(1, 1, 1); }},
    {"gray", [] { solid(.5f, .5f, .5f); }},
    {"black", [] { solid(0, 0, 0); }},
    {"red", [] { solid(.75f, 0, 0); }},
    {"green", [] { solid(0, .75f, 0); }},
    {"blue", [] { solid(0, 0, .75f); }},
};

}  // namespace

const PatternInfo kPatterns[] = {
    {"bars", "Color bars 75%"}, {"bars100", "Color bars 100%"}, {"smpte", "SMPTE bars"},
    {"barsred", "Bars over red"}, {"card", "Test card"}, {"ramp", "Gray ramp"},
    {"steps", "Gray steps"}, {"grid", "Grid (geometry)"}, {"checker", "Checkerboard"},
    {"multiburst", "Multiburst"}, {"sweep", "Frequency sweep"}, {"pulsebar", "2T pulse and bar"},
    {"window", "White window"}, {"interlace", "Interlace flicker"}, {"motion", "Motion"},
    {"white", "White"}, {"gray", "Gray"}, {"black", "Black"},
    {"red", "Red"}, {"green", "Green"}, {"blue", "Blue"}};
const int kPatternCount = sizeof kPatterns / sizeof *kPatterns;

bool patternShow(const char *id) {
  for (const Entry &e : kDraw)
    if (!strcmp(e.id, id)) {
      motionT = -1;
      e.draw();
      return true;
    }
  char *end;
  const unsigned long v = strtoul(id, &end, 16);
  if (strlen(id) != 6 || *end) return false;
  motionT = -1;
  solid((v >> 16 & 255) / 255.f, (v >> 8 & 255) / 255.f, (v & 255) / 255.f);
  return true;
}

void patternClear() {
  motionT = -1;
  rect(0, 0, fb.w, fb.h, BLACK);
  cvbsShowFrame();
}

bool patternTick() {
  if (motionT < 0) return false;
  motionDraw(motionT, false);
  motionT = (motionT + 1) % 100000;
  motionDraw(motionT, true);
  return true;
}
