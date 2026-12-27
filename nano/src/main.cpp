// Monochrome composite video test generator for Arduino Nano (ATmega328P).
//
//   D10 --[1k]----+
//   D9  --[680]---+---- video (RCA centre)         D2: button to GND, next pattern
//   D8  --[1.2k]--+                                D3: button to GND, 625/525 lines
//   GND --------------- RCA shield
//
// 625/50 suits PAL and SECAM sets alike (without colour they are the same
// signal), 525/60 is NTSC. Fully interlaced, with equalizing pulses.
// Serial, 115200 baud: p = 625/50, n = 525/60, space = next, a..k = pattern.
//
// Sync comes straight from Timer1 (OC1B), so it has no jitter. The interrupt
// only prepares the next period and shifts out the pixels: 256 per line, three
// clock cycles each, two bits (four grey levels).
#include <avr/eeprom.h>
#include <avr/interrupt.h>
#include <avr/io.h>
#include <avr/pgmspace.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;

// ------------------------------------------------------------ field structure
struct Seg {
  u16 count;      // periods; 0 ends the field
  u16 top;        // period length - 1, in CPU cycles
  u16 width;      // sync pulse length - 1
  u16 first;      // first period with picture, counted down like `count`; 0: none
};
#define US(x) ((u16)((x) * 16 + 0.5))
#define BROAD(n, L) {n, L / 2 - 1, L / 2 - US(4.7) - 1, 0}
#define EQ(n, L) {n, L / 2 - 1, US(2.35) - 1, 0}
#define EQ_LONG(L) {1, L - 1, US(2.35) - 1, 0}       // no pulse at mid-line
#define LINES(n, L, blank) {n, L - 1, US(4.7) - 1, (n) - (blank)}
#define HALF(L) {1, L / 2 - 1, US(4.7) - 1, 0}

// 625: 1024 cycles per line (15625 Hz). 525: 1016 (15748 Hz, 0.09 % high, the
// price for an even number of cycles).
static const Seg fields[2][2][7] PROGMEM = {
    {{BROAD(5, 1024), EQ(5, 1024), LINES(305, 1024, 17), EQ(5, 1024), {0, 0, 0, 0}},
     {BROAD(5, 1024), EQ(4, 1024), EQ_LONG(1024), LINES(304, 1024, 17), HALF(1024), EQ(5, 1024), {0, 0, 0, 0}}},
    {{BROAD(6, 1016), EQ(6, 1016), LINES(253, 1016, 13), HALF(1016), EQ(6, 1016), {0, 0, 0, 0}},
     {BROAD(6, 1016), EQ(5, 1016), EQ_LONG(1016), LINES(253, 1016, 12), EQ(6, 1016), {0, 0, 0, 0}}}};

// ----------------------------------------------------------------- picture
static const u8 BUFS = 5;
static u8 line[BUFS][256];
struct Band { u8 buf, rows; };            // `rows` lines of one field show line[buf]
static Band bands[2][28];                 // per field; the last band repeats

static volatile u8 vblank, field;
static u8 std625 = 1;                     // changed only through nextStd
static volatile u8 nextStd = 1;
static u8 pixStart;                       // timer count; pixels follow 32 later
#define PIX_START(is625) ((is625) ? 200 - 32 : 187 - 32)   // centres the picture

// Interrupt state: the timer registers are double buffered, so each interrupt
// supplies the values for the period after the current one.
static const Seg *seg;
static u16 left_, top_, width_, picAt;
static u8 rowsLeft;
static const Band *band;
static const u8 *pix0, *pix1;             // pixels of this period and the next

static inline __attribute__((always_inline)) void loadSeg() {
  left_ = pgm_read_word(&seg->count);
  top_ = pgm_read_word(&seg->top);
  width_ = pgm_read_word(&seg->width);
  picAt = pgm_read_word(&seg->first);
}

// 256 pixels from X. A function of its own because the compiler cannot see the
// size of the unrolled loop and would generate branches that do not reach over it.
extern "C" void __attribute__((naked, used, noinline)) shiftPixels() {
  asm volatile(
      ".rept 256                    \n"
      "   ld __tmp_reg__, X+        \n"
      "   out %[port], __tmp_reg__  \n"
      ".endr                        \n"
      "   nop                       \n"
      "   nop                       \n"
      "   out %[port], __zero_reg__ \n"
      "   ret                       \n"
      :: [port] "I"(_SFR_IO_ADDR(PORTB)));
}

