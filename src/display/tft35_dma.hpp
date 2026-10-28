// ============================================================
// DMA-вывод пикселей на шилд 3.5" поверх шины LovyanGFX (I2S0 в режиме LCD, формат Bus_Parallel8)
// Формат тот же, что у LovyanGFX: выборка I2S — 16 бит, байт шины в битах 0–7, RS — бит 8 (линия RS идёт как
// 9-й бит данных), в 32-битном слове FIFO — две выборки, первая в старшей половине. Отличия от Bus_Parallel8:
// - полоса уходит ОДНОЙ передачей DMA вместе с командами окна (CASET/RASET/RAMWR — выборки с RS = 0);
// - пиксель раскладывается одним 32-битным словом (два байта шины с RS = 1), без кэша по 128 Б;
// - конец передачи — прерывание out_eof и семафор: ЦП не крутится в ожидании.
// Два буфера: пока DMA шлёт один, ЦП раскладывает следующую полосу в другой.
// Вызывать внутри tft.startWrite() … tft.endWrite() (там LovyanGFX настраивает частоту и формат I2S0),
// перед tft.endWrite() — finish(tft). Заголовок подключается в одну единицу трансляции (как lgfx_tft35.hpp).
// ============================================================
#pragma once

#include <esp32/rom/lldesc.h>
#include <esp_intr_alloc.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <soc/i2s_reg.h>
#include <soc/i2s_struct.h>
#include <string.h>

#include "lgfx_tft35.hpp"

