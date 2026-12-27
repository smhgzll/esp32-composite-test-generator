#include "app.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cvbs_core.h"
#include "jpeg.h"
#include "patterns.h"

static char mode[16] = "bars";
static uint32_t framesShown;

const char *appMode() { return mode; }

#ifdef ESP_PLATFORM
#include <esp_rom_crc.h>
uint32_t crc32(uint32_t crc, const uint8_t *p, size_t n) { return esp_rom_crc32_le(crc, p, n); }
#else
uint32_t crc32(uint32_t crc, const uint8_t *p, size_t n) {
  for (crc = ~crc; n--;) {
    crc ^= *p++;
    for (int k = 0; k < 8; k++) crc = crc & 1 ? 0xEDB88320u ^ crc >> 1 : crc >> 1;
  }
  return ~crc;
}
#endif

void slotWrite(FrameSlot *s, size_t at, const uint8_t *p, size_t n) {
  volatile uint32_t *w = s->data + at / 4;
  while (n) {
    if (at % 4 == 0 && n >= 4) {
      *w++ = p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
      at += 4, p += 4, n -= 4;
    } else {
      const int sh = at % 4 * 8;
      const uint32_t v = *w;
      *w = (v & ~(255u << sh)) | (uint32_t)*p++ << sh;
      n--;
      if (++at % 4 == 0) w++;
    }
  }
}

// ------------------------------------------------------------------- packets
void PacketParser::reset() {
  if (slot_) platReleaseSlot(slot_);
  slot_ = nullptr;
  state_ = IDLE;
  have_ = textLen_ = 0;
}

void PacketParser::header() {
  uint8_t sum = 0xA5;
  for (int i = 0; i < 8; i++) sum ^= hdr_[i];
  state_ = IDLE;
  have_ = 0;
  if (hdr_[1] != 0x5B || sum != hdr_[8]) return;   // noise: look for the next one
  type_ = hdr_[2];
  seq_ = hdr_[3];
  need_ = hdr_[4] | hdr_[5] << 8 | hdr_[6] << 16 | (size_t)hdr_[7] << 24;
  if (need_ > 1u << 20) return;
  if (type_ == 1 && need_ <= platSlotSize()) slot_ = platGetSlot();
  sum_ = 0;
  state_ = need_ ? PAYLOAD : CRC;
}

void PacketParser::command() {
  static const size_t N = 1600;
  gotPacket = true;
  text_[textLen_] = 0;
  textLen_ = 0;
  char *out = (char *)malloc(N);
  if (!out) return;
  // "info" only reads, and pages ask for it all the time. Waiting for the frame
  // being decoded would let the serial receive buffer overflow meanwhile.
  const bool wait = strcmp(text_, "info");
  if (wait) platLock();
  appCommand(text_, out, N);
  if (wait) platUnlock();
  reply_(ctx_, out);
  free(out);
}

void PacketParser::finish() {
  const uint32_t want = crc_[0] | crc_[1] << 8 | crc_[2] << 16 | (uint32_t)crc_[3] << 24;
  char out[96];
  state_ = IDLE;
  have_ = 0;
  if (type_ == 1) {
    const char *err = nullptr;
    if (!slot_) err = need_ > platSlotSize() ? "too big" : "busy";
    else if (sum_ != want) err = "crc";
    if (err) {
      if (slot_) platReleaseSlot(slot_);
      slot_ = nullptr;
      snprintf(out, sizeof out, "{\"nak\":%u,\"err\":\"%s\"}", seq_, err);
      reply_(ctx_, out);
      return;
    }
    gotPacket = true;
    slot_->len = need_;
    slot_->seq = seq_;
    slot_->reply = reply_;
    slot_->ctx = ctx_;
    FrameSlot *s = slot_;
    slot_ = nullptr;
    platSubmit(s);
  } else if (type_ == 2 && need_ < sizeof text_ && sum_ == want) {
    textLen_ = need_;
    command();
  }
  textLen_ = 0;
}

