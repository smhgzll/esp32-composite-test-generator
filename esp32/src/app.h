// Application logic shared by all transports: packet parser and commands.
//
// Host -> device, on USB serial and on the WebSocket alike, is a byte stream of
//   * text commands, one per line ("std secam\n", "pattern bars\n", "info\n")
//   * binary packets:  C5 5B  type  seq  len(u32 LE)  sum  payload  crc32(LE)
//     sum = XOR of the 8 bytes before it, XOR 0xA5; crc32 (zlib) of the payload
//     type 1 = JPEG frame, type 2 = text command
// Device -> host: one JSON object per line. Every JPEG packet is answered with
// {"ack":seq} once it is on screen, or {"nak":seq,"err":"..."}. The host keeps
// at most two frames in flight, which paces it to whatever the link can do.
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "cvbs_core.h"

typedef void (*ReplyFn)(void *ctx, const char *line);

struct FrameSlot {
  uint32_t *data;                         // may be IRAM: 32-bit access only
  size_t len;
  uint8_t seq;
  ReplyFn reply;
  void *ctx;
};

// --- provided by the platform (main.cpp / sim/device.cpp)
FrameSlot *platGetSlot();                 // may wait a little; nullptr if none
void platSubmit(FrameSlot *slot);         // hand a complete JPEG to the decoder
void platReleaseSlot(FrameSlot *slot);
size_t platSlotSize();
void platLock();                          // guards framebuffer and settings
bool platTryLock();
void platUnlock();
void platRestartVideo(const CvbsConfig &cfg);
void platSleepMs(int ms);
uint32_t platMs();
bool platCommand(const char *cmd, const char *arg, char *out, size_t n);
void platInfo(char *out, size_t n);       // extra JSON members, leading comma

// --- implemented in app.cpp
class PacketParser {
 public:
  PacketParser(ReplyFn reply, void *ctx) : reply_(reply), ctx_(ctx) {}
  void feed(const uint8_t *data, size_t n, uint32_t nowMs);
  void reset();
  bool gotPacket = false;                 // set whenever something valid arrives

 private:
  void header();
  void finish();
  void command();
  enum { IDLE, HEADER, PAYLOAD, CRC } state_ = IDLE;
  ReplyFn reply_;
  void *ctx_;
  uint8_t hdr_[9], crc_[4], type_ = 0, seq_ = 0;
  char text_[200];
  size_t have_ = 0, need_ = 0, textLen_ = 0;
  uint32_t sum_ = 0;
  FrameSlot *slot_ = nullptr;
  uint32_t last_ = 0;
};

void appCommand(const char *line, char *out, size_t n);   // out: one JSON line
void appDecode(FrameSlot *slot);          // decode, answer, release
void appSetMode(const char *pattern);     // at boot
void appNextPattern(int step);
void appNextStd();
void appTick();                           // once per field: animation
const char *appMode();                    // pattern id, or "stream"
extern uint32_t appDecodeMs;              // last JPEG, without waiting for the beam
uint32_t crc32(uint32_t crc, const uint8_t *p, size_t n);   // start with 0
void slotWrite(FrameSlot *s, size_t at, const uint8_t *p, size_t n);   // in order
