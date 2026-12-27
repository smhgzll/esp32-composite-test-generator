// Virtual ESP32: the firmware's protocol, commands, JPEG decoder and renderer on
// a pseudo terminal. Prints the terminal's name; after every change it writes
// four frames of composite signal to <out>.u8 (and the standard to <out>.std).
//   device <out>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include <string>

#include "../esp32/src/app.h"
#include "../esp32/src/patterns.h"

static FrameSlot slots[2];
static uint32_t mem[2][5120];
static bool used[2];
static int tty;
static std::string out;

static void writeSignal() {
  static uint16_t buf[CVBS_MAX_SAMPLES];
  const std::string tmp = out + ".tmp";
  FILE *f = fopen(tmp.c_str(), "wb");
  if (!f) return perror(out.c_str());
  const int n = cvbsStd().lines * 4;
  for (int i = 0; i < n; i++) {
    const int len = cvbsRenderLine(buf);
    uint8_t o[CVBS_MAX_SAMPLES];
    for (int k = 0; k < len; k++) o[k] = buf[k ^ 1] >> 8;
    fwrite(o, 1, len, f);
  }
  fclose(f);
  f = fopen((out + ".std").c_str(), "w");
  fprintf(f, "%s\n", cvbsStd().id);
  fclose(f);
  rename(tmp.c_str(), (out + ".u8").c_str());
}
FrameSlot *platGetSlot() {
  for (int i = 0; i < 2; i++)
    if (!used[i]) {
      used[i] = true;
      slots[i].data = mem[i];
      return &slots[i];
    }
  return nullptr;
}
void platReleaseSlot(FrameSlot *s) { used[s - slots] = false; }
void platSubmit(FrameSlot *s) {
  appDecode(s);
  static time_t last;                    // a stream: once a second is enough
  if (time(nullptr) != last) writeSignal();
  last = time(nullptr);
}
size_t platSlotSize() { return sizeof mem[0]; }
void platLock() {}
bool platTryLock() { return true; }
void platUnlock() {}
void platRestartVideo(const CvbsConfig &c) { cvbsConfigure(c); }
void platSleepMs(int) {}
uint32_t platMs() {
  timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
bool platCommand(const char *, const char *, char *, size_t) { return false; }
void platInfo(char *o, size_t n) { snprintf(o, n, ",\"sim\":true"); }

static void reply(void *, const char *line) {
  const std::string s = std::string(line) + "\n";
  if (write(tty, s.data(), s.size()) < 0) perror("write");
}

int main(int argc, char **argv) {
  if (argc < 2) return 2;
  out = argv[1];
  tty = posix_openpt(O_RDWR | O_NOCTTY);
  grantpt(tty);
  unlockpt(tty);
  const int slave = open(ptsname(tty), O_RDWR | O_NOCTTY);   // keeps it alive
  termios t;
  tcgetattr(slave, &t);
  cfmakeraw(&t);
  tcsetattr(slave, TCSANOW, &t);
  printf("%s\n", ptsname(tty));
  fflush(stdout);
  cvbsAllocFrame();
  cvbsConfigure(CvbsConfig());
  appSetMode("card");
  writeSignal();
  PacketParser parser(reply, nullptr);
  uint8_t buf[4096];
  std::string before;
  for (;;) {
    const ssize_t n = read(tty, buf, sizeof buf);
    if (n <= 0) break;
    parser.feed(buf, n, platMs());
    const std::string now = std::string(cvbsStd().id) + appMode() + (cvbsConfig().interlaced ? "i" : "p") +
                            (cvbsConfig().color ? "c" : "b") + std::to_string(cvbsConfig().gain);
    if (now != before) writeSignal();
    before = now;
  }
}
