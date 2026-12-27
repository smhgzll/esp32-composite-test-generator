// ESP32 composite video test generator: PAL / SECAM / NTSC on GPIO25.
//
// Core 1: video interrupt (one line at a time), serial port, button, animation.
// Core 0: WiFi, web server, JPEG decoding.
#include <Arduino.h>
#include <Preferences.h>
#include <soc/soc_memory_layout.h>

#include "app.h"
#include "cvbs_core.h"
#ifndef CVBS_NO_WIFI
#include "net.h"
#endif
#include "video_hw.h"

static const int BUTTON = 0;                    // BOOT button on dev boards
static const uint32_t BAUD = 921600;

static SemaphoreHandle_t lock;
static QueueHandle_t freeQ, workQ;
static FrameSlot slots[2];
static size_t slotSize;
static uint32_t baud = BAUD, baudTrial, rebootAt;

// ----------------------------------------------------------- platform hooks
FrameSlot *platGetSlot() {
  FrameSlot *s = nullptr;
  xQueueReceive(freeQ, &s, pdMS_TO_TICKS(300));
  return s;
}
void platSubmit(FrameSlot *s) { xQueueSend(workQ, &s, portMAX_DELAY); }
void platReleaseSlot(FrameSlot *s) { xQueueSend(freeQ, &s, portMAX_DELAY); }
size_t platSlotSize() { return slotSize; }
void platLock() { xSemaphoreTakeRecursive(lock, portMAX_DELAY); }
bool platTryLock() { return xSemaphoreTakeRecursive(lock, 0); }
void platUnlock() { xSemaphoreGiveRecursive(lock); }
void platSleepMs(int ms) { vTaskDelay(pdMS_TO_TICKS(ms)); }
uint32_t platMs() { return millis(); }
void platRestartVideo(const CvbsConfig &cfg) { videoRestart(cfg); }

void platInfo(char *out, size_t n) {
  int k = snprintf(out, n, ",\"load\":%d,\"late\":%u,\"decode_ms\":%u,\"heap\":%u,\"minheap\":%u,\"block\":%u,\"baud\":%u",
                   videoLoadPercent(), videoLateLines(), appDecodeMs, heap_caps_get_free_size(MALLOC_CAP_8BIT),
                   heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT), heap_caps_get_largest_free_block(MALLOC_CAP_8BIT), baud);
#ifndef CVBS_NO_WIFI
  netInfo(out + k, n - k);
#else
  (void)k;
#endif
}

static void saveSettings() {
  const CvbsConfig &c = cvbsConfig();
  Preferences p;
  p.begin("cvbs", false);
  p.putString("std", cvbsStd().id);
  p.putString("mode", strcmp(appMode(), "stream") ? appMode() : "card");
  p.putBool("inter", c.interlaced);
  p.putBool("color", c.color);
  p.putFloat("gain", c.gain);
  p.end();
}

static CvbsConfig loadSettings(String &mode) {
  CvbsConfig c;
  Preferences p;
  p.begin("cvbs", true);
  const String std = p.getString("std", "pal");
  mode = p.getString("mode", "card");
  c.interlaced = p.getBool("inter", true);
  c.color = p.getBool("color", true);
  c.gain = p.getFloat("gain", 1.0f);
  p.end();
  for (int i = 0; i < STD_COUNT; i++)
    if (std == kStd[i].id) c.std = (VideoStd)i;
  return c;
}

#ifndef CVBS_NO_WIFI
// Next word, or "quoted text", from a command line.
static String nextWord(const char *&s) {
  while (*s == ' ') s++;
  const char end = *s == '"' ? *s++ : ' ';
  String w;
  while (*s && *s != end) w += *s++;
  if (*s) s++;
  return w;
}
#endif

// Times the renderer over one frame, with the output stopped.
static void bench(char *out, size_t n) {
  uint16_t *line = (uint16_t *)malloc(CVBS_MAX_SAMPLES * 2);
  if (!line) return;
  videoStop();
  uint32_t total = 0, worst = 0;
  for (int i = 0; i < 625; i++) {
    const uint32_t t = ESP.getCycleCount();
    cvbsRenderLine(line);
    const uint32_t d = ESP.getCycleCount() - t;
    total += d;
    if (d > worst) worst = d;
  }
  const uint32_t budget = cvbsStd().spl / cvbsStd().fs * getCpuFrequencyMhz() * 1e6;
  free(line);
  videoRestart(cvbsConfig());
  appSetMode(appMode());
  snprintf(out, n, "{\"type\":\"bench\",\"std\":\"%s\",\"avg\":%u,\"max\":%u,\"budget\":%u}", cvbsStd().id,
           total / 625, worst, budget);
}