void PacketParser::feed(const uint8_t *p, size_t n, uint32_t now) {
  if (state_ != IDLE && now - last_ > 500) reset();   // link hiccup mid-packet
  last_ = now;
  while (n) {
    if (state_ == IDLE) {
      const uint8_t c = *p++;
      n--;
      if (c == 0xC5) {
        hdr_[0] = c;
        have_ = 1;
        state_ = HEADER;
      } else if (c == '\n' || c == '\r') {
        if (textLen_) command();
      } else if (c >= 32 && textLen_ < sizeof text_ - 1) {
        text_[textLen_++] = c;
      }
    } else if (state_ == HEADER) {
      hdr_[have_++] = *p++;
      n--;
      if (have_ == 2 && hdr_[1] != 0x5B) {
        // Not a packet but the start of a UTF-8 character in a text command.
        state_ = IDLE;
        have_ = 0;
        if (textLen_ < sizeof text_ - 2) {
          text_[textLen_++] = hdr_[0];
          if (hdr_[1] >= 32) text_[textLen_++] = hdr_[1];
        }
      } else if (have_ == 9) {
        header();
      }
    } else if (state_ == PAYLOAD) {
      size_t k = need_ - have_;
      if (k > n) k = n;
      sum_ = crc32(have_ ? sum_ : 0, p, k);
      if (slot_) slotWrite(slot_, have_, p, k);
      else if (type_ == 2 && need_ < sizeof text_) memcpy(text_ + have_, p, k);
      have_ += k;
      p += k;
      n -= k;
      if (have_ == need_) have_ = 0, state_ = CRC;
    } else {
      crc_[have_++] = *p++;
      n--;
      if (have_ == 4) finish();
    }
  }
}

// -------------------------------------------------------------------- frames
static uint32_t startField;
static bool beamDead;                       // output stopped: do not wait for it
static uint32_t waited;
uint32_t appDecodeMs;

// Stay behind the beam: rows are only overwritten after they have been sent in
// the current field. Decoding takes less than two fields, so the next field
// never overtakes us and there is no tearing with a single framebuffer.
static void rowWait(int, int y1) {
  for (int i = 0; i < 45 && !beamDead; i++, waited++) {
    const int beam = cvbsBeamRow;
    if (cvbsField != startField || beam >= y1 || beam >= fb.h - 1) return;
    platSleepMs(1);
  }
  beamDead = true;
}

void appDecode(FrameSlot *s) {
  platLock();
  if (strcmp(mode, "stream")) {
    patternClear();
    strcpy(mode, "stream");
  }
  startField = cvbsField;
  if (cvbsBeamRow > fb.h * 6 / 10)          // too late in this field
    for (int i = 0; i < 12 && cvbsField == startField; i++) platSleepMs(1);
  startField = cvbsField;
  beamDead = false;
  waited = 0;
  const uint32_t t0 = platMs();
  const char *err = jpegDecode(s->data, s->len, rowWait);
  appDecodeMs = platMs() - t0 - waited;
  platUnlock();
  if (!err) framesShown++;
  char out[80];
  if (err) snprintf(out, sizeof out, "{\"nak\":%u,\"err\":\"%s\"}", s->seq, err);
  else snprintf(out, sizeof out, "{\"ack\":%u}", s->seq);
  const ReplyFn reply = s->reply;
  void *ctx = s->ctx;
  platReleaseSlot(s);
  if (reply) reply(ctx, out);
}

// ------------------------------------------------------------------ commands
static bool show(const char *id) {
  if (!patternShow(id)) return false;
  if (id != mode) snprintf(mode, sizeof mode, "%s", id);
  return true;
}

void appSetMode(const char *id) {
  if (!show(id)) show("bars");
}

static void apply(const CvbsConfig &c) {
  platRestartVideo(c);
  // The framebuffer layout changed, so redraw (a stream repaints itself).
  if (!strcmp(mode, "stream")) patternClear();
  else show(mode);
}

