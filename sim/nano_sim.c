/* Runs the Nano firmware in simavr and records its three video pins as an
 * analog signal, one byte per CPU cycle, scaled like the ESP32's DAC codes.
 *   nano_sim firmware.elf out.u8 milliseconds [serial characters]
 *
 * simavr has neither Timer1 mode 15 nor double-buffered compare registers, so
 * Timer1 is modelled here after the ATmega328P datasheet, section 20.9.3:
 * OCR1A/OCR1B take effect at BOTTOM; OC1B (inverting) is cleared at BOTTOM and
 * set after the compare match. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "avr_ioport.h"
#include "avr_uart.h"
#include "sim_avr.h"
#include "sim_elf.h"

enum { TIMSK1 = 0x6F, TIFR1 = 0x36, TCCR1A = 0x80, TCCR1B = 0x81, TCNT1L = 0x84, TCNT1H = 0x85, OCR1AL = 0x88, OCR1BL = 0x8A };

extern avr_kind_t mega328;
static avr_t *avr;
static uint64_t bottom, last;
static uint8_t *out;
static size_t size;
static int sync_pin, pb0, pb1, running;
static avr_int_vector_t ovf = {.vector = 13, .enable = AVR_IO_REGBIT(TIMSK1, 0), .raised = AVR_IO_REGBIT(TIFR1, 0)};

static void record(uint64_t now) { /* the level held since the last change */
  const double gs = 1 / 1000., g0 = 1 / 1200., g1 = 1 / 680., g = gs + g0 + g1 + 1 / 75.;
  const double v = 5 * (sync_pin * gs + pb0 * g0 + pb1 * g1) / g;
  const uint8_t code = v * 255 / 3.3 + .5;
  for (; last < now && last < size; last++) out[last] = code;
}
static avr_cycle_count_t set_sync(avr_t *a, avr_cycle_count_t when, void *p) {
  (void)a; (void)p;
  record(when);
  sync_pin = 1;
  return 0;
}
static avr_cycle_count_t at_bottom(avr_t *a, avr_cycle_count_t when, void *p) {
  (void)p;
  const int top = a->data[OCR1AL] | a->data[OCR1AL + 1] << 8, cmp = a->data[OCR1BL] | a->data[OCR1BL + 1] << 8;
  bottom = when;
  record(when);
  sync_pin = 0;
  avr_cycle_timer_register(a, when + cmp + 1 - a->cycle, set_sync, NULL);
  avr_raise_interrupt(a, &ovf);
  return when + top + 1;
}
static void plain_write(avr_t *a, avr_io_addr_t addr, uint8_t v, void *p) {
  (void)p;
  a->data[addr] = v;
  if (addr == TCCR1B && (v & 7) == 1 && !running) {
    if ((v & 0x18) != 0x18 || a->data[TCCR1A] != 0x33) exit((fprintf(stderr, "unexpected timer mode\n"), 1));
    running = 1;
    avr_cycle_timer_register(a, 1, at_bottom, NULL);
  }
}
static uint8_t read_count(avr_t *a, avr_io_addr_t addr, void *p) {
  (void)p;
  const unsigned t = a->cycle - bottom;
  if (addr == TCNT1L) a->data[TCNT1H] = t >> 8;
  return addr == TCNT1L ? t & 255 : a->data[TCNT1H];
}
static void pin(avr_irq_t *irq, uint32_t v, void *p) {
  (void)irq;
  record(avr->cycle);
  *(int *)p = v;
}
static void uart(avr_irq_t *irq, uint32_t v, void *p) { (void)irq; (void)p; fputc(v, stderr); }

int main(int argc, char **argv) {
  if (argc < 4) return 2;
  elf_firmware_t f;
  memset(&f, 0, sizeof f);
  if (elf_read_firmware(argv[1], &f)) return 1;
  avr = mega328.make();
  avr_init(avr);
  avr->frequency = f.frequency = 16000000;
  avr_load_firmware(avr, &f);
  size = atof(argv[3]) * 16000;
  out = calloc(size, 1);
  for (int a = TCCR1A; a <= OCR1BL + 1; a++) {
    avr->io[AVR_DATA_TO_IO(a)].w.c = plain_write;
    avr->io[AVR_DATA_TO_IO(a)].w.param = NULL;
  }
  avr->io[AVR_DATA_TO_IO(TCNT1L)].r.c = read_count;
  avr->io[AVR_DATA_TO_IO(TCNT1H)].r.c = read_count;
  avr_register_vector(avr, &ovf);
  avr_irq_register_notify(avr_io_getirq(avr, AVR_IOCTL_IOPORT_GETIRQ('B'), 0), pin, &pb0);
  avr_irq_register_notify(avr_io_getirq(avr, AVR_IOCTL_IOPORT_GETIRQ('B'), 1), pin, &pb1);
  for (int i = 2; i < 4; i++) avr_raise_irq(avr_io_getirq(avr, AVR_IOCTL_IOPORT_GETIRQ('D'), i), 1);
  uint32_t flags = 0;
  avr_ioctl(avr, AVR_IOCTL_UART_GET_FLAGS('0'), &flags);
  flags &= ~(AVR_UART_FLAG_STDIO | AVR_UART_FLAG_POLL_SLEEP);
  avr_ioctl(avr, AVR_IOCTL_UART_SET_FLAGS('0'), &flags);
  avr_irq_register_notify(avr_io_getirq(avr, AVR_IOCTL_UART_GETIRQ('0'), UART_IRQ_OUTPUT), uart, NULL);
  avr_irq_t *in = avr_io_getirq(avr, AVR_IOCTL_UART_GETIRQ('0'), UART_IRQ_INPUT);
  const char *keys = argc > 4 ? argv[4] : "";
  while (avr->cycle < size) {
    if (*keys && avr->cycle > 16000 * 30) avr_raise_irq(in, *keys++);
    const int s = avr_run(avr);
    if (s == cpu_Done || s == cpu_Crashed) return fprintf(stderr, "crashed\n"), 1;
  }
  record(size);
  FILE *o = fopen(argv[2], "wb");
  fwrite(out, 1, size, o);
  fclose(o);
}