bool platCommand(const char *cmd, const char *arg, char *out, size_t n) {
  *out = 0;
  if (!strcmp(cmd, "save")) {
    saveSettings();
  } else if (!strcmp(cmd, "bench")) {
    bench(out, n);
  } else if (!strcmp(cmd, "reboot")) {
    rebootAt = millis() + 500;
  } else if (!strcmp(cmd, "baud")) {
    const uint32_t b = atoi(arg);
    if (b < 115200 || b > 3000000) return false;
    baud = b;                                   // applied by loop() after the reply
#ifndef CVBS_NO_WIFI
  } else if (!strcmp(cmd, "wifi")) {            // wifi "ssid" "password" | wifi off
    const String ssid = nextWord(arg), pass = nextWord(arg);
    if (!ssid.length()) return false;
    const bool off = ssid == "off" && !pass.length();
    netSetWifi(off ? "" : ssid.c_str(), pass.c_str());
    rebootAt = millis() + 1000;
    snprintf(out, n, "{\"type\":\"wifi\",\"saved\":true,\"rebooting\":true}");
#endif
  } else {
    return false;
  }
  return true;
}

// ------------------------------------------------------------------- tasks
static void decodeTask(void *) {
  FrameSlot *s;
  for (;;)
    if (xQueueReceive(workQ, &s, portMAX_DELAY)) appDecode(s);
}

static void serialReply(void *, const char *line) { Serial.println(line); }
static PacketParser serialParser(serialReply, nullptr);

static void die(const char *why) {
  for (;;) {
    Serial.println(why);
    delay(2000);
  }
}

// The default is 8 KB, of which at most 2 KB were ever in use; WiFi needs the rest.
SET_LOOP_TASK_STACK_SIZE(4096);

void setup() {
  Serial.setRxBufferSize(4096);
  Serial.begin(BAUD);
  pinMode(BUTTON, INPUT_PULLUP);
  lock = xSemaphoreCreateRecursiveMutex();
  freeQ = xQueueCreate(2, sizeof(FrameSlot *));
  workQ = xQueueCreate(2, sizeof(FrameSlot *));

  // The JPEG buffers go into unused instruction RAM, which is only good for
  // 32-bit accesses, and leave the ordinary heap to the network stack. The
  // allocator would also hand out executable aliases of that ordinary heap
  // (D/IRAM): those are refused, or the buffers would starve WiFi. Done first,
  // while there is room to try sizes.
  for (slotSize = 32768; slotSize >= 8192; slotSize -= 1024) {
    bool ok = true;
    for (FrameSlot &s : slots) {
      s.data = (uint32_t *)heap_caps_malloc(slotSize, MALLOC_CAP_EXEC | MALLOC_CAP_32BIT);
      ok &= s.data && !esp_ptr_in_diram_iram(s.data);
    }
    if (ok) break;
    for (FrameSlot &s : slots) heap_caps_free(s.data);
  }
  if (slotSize < 8192) die("out of memory: JPEG buffers");
  if (!cvbsAllocFrame()) die("out of memory: framebuffer");
  String mode;
  const CvbsConfig cfg = loadSettings(mode);
  if (!videoBegin(cfg)) die("video init failed");
  appSetMode(mode.c_str());

#ifndef CVBS_NO_WIFI
  netBegin();
#endif
  for (FrameSlot &s : slots) platReleaseSlot(&s);
  xTaskCreatePinnedToCore(decodeTask, "decode", 4096, nullptr, 4, nullptr, 0);

  serialParser.feed((const uint8_t *)"info\n", 5, millis());
}

void loop() {
  static uint8_t buf[512];
  int n = Serial.available();
  if (n > 0) {
    n = Serial.read(buf, n < (int)sizeof buf ? n : sizeof buf);
    serialParser.feed(buf, n, millis());
  }
  if (Serial.baudRate() == 0 || baud != baudTrial) {
    static bool first = true;
    if (!first) {
      Serial.flush();
      Serial.updateBaudRate(baud);
    }
    first = false;
    baudTrial = baud;
    serialParser.gotPacket = false;
  }
  // A new baud rate must prove itself, otherwise return to the default.
  static uint32_t trialStart;
  if (baud == BAUD || serialParser.gotPacket) trialStart = millis();
  else if (millis() - trialStart > 5000) baud = BAUD;

  static uint32_t field, pressed;
  if (field != cvbsField) {                     // once per field
    field = cvbsField;
    appTick();
    videoLoadPercent();
  }

  // BOOT button: short press = next pattern, long press = next standard
  const bool down = digitalRead(BUTTON) == LOW;
  if (down && !pressed) pressed = millis() | 1;
  if (!down && pressed) {
    const uint32_t t = millis() - pressed;
    pressed = 0;
    if (t > 30) {
      platLock();
      if (t < 700) appNextPattern(1);
      else appNextStd();
      platUnlock();
    }
  }
#ifndef CVBS_NO_WIFI
  netTick();
#endif
  if (rebootAt && (int32_t)(millis() - rebootAt) > 0) ESP.restart();
  if (n <= 0) delay(1);
}