namespace Tft35Dma {

static constexpr int CHUNK_PX = 1024;  // пикселей в одной передаче: полоса JPEGDEC (до 1024 px) целиком
static constexpr int HDR_WORDS = 6;    // окно: NOP, CASET+4, RASET+4, RAMWR = 12 выборок
static constexpr int BUF_WORDS = CHUNK_PX + HDR_WORDS;
static constexpr size_t DESC_MAX = 4092;  // lldesc: длина — 12 бит, кратно 4
static constexpr int DESC_PER_BUF = (BUF_WORDS * 4 + DESC_MAX - 1) / DESC_MAX;

// Значения регистра conf — как в Bus_Parallel8.inl
static constexpr uint32_t CONF_DEFAULT = I2S_TX_MSB_RIGHT | I2S_TX_RIGHT_FIRST | I2S_RX_RIGHT_FIRST;
static constexpr uint32_t CONF_START = CONF_DEFAULT | I2S_TX_START;
static constexpr uint32_t CONF_RESET = CONF_DEFAULT | I2S_TX_RESET;

static uint32_t s_buf[2][BUF_WORDS];  // .bss — внутренняя RAM, доступна DMA
static lldesc_t s_desc[2][DESC_PER_BUF];
static int s_cur = 0;
static bool s_inflight = false;
static SemaphoreHandle_t s_done = nullptr;
static intr_handle_t s_intr = nullptr;

static void IRAM_ATTR isr(void *) {
  const uint32_t st = I2S0.int_st.val;
  I2S0.int_clr.val = st;
  if (st & I2S_OUT_EOF_INT_ST) {
    I2S0.int_ena.val = 0;  // разрешаем только на время своей передачи: передачи LovyanGFX тоже ставят eof
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(s_done, &woken);
    if (woken) portYIELD_FROM_ISR();
  }
}

// Один раз, после tft.init(). Прерывание — на ядре вызывающей задачи
static inline bool begin() {
  if (s_done) return true;
  s_done = xSemaphoreCreateBinary();
  if (!s_done) return false;
  I2S0.int_ena.val = 0;
  return esp_intr_alloc(ETS_I2S0_INTR_SOURCE, ESP_INTR_FLAG_LOWMED, isr, nullptr, &s_intr) == ESP_OK;
}

static inline void waitDone() {
  if (!s_inflight) return;
  xSemaphoreTake(s_done, portMAX_DELAY);
  s_inflight = false;
}

static inline void start(int b, size_t words, uint32_t busHz) {
  size_t bytes = words * 4;
  uint8_t *p = (uint8_t *)s_buf[b];
  lldesc_t *d = s_desc[b];
  for (;;) {
    const size_t n = bytes < DESC_MAX ? bytes : DESC_MAX;
    bytes -= n;
    d->size = n;
    d->length = n;
    d->buf = p;
    d->owner = 1;
    d->sosf = 0;
    d->offset = 0;
    d->eof = bytes == 0;
    d->empty = bytes ? (uint32_t)(d + 1) : 0;
    if (!bytes) break;
    p += n;
    d++;
  }
  waitDone();  // предыдущая передача (другой буфер) прочитана DMA
  while (!I2S0.state.tx_idle) {}  // и вышла из FIFO на шину
  I2S0.conf.val = CONF_RESET | I2S_TX_FIFO_RESET;
  I2S0.out_link.val = I2S_OUTLINK_START | ((uint32_t)s_desc[b] & I2S_OUTLINK_ADDR);
  while (!I2S0.state.tx_fifo_reset_back) {}
  xSemaphoreTake(s_done, 0);
  I2S0.int_clr.val = ~0u;
  I2S0.int_ena.val = I2S_OUT_EOF_INT_ENA;
  uint32_t wait = 16 + (80000000u / busHz) / 4;
  do { __asm__ __volatile__("nop"); } while (--wait);
  I2S0.conf.val = CONF_START;
  s_inflight = true;
}

// Две выборки в слово: первая — в старшей половине
static inline uint32_t pairWord(uint16_t first, uint16_t second) { return (uint32_t)first << 16 | second; }
static inline uint16_t cmdS(uint8_t c) { return c; }
static inline uint16_t datS(uint8_t d) { return 0x100 | d; }

// Пиксель RGB565 big-endian (в памяти: старший байт, младший) -> слово: два байта шины с RS = 1
static inline uint32_t pixWord(uint16_t v) { return (uint32_t)(v & 0xFF) << 16 | v >> 8 | 0x01000100u; }

// Строка пикселей -> слова шины; по два пикселя за 32-битное чтение, если адрес выровнен (полосы JPEGDEC — да).
// Слово байт [h0 l0 h1 l1]: пиксель 0 -> h0 << 16 | l0, пиксель 1 -> h1 << 16 | l1
static inline void packRow(uint32_t *d, const uint16_t *src, int w) {
  int c = 0;
  if (!((uintptr_t)src & 3)) {
    const uint32_t *s2 = (const uint32_t *)src;
    for (; c + 1 < w; c += 2) {
      const uint32_t v = *s2++;
      d[c] = (v & 0xFF) << 16 | (v >> 8 & 0xFF) | 0x01000100u;
      d[c + 1] = (v & 0xFF0000u) | v >> 24 | 0x01000100u;
    }
  }
  for (; c < w; c++) d[c] = pixWord(src[c]);
}

// w×h пикселей RGB565 big-endian (шаг строки stride), растянутых в 2^s раз повтором пикселей.
// Возвращается, когда px разложен по буферам (px можно переиспользовать); DMA идёт дальше сам
static inline void writeRect(int x, int y, int w, int h, int stride, const uint16_t *px, uint8_t s, uint32_t busHz) {
  const int k = 1 << s, lw = w << s;
  const int x1 = x + lw - 1, y1 = y + (h << s) - 1;
  const int rowsPerChunk = CHUNK_PX / lw;  // выходных строк (lw <= 480 -> не меньше 2)
  bool first = true;
  int r = 0, dup = 0;  // строка источника и сколько её копий уже выведено
  while (r < h) {
    uint32_t *o = s_buf[s_cur];
    uint32_t *w0 = o;
    if (first) {
      const uint16_t hs[12] = {cmdS(0x00),       cmdS(0x2A),       datS(x >> 8),      datS(x & 0xFF),
                               datS(x1 >> 8),    datS(x1 & 0xFF),  cmdS(0x2B),        datS(y >> 8),
                               datS(y & 0xFF),   datS(y1 >> 8),    datS(y1 & 0xFF),   cmdS(0x2C)};
      for (int i = 0; i < 12; i += 2) *o++ = pairWord(hs[i], hs[i + 1]);
      first = false;
    } else {
      *o++ = pairWord(cmdS(0x00), cmdS(0x3C));  // Memory Write Continue
    }
    for (int n = 0; n < rowsPerChunk && r < h; n++) {
      if (dup == 0 || n == 0) {  // повтор строки — копией из этой же порции, иначе раскладка заново
        const uint16_t *src = px + r * stride;
        uint32_t *d = o;
        if (k == 1) {
          packRow(d, src, w);
        } else {
          for (int c = 0; c < w; c++) {
            const uint32_t v = pixWord(src[c]);
            for (int i = 0; i < k; i++) *d++ = v;
          }
        }
      } else {
        memcpy(o, o - lw, lw * 4);  // повтор строки при растяжении
      }
      o += lw;
      if (++dup == k) {
        dup = 0;
        r++;
      }
    }
    start(s_cur, o - w0, busHz);
    s_cur ^= 1;
  }
}

// Дождаться конца вывода и сбросить запомненное окно LovyanGFX (окно на экране меняли в обход неё)
static inline void finish(LGFX_TFT35 &tft) {
  waitDone();
  while (!I2S0.state.tx_idle) {}
  I2S0.out_link.val = 0;
  tft.setWindow(0, 0, 0, 0);
  tft.setWindow(1, 1, 1, 1);
}

}  // namespace Tft35Dma
