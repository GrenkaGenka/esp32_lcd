// ============================================================
// Вывод кадра JPEG на шилд 3.5" на ESP32-C6 (Bus_ParlioC6) полосами на всю ширину кадра — аналог tft35_dma.hpp
// - окно (CASET/RASET/RAMWR) — один раз на кадр, дальше пиксели идут сплошным потоком строк;
// - колбэк JPEGDEC отдаёт кусок своей полосы MCU (64×16 и т. п., слева направо) — put() копирует его в буфер
//   полосы экрана (с растяжением в 2^s раз повтором пикселей и строк), буфер JPEGDEC свободен сразу;
// - полоса дошла до правого края — уходит одной передачей DMA без копии, следующая заполняет второй буфер;
// - перед повторным заполнением буфера — ожидание конца его передачи (блокируясь на семафоре в шине).
// Буфер — BAND_ROWS строк экрана (30 КБ). Полоса MCU 16 строк: ×1 — 16 строк, ×2 — 32 (вывод и заполнение
// перекрываются); ×4 — 64 строки занимают оба буфера, и полоса ждёт конца прошлой. Больше 64 строк — put() = false.
// s = SCALE_3_2 — растяжение ×1.5 (320×213 -> 480×320): каждые 2 пикселя и 2 строки источника дают 3, средний —
// среднее соседей (повтором были бы точки попеременно 1 и 2 px — неровные линии текста); полоса 16 строк -> 24.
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
static constexpr uint8_t SCALE_3_2 = 3;  // s: ×1.5 (0–2 — ×2^s)

// Пикселей экрана из n пикселей источника: ×2^s или ×1.5 (пара -> 3, непарный последний -> 2: 213 строк -> 320)
static inline int outLen(int n, uint8_t s) { return s == SCALE_3_2 ? 3 * (n >> 1) + 2 * (n & 1) : n << s; }

// Среднее двух пикселей RGB565 big-endian: по полям в обычном порядке байт (зелёный разрезан между байтами),
// младший бит каждого поля — округление вверх: точка на белом (31 и 30) даёт белый средний пиксель, а не второй
// тёмный (вниз точка у края картинки при x1.5 занимала вдвое больше пикселей экрана; docs/c6_pixel_accuracy.md,
// раздел 12). Обратная сторона — светлое на тёмном чуть шире
static inline uint16_t avg565(uint16_t a, uint16_t b) {
  a = __builtin_bswap16(a);
  b = __builtin_bswap16(b);
  return __builtin_bswap16((uint16_t)(((a & 0xF7DE) >> 1) + ((b & 0xF7DE) >> 1) + ((a | b) & 0x0821)));
}

// Два пикселя в слове: порядок байт внутри каждой половины — наоборот (big-endian <-> обычный). Сдвигами и масками:
// у C6 (RV32IMAC, без Zbb) __builtin_bswap* — не одна инструкция, с ними ×1.5 стоил 20 мс CPU на кадр
static inline uint32_t swap2(uint32_t x) { return ((x >> 8) & 0x00FF00FFu) | ((x << 8) & 0xFF00FF00u); }

// Среднее двух пар пикселей в обычном порядке байт, вверх, как avg565; маска до сдвига — бит верхней половины не
// перетекает в нижнюю
static inline uint32_t avg2(uint32_t x, uint32_t y) {
  return ((x & 0xF7DEF7DEu) >> 1) + ((y & 0xF7DEF7DEu) >> 1) + ((x | y) & 0x08210821u);
}

// Строка ×1.5: пара a b -> a (a+b)/2 b. По 4 пикселя источника (2 слова) -> 3 слова экрана, если выровнено
static inline void expand32(uint16_t *d, const uint16_t *s, int w) {
  int c = 0;
  if (!(((uintptr_t)d | (uintptr_t)s) & 3)) {
    uint32_t *d32 = (uint32_t *)d;
    const uint32_t *s32 = (const uint32_t *)s;
    for (; c + 3 < w; c += 4, s32 += 2, d32 += 3) {
      const uint32_t w0 = s32[0], w1 = s32[1];  // [a0 b0] [a1 b1], младшая половина — левый пиксель
      const uint32_t n0 = swap2(w0), n1 = swap2(w1);
      const uint32_t m = swap2(avg2((n0 & 0xFFFFu) | (n1 << 16), (n0 >> 16) | (n1 & 0xFFFF0000u)));  // [m0 m1]
      d32[0] = (w0 & 0xFFFFu) | (m << 16);           // a0 m0
      d32[1] = (w0 >> 16) | (w1 << 16);              // b0 a1
      d32[2] = (m >> 16) | (w1 & 0xFFFF0000u);       // m1 b1
    }
    d = (uint16_t *)d32;
  }
  for (; c + 1 < w; c += 2, d += 3) {
    const uint16_t a = s[c], b = s[c + 1];
    d[0] = a;
    d[1] = avg565(a, b);
    d[2] = b;
  }
  if (c < w) d[0] = d[1] = s[c];
}

