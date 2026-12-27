// Runs the firmware's signal core on the PC and writes the DAC codes (8 bit,
// one byte per sample, in transmission order) to a file.
//   render <std> <pattern | file.jpg> <frames> <out.u8> [i|p] [gain] [bw]
//   render fuzz <file.jpg> <rounds>      damaged JPEGs must not crash the decoder
// With FB_DUMP=<file> in the environment the framebuffer is written there too.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <chrono>
#include <vector>

#include "../esp32/src/cvbs_core.h"
#include "../esp32/src/jpeg.h"
#include "../esp32/src/patterns.h"

static size_t load(const char *name, std::vector<uint32_t> &d) {
  FILE *f = fopen(name, "rb");
  if (!f) return perror(name), exit(1), 0;
  d.resize(1 << 18);
  const size_t len = fread(d.data(), 1, d.size() * 4, f);
  fclose(f);
  d.resize((len + 3) / 4);
  return len;
}

static int fuzz(const char *name, int rounds) {
  std::vector<uint32_t> good;
  const size_t len = load(name, good);
  int ok = 0;
  srand(1);
  for (int i = 0; i < rounds; i++) {
    std::vector<uint32_t> d = good;
    uint8_t *b = (uint8_t *)d.data();
    const size_t area = i & 1 ? 700 : len;     // every other round: headers only
    for (int k = rand() % 8; k >= 0; k--) b[rand() % (area < len ? area : len)] = rand();
    const size_t n = rand() % 4 ? len : rand() % len;
    d.resize((n + 3) / 4);
    ok += jpegDecode(d.data(), n) == nullptr;
  }
  printf("%d of %d damaged files still decoded\n", ok, rounds);
  return 0;
}

int main(int argc, char **argv) {
  if (argc == 4 && !strcmp(argv[1], "fuzz")) {
    cvbsAllocFrame();
    cvbsConfigure(CvbsConfig());
    return fuzz(argv[2], atoi(argv[3]));
  }
  if (argc < 5) return fprintf(stderr, "usage: render std pattern|jpg frames out [i|p] [gain] [bw]\n"), 2;
  CvbsConfig cfg;
  int s = 0;
  while (s < STD_COUNT && strcmp(kStd[s].id, argv[1])) s++;
  if (s == STD_COUNT) return fprintf(stderr, "unknown standard\n"), 2;
  cfg.std = (VideoStd)s;
  cfg.interlaced = !(argc > 5 && argv[5][0] == 'p');
  if (argc > 6) cfg.gain = atof(argv[6]);
  cfg.color = argc <= 7;
  cvbsAllocFrame();
  cvbsConfigure(cfg);

  const size_t n = strlen(argv[2]);
  if (n > 4 && !strcmp(argv[2] + n - 4, ".jpg")) {
    std::vector<uint32_t> d;
    const size_t len = load(argv[2], d);
    patternClear();
    auto t0 = std::chrono::steady_clock::now();
    const char *err = jpegDecode(d.data(), len);
    if (err) return fprintf(stderr, "jpeg: %s\n", err), 1;
    fprintf(stderr, "jpeg ok, %.2f ms\n",
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
  } else if (!patternShow(argv[2])) {
    return fprintf(stderr, "unknown pattern\n"), 2;
  }

  if (const char *name = getenv("FB_DUMP")) {
    FILE *f = fopen(name, "wb");
    for (int y = 0; y < fb.h; y++) fwrite(fb.y[y], 1, fb.w, f);
    for (int y = 0; y < fb.h / 2; y++) fwrite(fb.c[y], 1, fb.w / 2, f);
    fclose(f);
  }
  FILE *f = fopen(argv[4], "wb");
  if (!f) return perror(argv[4]), 1;
  static uint16_t buf[CVBS_MAX_SAMPLES + 2];
  const int perFrame = cfg.interlaced ? kStd[s].lines : kStd[s].lines == 625 ? 312 : 262;
  for (int l = 0; l < perFrame * atoi(argv[3]); l++) {
    buf[CVBS_MAX_SAMPLES] = 0xBEEF;
    const int len = cvbsRenderLine(buf);
    if (len != cvbsLineLength(l) || len & 1 || buf[CVBS_MAX_SAMPLES] != 0xBEEF)
      return fprintf(stderr, "bad line length %d at %d\n", len, l), 1;
    uint8_t out[CVBS_MAX_SAMPLES];
    for (int i = 0; i < len; i++) out[i] = buf[i ^ 1] >> 8;
    fwrite(out, 1, len, f);
  }
  fclose(f);
}