ISR(TIMER1_OVF_vect) {
  OCR1A = top_;
  OCR1B = width_;
  const u8 *p = pix0;
  if (p) {
    u8 t = pixStart, d;
    asm volatile(
        // Wait for the pixel start; the loop leaves 0..4 cycles of uncertainty,
        // which the timer count reveals and the skips below take out again.
        "1: lds %[d], %[tcnt]      \n"
        "   cp %[d], %[t]          \n"
        "   brlo 1b                \n"
        "   lds %[d], %[tcnt]      \n"
        "   sub %[d], %[t]         \n"
        "   subi %[d], 4           \n"   // cycles between the two reads: now 0..4
        "   com %[d]               \n"   // 7 - d in the low bits
        "   sbrc %[d], 0           \n"
        "   rjmp .+0               \n"
        "   sbrc %[d], 1           \n"
        "   rjmp .+0               \n"
        "   sbrc %[d], 1           \n"
        "   rjmp .+0               \n"
        "   sbrc %[d], 2           \n"
        "   rjmp .+0               \n"
        "   sbrc %[d], 2           \n"
        "   rjmp .+0               \n"
        "   sbrc %[d], 2           \n"
        "   rjmp .+0               \n"
        "   sbrc %[d], 2           \n"
        "   rjmp .+0               \n"
        "   call shiftPixels       \n"
        : [d] "=&d"(d), "+x"(p)
        : [t] "r"(t), [tcnt] "n"(_SFR_MEM_ADDR(TCNT1L)));
  }

  // Work out the period after the next one.
  pix0 = pix1;
  pix1 = 0;
  if (--left_ == 0) {
    seg++;
    loadSeg();
    if (!left_) {
      field ^= 1;
      if (!field) std625 = nextStd;       // change standards between frames
      pixStart = PIX_START(std625);
      seg = fields[!std625][field];
      loadSeg();
      band = bands[field];
      rowsLeft = band->rows;
      vblank = 1;
    }
  }
  if (left_ <= picAt) {
    pix1 = line[band->buf];
    if (--rowsLeft == 0) {
      band++;
      rowsLeft = band->rows;
    }
  }
}

// ----------------------------------------------------------------- patterns
static u8 pattern;
static u8 tick;

static void bar(u8 b, u8 from, u16 to, u8 level) {
  for (u16 x = from; x < to; x++) line[b][x] = level;
}
static Band *bandAt[2];
static void beginBands() { bandAt[0] = bands[0]; bandAt[1] = bands[1]; }
static void add(u8 b, u8 rows) {
  for (u8 f = 0; f < 2; f++) *bandAt[f]++ = {b, rows};
}
static void whole(u8 b) { beginBands(); add(b, 255); add(b, 255); }
static u8 height() { return nextStd ? 144 : 120; }   // half the lines of a field

static void draw() {
  u8 h2 = height();
  beginBands();
  switch (pattern) {
    case 0:                                  // grey steps, both directions
      for (u8 i = 0; i < 4; i++) {
        bar(0, i * 64, (i + 1) * 64, i);
        bar(1, i * 64, (i + 1) * 64, 3 - i);
      }
      add(0, h2);
      add(1, h2);
      break;
    case 1:                                  // grid 16 x 12
      bar(0, 0, 256, 0);
      bar(1, 0, 256, 3);
      for (u8 i = 0; i < 16; i++) bar(0, i * 17, i * 17 + 1, 3);
      for (u8 i = 0; i < 12; i++) {
        add(1, 1);
        add(0, h2 / 6 - 1 - (i == 11));
      }
      add(1, 1);
      break;
    case 2:                                  // checkerboard 8 x 6
      for (u8 i = 0; i < 8; i++) {
        bar(0, i * 32, (i + 1) * 32, i & 1 ? 3 : 0);
        bar(1, i * 32, (i + 1) * 32, i & 1 ? 0 : 3);
      }
      for (u8 i = 0; i < 6; i++) add(i & 1, h2 / 3);
      break;
    case 3: {                                // 0.33 0.44 0.67 0.89 1.33 2.67 MHz
      static const u8 half[] = {8, 6, 4, 3, 2, 1};
      bar(0, 0, 256, 0);
      for (u8 i = 0; i < 6; i++)
        for (u8 x = 0; x < 38; x++) line[0][i * 43 + x] = x / half[i] & 1 ? 0 : 3;
      add(0, 255); add(0, 255);
      break;
    }
    case 4:                                  // white window
      bar(0, 0, 256, 0);
      bar(1, 0, 256, 0);
      bar(1, 64, 192, 3);
      add(0, h2 / 2); add(1, h2); add(0, 255);
      break;
    case 5:                                  // interlace: fields differ
      bar(0, 0, 256, 0);
      bar(1, 0, 256, 3);
      whole(0);
      bands[1][0].buf = bands[1][1].buf = 1;
      break;
    case 6: case 7: case 8: case 9:          // white, light, dark, black
      bar(0, 0, 256, 9 - pattern);
      add(0, 255); add(0, 255);
      break;
    default:                                 // moving bar, see animate()
      bar(0, 0, 256, 1);
      add(0, 255); add(0, 255);
  }
}
static const u8 PATTERNS = 11;

