// ============================================================
// Вывод кадра JPEG на шилд 3.5" на ESP32-C6 (Bus_ParlioC6) полосами на всю ширину кадра — аналог tft35_dma.hpp
// - окно (CASET/RASET/RAMWR) — один раз на кадр, дальше пиксели идут сплошным потоком строк;
// - колбэк JPEGDEC отдаёт кусок своей полосы MCU (64×16 и т. п., слева направо) — put() копирует его в буфер
//   полосы экрана (с растяжением в 2^s раз повтором пикселей и строк), буфер JPEGDEC свободен сразу;
// - полоса дошла до правого края — уходит одной передачей DMA без копии, следующая заполняет второй буфер;
// - перед повторным заполнением буфера — ожидание конца его передачи (блокируясь на семафоре в шине).
// Буфер — BAND_ROWS строк экрана (30 КБ). Полоса MCU 16 строк: ×1 — 16 строк, ×2 — 32 (вывод и заполнение
// перекрываются); ×4 — 64 строки занимают оба буфера, и полоса ждёт конца прошлой. Больше 64 строк — put() = false.
// Передачи по-прежнему не ставятся в очередь (Bus_ParlioC6::send), длина полосы кратна 4 при чётной ширине.
// Вызывать внутри tft.startWrite() … tft.endWrite(): beginFrame -> put … -> finish. Один заголовок на программу.
// ============================================================
#pragma once

#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <string.h>

#include "lgfx_tft35_c6.hpp"