// Средняя строка ×1.5 из двух соседних: n пикселей; по два за слово, если всё выровнено
static inline void avgRows(uint16_t *d, const uint16_t *a, const uint16_t *b, int n) {
  int i = 0;
  if (!(((uintptr_t)d | (uintptr_t)a | (uintptr_t)b) & 3)) {
    uint32_t *d32 = (uint32_t *)d;
    const uint32_t *a32 = (const uint32_t *)a, *b32 = (const uint32_t *)b;
    for (; i + 1 < n; i += 2) *d32++ = swap2(avg2(swap2(*a32++), swap2(*b32++)));
  }
  for (; i < n; i++) d[i] = avg565(a[i], b[i]);
}

// 555: младший бит G (бит 13 слова big-endian) — копия старшего (бит 2), как панель расширяет R и B до 6 бит.
// По два пикселя за слово, если выровнено. Используется при ESPD_555
static inline void to555(uint16_t *p, size_t n) {
  size_t i = 0;
  if (!((uintptr_t)p & 3)) {
    uint32_t *w = (uint32_t *)p;
    for (; i + 1 < n; i += 2, w++) *w = (*w & ~0x20002000u) | ((*w << 11) & 0x20002000u);
  }
  for (; i < n; i++) p[i] = (uint16_t)((p[i] & ~0x2000u) | ((p[i] << 11) & 0x2000u));
}

// Замер: cpuUs — работа в put/finish без ожиданий шины, waitUs — ожидание буфера или конца передачи
struct Stats {
  uint32_t cpuUs, waitUs, strips, sends;
};

static uint16_t *s_band[2] = {nullptr, nullptr};
static uint32_t s_seq[2] = {0, 0};  // номер последней передачи из буфера
static int s_cur = 0;
static Bus_ParlioC6 *s_bus = nullptr;
static int s_w = 0, s_h = 0, s_lw = 0;  // размер источника и строка экрана (outLen(s_w, s_s))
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
#if defined(ESPD_555) && ESPD_555
    to555(s_band[b], (size_t)rows * s_lw);  // после растяжения: средние x1.5 тоже на сетке 555
#endif
    waitSeq(s_bus->issued());
    s_bus->writeBytes((const uint8_t *)s_band[b], (uint32_t)rows * s_lw * 2, true, true);
    s_seq[b] = s_bus->issued();
    s_st.sends++;
  }
  s_st.strips++;
  s_sy = -1;
}

// Кадр w×h пикселей источника в (x, y), растянутый в 2^s раз (s = SCALE_3_2 — в 1.5). false — шире экрана
static inline bool beginFrame(LGFX_TFT35_C6 &tft, int x, int y, int w, int h, uint8_t s) {
  if (!s_band[1] || w <= 0 || h <= 0 || s > SCALE_3_2 || outLen(w, s) > MAX_W) return false;
  s_bus = &tft.bus();
  s_w = w;
  s_h = h;
  s_s = s;
  s_lw = outLen(w, s);
  s_sy = -1;
  tft.setAddrWindow(x, y, s_lw, outLen(h, s));
  return true;
}

// Кусок ×1.5: пары строк источника -> 3 строки экрана (средняя — среднее соседних); sx и начало полосы чётные
static inline void put32(int sx, int w, int h, int stride, const uint16_t *px) {
  const int ox = outLen(sx, SCALE_3_2), n = outLen(w, SCALE_3_2);
  for (int r = 0; r < h; r += 2, px += 2 * stride) {
    const int y0 = (r >> 1) * 3;
    uint16_t *a = rowPtr(y0) + ox;
    expand32(a, px, w);
    if (r + 1 >= h) {  // непарная последняя строка — дважды
      memcpy(rowPtr(y0 + 1) + ox, a, n * 2);
      continue;
    }
    uint16_t *b = rowPtr(y0 + 2) + ox;
    expand32(b, px + stride, w);
    avgRows(rowPtr(y0 + 1) + ox, a, b, n);
  }
}

// Кусок w×h источника в (sx, sy) кадра, RGB565 big-endian с шагом строки stride. Куски одной полосы — слева
// направо, полосы — сверху вниз (порядок JPEGDEC). Копирует px — после возврата его можно перезаписать
static inline bool put(int sx, int sy, int w, int h, int stride, const uint16_t *px) {
  const int64_t t0 = esp_timer_get_time();
  const uint32_t wait0 = s_st.waitUs;
  if (sy >= s_h || sx >= s_w) return true;  // за краем кадра: окно экрана такого не вмещает
  if (sy + h > s_h) h = s_h - sy;            // последняя полоса MCU ниже края кадра (213 строк при MCU 16)
  if (sx + w > s_w) w = s_w - sx;
  if (sy != s_sy) {
    if (s_sy >= 0) sendStrip();  // прошлая полоса не дошла до правого края — отдать как есть
    const int rows = outLen(h, s_s);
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
  for (int r = 0; r < h && s_s != SCALE_3_2; r++, px += stride) {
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
  if (s_s == SCALE_3_2) put32(sx, w, h, stride, px);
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