static void animate() {                      // called in vertical blanking
  if (pattern != 10) return;
  bar(0, tick, tick + 16 > 256 ? 256 : tick + 16, 1);
  tick += 2;
  bar(0, tick, tick + 16 > 256 ? 256 : tick + 16, 3);
}

// ------------------------------------------------------------------ control
static void print(const char *s) {           // flash string, polled
  for (char c; (c = pgm_read_byte(s)); s++) {
    while (!(UCSR0A & _BV(UDRE0))) {}
    UDR0 = c;
  }
}

static void changed() {
  while (!vblank) {}                         // redraw outside the picture
  draw();
  print(nextStd ? PSTR("625/50 (PAL/SECAM), pattern ") : PSTR("525/60 (NTSC), pattern "));
  while (!(UCSR0A & _BV(UDRE0))) {}
  UDR0 = 'a' + pattern;
  print(PSTR("\r\n"));
  eeprom_update_byte((u8 *)0, nextStd);
  eeprom_update_byte((u8 *)1, pattern);
}

int main() {
  DDRB = _BV(PB0) | _BV(PB1) | _BV(PB2);
  PORTB = 0;
  PORTD = _BV(PD2) | _BV(PD3);               // button pull-ups
  UCSR0A = _BV(U2X0);
  UBRR0 = 16;                                // 115200
  UCSR0B = _BV(RXEN0) | _BV(TXEN0);

  nextStd = std625 = eeprom_read_byte((u8 *)0) != 0;
  pattern = eeprom_read_byte((u8 *)1);
  if (pattern >= PATTERNS) pattern = 0;
  draw();

  pixStart = PIX_START(std625);
  seg = fields[!std625][0];
  loadSeg();
  band = bands[0];
  rowsLeft = band->rows;
  OCR1A = top_;
  OCR1B = width_;
  // Fast PWM with OCR1A as top; OC1B low from the start of the period
  TCCR1A = _BV(COM1B1) | _BV(COM1B0) | _BV(WGM11) | _BV(WGM10);
  TIMSK1 = _BV(TOIE1);
  TCCR1B = _BV(WGM13) | _BV(WGM12) | _BV(CS10);
  sei();
  print(PSTR("Nano composite test: p=625/50 n=525/60 space=next a-k=pattern\r\n"));

  u8 held[2] = {0, 0};
  for (;;) {
    if (vblank) {
      vblank = 0;
      animate();
      for (u8 i = 0; i < 2; i++) {           // buttons, three fields debounce
        if (PIND & _BV(PD2 + i)) held[i] = 0;
        else if (held[i] < 4 && ++held[i] == 3) {
          if (i) nextStd = !nextStd;
          else pattern = (pattern + 1) % PATTERNS;
          changed();
        }
      }
    }
    if (UCSR0A & _BV(RXC0)) {
      const u8 c = UDR0;
      if (c == 'p') nextStd = 1;
      else if (c == 'n') nextStd = 0;
      else if (c == ' ') pattern = (pattern + 1) % PATTERNS;
      else if (c >= 'a' && c < 'a' + PATTERNS) pattern = c - 'a';
      else continue;
      changed();
    }
  }
}
