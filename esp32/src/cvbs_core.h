// Composite video (CVBS) signal core - platform independent.
//
// One call to cvbsRenderLine() produces one scan line of 16-bit DAC samples
// (the ESP32 DAC uses the upper 8 bits). The same code runs on the ESP32 (from
// the I2S interrupt) and on a PC (sim/), where the result is decoded again and
// checked.
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef ESP_PLATFORM
#include "esp_attr.h"
#else
#define IRAM_ATTR
#define DRAM_ATTR
#endif

enum VideoStd : uint8_t {
  STD_PAL, STD_SECAM, STD_NTSC, STD_NTSC_J, STD_PAL_M, STD_PAL_N, STD_PAL60,
  STD_COUNT
};
enum ColorSys : uint8_t { COL_NTSC, COL_PAL, COL_SECAM };

struct StdInfo {
  const char *id;      // command / JSON name
  const char *name;    // human readable
  double fs;           // sample rate, Hz (4 x subcarrier, SECAM: 1136 x fH)
  uint16_t spl;        // samples per line
  uint16_t lines;      // 625 / 525
  ColorSys color;
  uint8_t pxSamples;   // samples per framebuffer pixel
  uint16_t w, h;       // framebuffer size (h = lines of ONE field)
  float syncMv, whiteMv, setupMv, burstMv;   // relative to blanking, burst p-p
  float hsyncUs, eqUs, broadUs, burstUs, burstCycles, actUs, actLenUs;
};
extern const StdInfo kStd[STD_COUNT];

struct CvbsConfig {
  VideoStd std = STD_PAL;
  bool interlaced = true;
  bool color = true;
  float gain = 1.0f;   // 1.0: 1 V p-p straight from the DAC pin into 75 ohm
};

static const int CVBS_MAX_SAMPLES = 1138;   // longest line buffer, in samples
static const int CVBS_MAX_ROWS = 576;       // frame rows (both fields)
static const int CVBS_MAX_RAW = 920;

// Framebuffer: 8-bit full range Y at w x h, CbCr interleaved at w/4 x h/2.
// That is about what composite chroma bandwidth can carry, for only 10 bpp.
struct FrameBuf {
  int w, h;
  uint8_t *y[288];
  uint8_t *c[144];
};
extern FrameBuf fb;

bool cvbsAllocFrame();                       // once, at boot
void cvbsConfigure(const CvbsConfig &cfg);   // output must be stopped
const CvbsConfig &cvbsConfig();
const StdInfo &cvbsStd();

// Row map: which data each of the 2*h frame rows shows.
void cvbsShowFrame();                             // framebuffer, both fields same
void cvbsMapRow(int frameRow, int line);          // pattern line (see below)
void cvbsMapRaw(int frameRow);                    // full-bandwidth luma line
// Pattern lines live inside the framebuffer memory: line i = y[2i] / c[i].
inline uint8_t *patY(int i) { return fb.y[2 * i]; }
inline uint8_t *patC(int i) { return fb.c[i]; }
int cvbsRawSize();                                // samples in the raw line
void cvbsSetRaw(int i, float luma);               // luma 0..1

// Renders the next line, returns its length in samples (always even).
int cvbsRenderLine(uint16_t *buf);
int cvbsLineLength(int bufIndex);                 // same, known in advance

// Beam position, for tear-free framebuffer updates.
extern volatile uint32_t cvbsField;   // increments at every field start
extern volatile int cvbsBeamRow;      // row being rendered, -1 in vertical blank