void appNextPattern(int step) {
  int i = 0;
  while (i < kPatternCount && strcmp(kPatterns[i].id, mode)) i++;
  show(kPatterns[(i + step + kPatternCount) % kPatternCount].id);
}

void appNextStd() {
  CvbsConfig c = cvbsConfig();
  c.std = (VideoStd)((c.std + 1) % STD_COUNT);
  apply(c);
}

void appTick() {
  // Never block here: the caller also has to keep the serial port drained.
  if (strcmp(mode, "motion") || !platTryLock()) return;
  patternTick();
  platUnlock();
}

static void infoJson(char *out, size_t n) {
  const CvbsConfig &c = cvbsConfig();
  const StdInfo &s = cvbsStd();
  int k = snprintf(out, n,
                   "{\"type\":\"info\",\"std\":\"%s\",\"name\":\"%s\",\"w\":%d,\"h\":%d,\"lines\":%d,"
                   "\"mode\":\"%s\",\"scan\":\"%s\",\"color\":%s,\"gain\":%d,\"maxjpeg\":%u,\"frames\":%u",
                   s.id, s.name, s.w, s.h, s.lines, mode, c.interlaced ? "i" : "p", c.color ? "true" : "false",
                   (int)(c.gain * 100 + 0.5f), (unsigned)platSlotSize(), (unsigned)framesShown);
  platInfo(out + k, n - k - 1);
  strcat(out, "}");
}

static void listJson(char *out, size_t n) {
  size_t k = snprintf(out, n, "{\"type\":\"list\",\"stds\":[");
  for (int i = 0; i < STD_COUNT; i++)
    k += snprintf(out + k, n - k, "%s[\"%s\",\"%s\"]", i ? "," : "", kStd[i].id, kStd[i].name);
  k += snprintf(out + k, n - k, "],\"patterns\":[");
  for (int i = 0; i < kPatternCount; i++)
    k += snprintf(out + k, n - k, "%s[\"%s\",\"%s\"]", i ? "," : "", kPatterns[i].id, kPatterns[i].name);
  snprintf(out + k, n - k, "]}");
}

void appCommand(const char *line, char *out, size_t n) {
  char cmd[12] = "";
  size_t i = 0;
  while (*line == ' ') line++;
  while (*line && *line != ' ') {
    if (i < sizeof cmd - 1) cmd[i++] = *line;
    line++;
  }
  cmd[i] = 0;
  while (*line == ' ') line++;
  const char *arg = line, *err = nullptr;
  CvbsConfig c = cvbsConfig();

  if (!strcmp(cmd, "info")) {
  } else if (!strcmp(cmd, "list")) {
    return listJson(out, n);
  } else if (!strcmp(cmd, "std")) {
    int s = 0;
    while (s < STD_COUNT && strcmp(kStd[s].id, arg)) s++;
    if (s == STD_COUNT) err = "std: pal secam ntsc ntscj palm paln pal60";
    else if (s != c.std) c.std = (VideoStd)s, apply(c);
  } else if (!strcmp(cmd, "pattern")) {
    if (!show(arg)) err = "unknown pattern, see: list";
  } else if (!strcmp(cmd, "scan")) {
    if (*arg != 'i' && *arg != 'p') err = "scan i|p";
    else if (c.interlaced != (*arg == 'i')) c.interlaced = *arg == 'i', apply(c);
  } else if (!strcmp(cmd, "color")) {
    const bool on = !strcmp(arg, "on");
    if (!on && strcmp(arg, "off")) err = "color on|off";
    else if (c.color != on) c.color = on, apply(c);
  } else if (!strcmp(cmd, "gain")) {
    const int g = atoi(arg);
    if (g < 30 || g > 260) err = "gain 30..260 (percent)";
    else c.gain = g / 100.f, apply(c);
  } else if (!platCommand(cmd, arg, out, n)) {
    err = "commands: info list std pattern scan color gain save wifi baud bench reboot";
  } else if (*out == '{') {
    return;
  }
  if (err) snprintf(out, n, "{\"type\":\"error\",\"err\":\"%s\"}", err);
  else infoJson(out, n);
}
