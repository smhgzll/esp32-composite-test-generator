// The I2S/APLL/DAC register recipe follows video_out.h of ESP_8_BIT,
// https://github.com/rossumur/esp_8_bit, which comes with this notice:
//
// Copyright (c) 2020, Peter Barrett
//
// Permission to use, copy, modify, and/or distribute this software for
// any purpose with or without fee is hereby granted, provided that the
// above copyright notice and this permission notice appear in all copies.
//
// THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL
// WARRANTIES WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED
// WARRANTIES OF MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR
// BE LIABLE FOR ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES
// OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS,
// WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION,
// ARISING OUT OF OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS
// SOFTWARE.
#include "video_hw.h"

#include <Arduino.h>
#include <driver/dac.h>
#include <driver/periph_ctrl.h>
#include <esp_heap_caps.h>
#include <esp_intr_alloc.h>
#include <rom/lldesc.h>
#include <soc/i2s_reg.h>
#include <soc/i2s_struct.h>
#include <soc/rtc.h>
#include <math.h>

#if ESP_IDF_VERSION_MAJOR != 4 || !CONFIG_IDF_TARGET_ESP32
#error "Needs a classic ESP32 (WROOM/WROVER) and Arduino core 2.x, see platformio.ini"
#endif

static const int RING = 6;   // line buffers; even, see cvbsLineLength()
static lldesc_t desc[RING];  // .bss, so internal RAM
static intr_handle_t isrHandle;
static int nextBuf;
static volatile uint32_t busy, late;
static uint32_t loadBusy, loadT0;
static int loadPct;

static void IRAM_ATTR videoIsr(void *) {
  const uint32_t t0 = xthal_get_ccount();
  const uint32_t st = I2S0.int_st.val;
  I2S0.int_clr.val = st;
  if (!(st & I2S_OUT_EOF_INT_ST)) return;
  // Refill everything up to the buffer that was sent last. Normally one, more
  // if the interrupt was held up.
  const lldesc_t *done = (const lldesc_t *)I2S0.out_eof_des_addr;
  for (int i = 0; i < RING; i++) {
    lldesc_t *d = &desc[nextBuf];
    if (++nextBuf == RING) nextBuf = 0;
    cvbsRenderLine((uint16_t *)d->buf);
    if (d == done) break;
    late++;
  }
  busy += xthal_get_ccount() - t0;
}

static void setSampleRate(double fs) {
  // sample rate = APLL / 4;  APLL = xtal * (4 + sdm) / (2 * (odiv + 2)),
  // with the numerator (VCO) kept within 350..500 MHz
  const double xtal = rtc_clk_xtal_freq_get() * 1e6;
  int odiv = 0;
  while (odiv < 31 && fs * 8 * (odiv + 2) < 350e6) odiv++;
  const uint32_t sdm = lround((fs * 8 * (odiv + 2) / xtal - 4) * 65536);
#ifndef CVBS_QEMU   // the emulator has no PLL and would wait for it forever
  rtc_clk_apll_enable(true, sdm & 255, sdm >> 8 & 255, sdm >> 16, odiv);
#else
  (void)sdm;
#endif
}

static void start(const CvbsConfig &cfg) {
  cvbsConfigure(cfg);
  for (int i = 0; i < RING; i++) {
    const int bytes = cvbsLineLength(i) * 2;
    desc[i].length = desc[i].size = bytes;
    cvbsRenderLine((uint16_t *)desc[i].buf);
  }
  nextBuf = 0;

  I2S0.conf.val = 0;
  I2S0.conf.tx_reset = 1;
  I2S0.conf.tx_fifo_reset = 1;
  I2S0.conf.tx_reset = 0;
  I2S0.conf.tx_fifo_reset = 0;
  I2S0.lc_conf.out_rst = 1;
  I2S0.lc_conf.out_rst = 0;
  I2S0.conf.tx_right_first = 1;
  I2S0.conf.tx_mono = 1;
  I2S0.conf2.val = 0;
  I2S0.conf2.lcd_en = 1;
  I2S0.fifo_conf.tx_fifo_mod_force_en = 1;
  I2S0.fifo_conf.tx_fifo_mod = 1;            // 16 bit, single channel
  I2S0.fifo_conf.dscr_en = 1;
  I2S0.sample_rate_conf.tx_bits_mod = 16;
  I2S0.conf_chan.tx_chan_mod = 1;
  setSampleRate(cvbsStd().fs);
  I2S0.clkm_conf.clkm_div_num = 1;
  I2S0.clkm_conf.clkm_div_b = 0;
  I2S0.clkm_conf.clkm_div_a = 1;
  I2S0.sample_rate_conf.tx_bck_div_num = 1;
  I2S0.clkm_conf.clka_en = 1;                // clock from the audio PLL

  I2S0.out_link.addr = (uint32_t)desc;
  I2S0.int_clr.val = 0xFFFFFFFF;
  I2S0.int_ena.val = 0;
  I2S0.int_ena.out_eof = 1;
  I2S0.out_link.start = 1;
  I2S0.conf.tx_start = 1;
}

bool videoBegin(const CvbsConfig &cfg) {
  for (int i = 0; i < RING; i++) {
    desc[i].buf = (uint8_t *)heap_caps_calloc(CVBS_MAX_SAMPLES, 2, MALLOC_CAP_DMA);
    if (!desc[i].buf) return false;
    desc[i].owner = 1;
    desc[i].eof = 1;
    desc[i].empty = (uint32_t)&desc[(i + 1) % RING];
  }
  periph_module_enable(PERIPH_I2S0_MODULE);
  if (esp_intr_alloc(ETS_I2S0_INTR_SOURCE, ESP_INTR_FLAG_LEVEL3 | ESP_INTR_FLAG_IRAM, videoIsr, nullptr,
                     &isrHandle) != ESP_OK)
    return false;
  dac_output_enable(DAC_CHANNEL_1);          // GPIO25
  dac_i2s_enable();
  start(cfg);
  loadT0 = millis();
  return true;
}

void videoStop() {
  I2S0.int_ena.val = 0;
  delay(2);                                  // let a running interrupt finish
  I2S0.out_link.stop = 1;
  I2S0.conf.tx_start = 0;
}

void videoRestart(const CvbsConfig &cfg) {
  videoStop();
  start(cfg);
}

int videoLoadPercent() {                     // needs calling every few seconds
  const uint32_t now = millis(), dt = now - loadT0, b = busy;
  if (dt >= 500) {
    loadPct = (uint64_t)(b - loadBusy) * 100 / ((uint64_t)dt * 1000 * getCpuFrequencyMhz());
    loadBusy = b;
    loadT0 = now;
  }
  return loadPct;
}

uint32_t videoLateLines() { return late; }