namespace Tft35Parlio {

static constexpr int MAX_W = 480;      // ширина строки экрана, px
static constexpr int BAND_ROWS = 32;   // строк экрана в одном буфере
static constexpr size_t BAND_BYTES = MAX_W * BAND_ROWS * 2;

// Замер: cpuUs — работа в put/finish без ожиданий шины, waitUs — ожидание буфера или конца передачи
struct Stats {
  uint32_t cpuUs, waitUs, strips, sends;
};

static uint16_t *s_band[2] = {nullptr, nullptr};
static uint32_t s_seq[2] = {0, 0};  // номер последней передачи из буфера
static int s_cur = 0;
static Bus_ParlioC6 *s_bus = nullptr;
static int s_w = 0, s_lw = 0;  // ширина источника и строки экрана (s_w << s_s)
static uint8_t s_s = 0;
static int s_sy = -1;              // строка источника открытой полосы; -1 — нет
static int s_rows = 0, s_b0 = 0;   // строк экрана в полосе, первый буфер
static Stats s_st = {};

// Один раз, после tft.init(): два буфера DMA по 30 КБ
static inline bool begin(LGFX_TFT35_C6 &tft) {
  s_bus = &tft.bus();
  for (auto &b : s_band) {
    if (!b) b = (uint16_t *)heap_caps_malloc(BAND_BYTES, MALLOC_CAP_DMA);
    if (!b) return false;
  }
  return true;
}

static inline const Stats &stats() { return s_st; }
static inline void resetStats() { s_st = {}; }

static inline void waitSeq(uint32_t seq) {
  if (s_bus->seqDone(seq)) return;
  const int64_t t0 = esp_timer_get_time();
  s_bus->waitSeq(seq);
  s_st.waitUs += (uint32_t)(esp_timer_get_time() - t0);
}

// Строка r полосы экрана: первые BAND_ROWS — в буфере s_b0, остальные — во втором
static inline uint16_t *rowPtr(int r) {
  return r < BAND_ROWS ? s_band[s_b0] + r * s_lw : s_band[s_b0 ^ 1] + (r - BAND_ROWS) * s_lw;
}

// Полоса — на шину. Прошлая передача должна закончиться (очереди нет): ждём здесь, чтобы учесть в waitUs
static inline void sendStrip() {
  for (int r = 0, b = s_b0; r < s_rows; r += BAND_ROWS, b ^= 1) {
    const int rows = s_rows - r < BAND_ROWS ? s_rows - r : BAND_ROWS;
    waitSeq(s_bus->issued());
    s_bus->writeBytes((const uint8_t *)s_band[b], (uint32_t)rows * s_lw * 2, true, true);
    s_seq[b] = s_bus->issued();
    s_st.sends++;
  }
  s_st.strips++;
  s_sy = -1;
}

// Кадр w×h пикселей источника в (x, y), растянутый в 2^s раз. false — шире экрана
static inline bool beginFrame(LGFX_TFT35_C6 &tft, int x, int y, int w, int h, uint8_t s) {
  if (!s_band[1] || w <= 0 || h <= 0 || (w << s) > MAX_W) return false;
  s_bus = &tft.bus();
  s_w = w;
  s_s = s;
  s_lw = w << s;
  s_sy = -1;
  tft.setAddrWindow(x, y, w << s, h << s);
  return true;
}

// Кусок w×h источника в (sx, sy) кадра, RGB565 big-endian с шагом строки stride. Куски одной полосы — слева
// направо, полосы — сверху вниз (порядок JPEGDEC). Копирует px — после возврата его можно перезаписать
static inline bool put(int sx, int sy, int w, int h, int stride, const uint16_t *px) {
  const int64_t t0 = esp_timer_get_time();
  const uint32_t wait0 = s_st.waitUs;
  if (sy != s_sy) {
    if (s_sy >= 0) sendStrip();  // прошлая полоса не дошла до правого края — отдать как есть
    const int rows = h << s_s;
    if (rows > 2 * BAND_ROWS) return false;
    s_sy = sy;
    s_rows = rows;
    if (rows <= BAND_ROWS) {  // один буфер: второй тем временем уходит
      s_b0 = s_cur;
      s_cur ^= 1;
      waitSeq(s_seq[s_b0]);
    } else {  // оба буфера
      s_b0 = 0;
      waitSeq(s_seq[0]);
      waitSeq(s_seq[1]);
    }
  }
  const int k = 1 << s_s, ox = sx << s_s, ob = (w << s_s) * 2;
  for (int r = 0; r < h; r++, px += stride) {
    const int y0 = r << s_s;
    uint16_t *d = rowPtr(y0) + ox;
    if (k == 1) {
      // Строка куска — 128 Б: словами без вызова memcpy кадр на ~0.25 мс быстрее (сама копия 300 КБ — ~1.2 мс)
      if (!(((uintptr_t)d | (uintptr_t)px) & 3) && !(w & 1)) {
        uint32_t *d32 = (uint32_t *)d;
        const uint32_t *s32 = (const uint32_t *)px;
        int n = w / 2;
        for (; n >= 4; n -= 4, d32 += 4, s32 += 4) {
          const uint32_t a = s32[0], b = s32[1], c = s32[2], e = s32[3];
          d32[0] = a;
          d32[1] = b;
          d32[2] = c;
          d32[3] = e;
        }
        while (n--) *d32++ = *s32++;
      } else {
        memcpy(d, px, w * 2);
      }
      continue;
    }
    // ox и s_lw чётные: строка выровнена на 4 — пиксель пишется словами по два; повтор строк — memcpy
    uint32_t *d32 = (uint32_t *)d;
    if (k == 2) {
      for (int c = 0; c < w; c++) {
        const uint32_t v = px[c];
        d32[c] = v | v << 16;
      }
    } else if (k == 4) {
      for (int c = 0; c < w; c++) {
        const uint32_t v = px[c];
        d32[2 * c] = d32[2 * c + 1] = v | v << 16;
      }
    } else {
      for (int c = 0; c < w; c++) {
        uint32_t v = px[c];
        v |= v << 16;
        for (int i = 0; i < k / 2; i++) *d32++ = v;
      }
    }
    for (int i = 1; i < k; i++) memcpy(rowPtr(y0 + i) + ox, d, ob);
  }
  if (sx + w >= s_w) sendStrip();
  s_st.cpuUs += (uint32_t)(esp_timer_get_time() - t0) - (s_st.waitUs - wait0);
  return true;
}

// Конец кадра: недописанная полоса — на шину, ожидание конца вывода
static inline void finish() {
  const int64_t t0 = esp_timer_get_time();
  const uint32_t wait0 = s_st.waitUs;
  if (s_sy >= 0) sendStrip();
  s_bus->flush();
  waitSeq(s_bus->issued());
  s_st.cpuUs += (uint32_t)(esp_timer_get_time() - t0) - (s_st.waitUs - wait0);
}

}  // namespace Tft35Parlio
