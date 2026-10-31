// ============================================================
// Этап 1 переноса на C6 (docs/c6_migration.md): 3.5" 320×480 ILI9486 на шине PARLIO (bus_parlio_c6.hpp)
// Пины — include/board_pins_c6_tft35.h. Команды и логи — Serial (UART0 -> CH343, COM8), 115200
// Команды: help | info | bars | frame | detail | rot <0..3> | inv <0|1> | rgb <0|1> | clk <МГц> | bench | anim <кадров>
//          | drv <0..3> | tour | sniff | sniffg | bbh <N> | pdetail <0..2|1.5> | ptext <0..2|1.5> | pbench
//          | psniff | reboot
// pdetail/pbench/psniff — этап 2, вывод кадра полосами (tft35_parlio.hpp): картинка ×1/×2/×4/×1.5, замер, анализатор;
// ptext 1|1.5 — текст в разрешении источника, растянутый ×2 / ×1.5: сравнить читаемость.
// sniff/sniffg — программный анализатор шины на 5 кГц (стык передач DMA; окно и пиксели LovyanGFX с DC).
// drv по умолчанию 0: с 3 на перемычках к шилду звон — сбои в случайных местах даже на 10 МГц
// inv/rgb/rot/clk/drv/bbh сохраняются в NVS. После старта — визуальный тур по кругу до любого ввода.
// bench: заливка цветом и кадр полосами на 20/24/30 МГц; cpu — до возврата из вызова, total — до конца передачи.
// ============================================================

#include <Arduino.h>
#include <Preferences.h>
#include <driver/gpio.h>
#include <soc/gpio_periph.h>
#include <soc/gpio_reg.h>
#include <soc/io_mux_reg.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>

#include "display/lgfx_tft35_c6.hpp"
#include "display/tft35_parlio.hpp"

static LGFX_TFT35_C6 *tft = nullptr;
static Preferences prefs;

static constexpr int BAND_ROWS = 32;
static constexpr int MAX_W = 480;
static lgfx::swap565_t *band[2] = {nullptr, nullptr};  // две полосы: пока одна уходит по DMA, заполняется вторая

// Цвета строго uint16_t RGB565: целые/uint32_t LovyanGFX может трактовать как RGB888
static constexpr uint16_t C_BLACK = 0x0000, C_WHITE = 0xFFFF, C_RED = 0xF800, C_GREEN = 0x07E0,
                          C_BLUE = 0x001F, C_CYAN = 0x07FF, C_MAGENTA = 0xF81F, C_YELLOW = 0xFFE0,
                          C_NAVY = 0x000F;

static int W() { return tft->width(); }
static int H() { return tft->height(); }

static inline lgfx::swap565_t px(uint8_t r, uint8_t g, uint8_t b) { return lgfx::swap565_t(r, g, b); }

// ---------- Кадр «деталь» полосами ----------

// Шахматка 1 px, градиенты R/G/B/серый, клетка, бегущая полоса (phase); x, y — в пикселях экрана
static lgfx::swap565_t detailPx(int x, int y, uint32_t phase) {
  const int w = W(), h = H();
  lgfx::swap565_t c;
  uint8_t v = (uint8_t)((x * 255) / (w - 1));
  switch (y * 6 / h) {
    case 0: c = ((x ^ y) & 1) ? px(255, 255, 255) : px(0, 0, 0); break;
    case 1: c = px(v, 0, 0); break;
    case 2: c = px(0, v, 0); break;
    case 3: c = px(0, 0, v); break;
    case 4: c = px(v, v, v); break;
    default: c = ((x / 8 + y / 8) & 1) ? px(255, 128, 0) : px(0, 64, 255); break;
  }
  if (((x + (int)phase) % w) < 4) c = px(255, 255, 0);
  return c;
}

static void fillDetailBand(lgfx::swap565_t *dst, int y0, int rows, uint32_t phase) {
  const int w = W();
  for (int r = 0; r < rows; r++)
    for (int x = 0; x < w; x++) dst[r * w + x] = detailPx(x, y0 + r, phase);
}

// Полосы через pushImageDMA. waitDMA ждёт все передачи, так что заполнение и вывод здесь не перекрываются —
// это тест картинки, конвейер — этап 2. fill = false — полосы не пересчитываются (замер только вывода)
static void pushDetail(uint32_t phase, bool fill = true) {
  tft->startWrite();
  int k = 0;
  for (int y = 0; y < H(); y += BAND_ROWS, k ^= 1) {
    const int rows = min(BAND_ROWS, H() - y);
    if (fill) {
      tft->waitDMA();  // полоса k могла ещё уходить (передача двумя кругами раньше)
      fillDetailBand(band[k], y, rows, phase);
    }
    tft->pushImageDMA(0, y, W(), rows, band[k]);
  }
  tft->endWrite();
}

// ---------- Тест-паттерны ----------

static void drawBars() {
  struct Bar { uint16_t c; const char *n; };
  static const Bar bars[] = {
      {C_RED, "R"}, {C_GREEN, "G"}, {C_BLUE, "B"}, {C_WHITE, "W"},
      {C_CYAN, "C"}, {C_MAGENTA, "M"}, {C_YELLOW, "Y"}, {C_BLACK, "K"},
  };
  const int n = sizeof(bars) / sizeof(bars[0]);
  tft->startWrite();
  tft->setTextSize(3);
  for (int i = 0; i < n; i++) {
    int x0 = i * W() / n, x1 = (i + 1) * W() / n;
    tft->fillRect(x0, 0, x1 - x0, H(), bars[i].c);
    tft->setTextColor(bars[i].c == C_WHITE || bars[i].c == C_YELLOW || bars[i].c == C_CYAN ? C_BLACK : C_WHITE);
    tft->setCursor(x0 + 6, H() / 2 - 12);
    tft->print(bars[i].n);
  }
  tft->setTextSize(1);
  tft->endWrite();
  Serial.println("[bars] слева направо: R G B W C M Y K (не так — rgb 0|1, inv 0|1)");
}

// Рамка 1 px по краю + угловые метки: проверка геометрии и поворотов
static void drawFrame() {
  tft->startWrite();
  tft->fillScreen(C_BLACK);
  tft->drawRect(0, 0, W(), H(), C_WHITE);
  tft->fillRect(1, 1, 12, 12, C_RED);
  tft->fillRect(W() - 13, 1, 12, 12, C_GREEN);
  tft->fillRect(1, H() - 13, 12, 12, C_BLUE);
  tft->fillRect(W() - 13, H() - 13, 12, 12, C_YELLOW);
  tft->setTextColor(C_WHITE);
  tft->setTextSize(2);
  tft->setCursor(20, H() / 2 - 20);
  tft->printf("rot=%d %dx%d", tft->getRotation(), W(), H());
  tft->setCursor(20, H() / 2 + 4);
  tft->printf("C6 PARLIO %.2f MHz", tft->busClock() / 1e6);
  tft->setTextSize(1);
  tft->endWrite();
  Serial.printf("[frame] rot=%d %dx%d: белая рамка 1px видна со всех 4 сторон; "
                "углы: ЛВ=красный ПВ=зелёный ЛН=синий ПН=жёлтый\n",
                tft->getRotation(), W(), H());
}

static void drawCaption(const char *l1, const char *l2) {
  tft->startWrite();
  tft->fillScreen(C_NAVY);
  tft->setTextColor(C_WHITE);
  tft->setTextSize(4);
  tft->setCursor(16, H() / 2 - 36);
  tft->print(l1);
  tft->setTextSize(2);
  tft->setCursor(16, H() / 2 + 12);
  tft->print(l2);
  tft->setTextSize(1);
  tft->endWrite();
}

// ---------- Бенчмарк шины ----------

static uint32_t s_busHz = TFT35_BUS_HZ;  // рабочая частота (NVS "clk", команда clk)

static void runBench() {
  static const uint32_t freqs[] = {20000000, 24000000, 30000000};
  const uint32_t bytes = (uint32_t)W() * H() * 2;
  Serial.printf("[bench] кадр %dx%d = %u Б (теория на 20 МГц %.1f мс); fill — заливка, image — полосы %d строк DMA\n",
                W(), H(), (unsigned)bytes, bytes / 20e3, BAND_ROWS);
  Serial.println("[bench] bus_MHz | fill_cpu_ms fill_ms fill_fps | image_cpu_ms image_ms image_fps MB/s | передач");
  fillDetailBand(band[0], 0, BAND_ROWS, 0);
  fillDetailBand(band[1], BAND_ROWS, BAND_ROWS, 0);
  for (uint32_t f : freqs) {
    if (f > s_busHz) break;  // выше рабочей частоты экран может сбиться
    tft->setBusClock(f);
    const int iters = 10;
    int64_t cpu = 0, t0 = esp_timer_get_time();
    uint32_t n0 = tft->bus().issued();
    for (int i = 0; i < iters; i++) {
      tft->startWrite();
      const int64_t a = esp_timer_get_time();
      tft->fillScreen((i & 1) ? C_BLUE : C_RED);
      cpu += esp_timer_get_time() - a;
      tft->endWrite();  // ждёт конца передачи
    }
    const float fill_us = (esp_timer_get_time() - t0) / (float)iters, fill_cpu = cpu / (float)iters;
    const uint32_t fill_n = (tft->bus().issued() - n0) / iters;
    cpu = 0;
    n0 = tft->bus().issued();
    t0 = esp_timer_get_time();
    for (int i = 0; i < iters; i++) {
      const int64_t a = esp_timer_get_time();
      tft->startWrite();
      int k = 0;
      for (int y = 0; y < H(); y += BAND_ROWS, k ^= 1) tft->pushImageDMA(0, y, W(), min(BAND_ROWS, H() - y), band[k]);
      cpu += esp_timer_get_time() - a;
      tft->endWrite();
    }
    const float img_us = (esp_timer_get_time() - t0) / (float)iters, img_cpu = cpu / (float)iters;
    const uint32_t img_n = (tft->bus().issued() - n0) / iters;
    Serial.printf("[bench] %7.2f | %11.2f %7.2f %8.1f | %12.2f %8.2f %9.1f %5.2f | %u / %u\n", tft->busClock() / 1e6,
                  fill_cpu / 1e3, fill_us / 1e3, 1e6 / fill_us, img_cpu / 1e3, img_us / 1e3, 1e6 / img_us,
                  bytes / img_us, (unsigned)fill_n, (unsigned)img_n);
  }
  tft->setBusClock(s_busHz);
  Serial.printf("[bench] done, частота возвращена на %.2f МГц; cpu у image — вызовы pushImageDMA вместе с "
                "ожиданием DC (окно на каждую полосу)\n", tft->busClock() / 1e6);
}

// Анимация: реальный fps «генерация полосы + вывод»
static void runAnim(int frames) {
  int64_t t0 = esp_timer_get_time();
  for (int i = 0; i < frames; i++) pushDetail(i * 4);
  float sec = (esp_timer_get_time() - t0) / 1e6f;
  Serial.printf("[anim] %d кадров за %.2f с = %.1f fps @ %.2f МГц\n", frames, sec, frames / sec,
                tft->busClock() / 1e6);
}

// Ждёт ms, прерывается при любом вводе с UART
static bool waitOrInput(uint32_t ms) {
  uint32_t t0 = millis();
  while (millis() - t0 < ms) {
    if (Serial.available()) return false;
    delay(10);
  }
  return true;
}

static void feedFrame(uint8_t s, uint32_t phase, const uint16_t *src = nullptr);

// Визуальный тур по кругу до любого ввода: цвета -> 4 поворота -> анимация -> полосы этапа 2
static void runTour() {
  const uint8_t rot0 = tft->getRotation();
  Serial.println("[tour] старт, любой ввод — стоп");
  for (uint32_t pass = 1;; pass++) {
    Serial.printf("[tour] круг %u\n", (unsigned)pass);
    drawCaption("1 COLORS", "bars: R G B W C M Y K");
    if (!waitOrInput(1500)) break;
    drawBars();
    if (!waitOrInput(4000)) break;
    for (int r = 0; r < 4; r++) {
      char l1[16];
      snprintf(l1, sizeof(l1), "2 ROT %d", r);
      drawCaption(l1, "frame 1px on all 4 sides");
      if (!waitOrInput(1200)) goto done;
      tft->setRotation(r);
      drawFrame();
      if (!waitOrInput(3500)) goto done;
    }
    tft->setRotation(rot0);
    drawCaption("3 DETAIL", "look for noise / tearing");
    if (!waitOrInput(1500)) break;
    {
      uint32_t t0 = millis(), n = 0;
      for (; millis() - t0 < 5000; n++) {
        pushDetail(n * 4);
        if (Serial.available()) goto done;
      }
      Serial.printf("[tour] detail: %.1f fps\n", n * 1000.0f / (millis() - t0));
    }
    for (uint8_t s = 0; s <= 2; s++) {  // этап 2: тот же узор полосами, растянутый ×1/×2/×4
      char l1[16];
      snprintf(l1, sizeof(l1), "4 BANDS x%d", 1 << s);
      drawCaption(l1, "like detail, pixels x1/x2/x4");
      if (!waitOrInput(1200)) goto done;
      uint32_t t0 = millis(), n = 0;
      for (; millis() - t0 < 3000; n++) {
        feedFrame(s, n * 4);
        if (Serial.available()) goto done;
      }
      Serial.printf("[tour] bands x%d: %.1f fps\n", 1 << s, n * 1000.0f / (millis() - t0));
    }
  }
done:
  tft->setRotation(rot0);
  Serial.println("[tour] стоп");
}

// ---------- Программный анализатор шины ----------
// Шина на 5 кГц (200 мкс на байт), процессор опрашивает GPIO_IN: фронт WR при CS = 0 — байт, который примет
// панель. Две передачи DMA подряд (как куски заливки) — виден стык. Перед ними NOP: данные панель игнорирует.
// Опрос идёт и внутри ожиданий шины (setWaitHook). Логика PARLIO (сколько тактов и когда CS) от частоты не
// зависит; фронты на проводах так не проверить.

struct Sniff {
  static constexpr int MAXB = 2048;
  int8_t d[8];
  uint32_t wrM, csM, dcM, prev;
  uint8_t got[MAXB], dc[MAXB];
  int bursts, burstAt[16], n, wrIdle;

  void poll() {
    const uint32_t v = REG_READ(GPIO_IN_REG);
    if ((prev & csM) && !(v & csM) && bursts < 16) burstAt[bursts++] = n;
    if (!(prev & wrM) && (v & wrM)) {
      if (!(v & csM)) {
        uint8_t b = 0;
        for (int i = 0; i < 8; i++) b |= ((v >> d[i]) & 1) << i;
        if (n < MAXB) {
          got[n] = b;
          dc[n] = (v & dcM) ? 1 : 0;
        }
        n++;
      } else {
        wrIdle++;
      }
    }
    prev = v;
  }
  static void hook(void *ctx) { ((Sniff *)ctx)->poll(); }
};

static void runSniff() {
  static Sniff s;
  const int8_t D[8] = {PIN_LCD_D0, PIN_LCD_D1, PIN_LCD_D2, PIN_LCD_D3, PIN_LCD_D4, PIN_LCD_D5, PIN_LCD_D6, PIN_LCD_D7};
  memcpy(s.d, D, sizeof(D));
  for (int8_t p : D) PIN_INPUT_ENABLE(GPIO_PIN_MUX_REG[p]);  // выход остаётся, читаем уровень на пине
  PIN_INPUT_ENABLE(GPIO_PIN_MUX_REG[PIN_LCD_WR]);
  PIN_INPUT_ENABLE(GPIO_PIN_MUX_REG[PIN_LCD_CS]);
  PIN_INPUT_ENABLE(GPIO_PIN_MUX_REG[PIN_LCD_RS]);
  s.wrM = 1u << PIN_LCD_WR;
  s.csM = 1u << PIN_LCD_CS;
  s.dcM = 1u << PIN_LCD_RS;
  s.bursts = s.n = s.wrIdle = 0;

  static constexpr int LEN = 256;
  static uint8_t pat[2][LEN] __attribute__((aligned(4)));
  for (int i = 0; i < LEN; i++) {
    pat[0][i] = (uint8_t)i;
    pat[1][i] = (uint8_t)(0xA0 ^ i);
  }

  auto &bus = tft->bus();
  const uint32_t hz0 = tft->busClock();
  tft->setBusClock(5000);
  tft->startWrite();
  s.prev = REG_READ(GPIO_IN_REG);
  bus.setWaitHook(Sniff::hook, &s);
  bus.writeCommand(0x00, 8);                // NOP
  bus.writeBytes(pat[0], LEN, true, true);  // DC = 1, затем DMA
  bus.writeBytes(pat[1], LEN, true, true);  // вторая передача: стык как у кусков заливки
  bus.wait();
  const int64_t tEnd = esp_timer_get_time() + 3000;  // ещё 15 тактов — хвост
  while (esp_timer_get_time() < tEnd) s.poll();
  bus.setWaitHook(nullptr, nullptr);
  tft->endWrite();
  tft->setBusClock(hz0);

  // Сравниваются только данные (DC = 1): команда NOP в начале — отдельная пачка ногодрыгом
  int skip = 0;
  while (skip < s.n && skip < Sniff::MAXB && !s.dc[skip]) skip++;
  memmove(s.got, s.got + skip, Sniff::MAXB - skip);
  const int n = s.n - skip;
  Serial.printf("[sniff] команд %d, данных при CS=0: %d (ожидалось %d), пачек CS: %d, фронтов WR при CS=1: %d\n",
                skip, n, 2 * LEN, s.bursts, s.wrIdle);
  for (int i = 0; i < s.bursts; i++) Serial.printf("[sniff] пачка %d с байта %d\n", i, s.burstAt[i] - skip);
  int bad = -1;
  for (int i = 0; i < n && i < 2 * LEN; i++)
    if (s.got[i] != pat[i / LEN][i % LEN]) {
      bad = i;
      break;
    }
  if (bad < 0 && n == 2 * LEN) Serial.println("[sniff] поток совпал байт в байт");
  if (bad >= 0) Serial.printf("[sniff] первое расхождение — байт %d: %02x вместо %02x\n", bad, s.got[bad],
                              pat[bad / LEN][bad % LEN]);
  auto dump = [&](const char *name, int from) {
    Serial.printf("[sniff] %s, с %d:", name, from);
    for (int i = from; i < from + 12 && i < n && i < Sniff::MAXB; i++) Serial.printf(" %02x", s.got[i]);
    Serial.println();
  };
  dump("начало", 0);
  dump("стык 256", LEN - 6);
  dump("конец", n > 12 ? n - 12 : 0);
}

// Операции LovyanGFX на 5 кГц: поток с DC (C — команда). Мелочь идёт через кэш и ногодрыг, большие — DMA
static void sniffPrint(const Sniff &s, int from, int to) {
  Serial.print("[sniffg]");
  for (int i = from; i < to && i < Sniff::MAXB; i++) {
    if (!s.dc[i]) Serial.printf("\n[sniffg] C%02x", s.got[i]);
    else Serial.printf(" %02x", s.got[i]);
  }
  Serial.println();
}

static void runSniffGfx() {
  static Sniff s;
  const int8_t D[8] = {PIN_LCD_D0, PIN_LCD_D1, PIN_LCD_D2, PIN_LCD_D3, PIN_LCD_D4, PIN_LCD_D5, PIN_LCD_D6, PIN_LCD_D7};
  memcpy(s.d, D, sizeof(D));
  for (int8_t p : D) PIN_INPUT_ENABLE(GPIO_PIN_MUX_REG[p]);
  PIN_INPUT_ENABLE(GPIO_PIN_MUX_REG[PIN_LCD_WR]);
  PIN_INPUT_ENABLE(GPIO_PIN_MUX_REG[PIN_LCD_CS]);
  PIN_INPUT_ENABLE(GPIO_PIN_MUX_REG[PIN_LCD_RS]);
  s.wrM = 1u << PIN_LCD_WR;
  s.csM = 1u << PIN_LCD_CS;
  s.dcM = 1u << PIN_LCD_RS;
  s.bursts = s.n = s.wrIdle = 0;
  static const lgfx::swap565_t img[8] = {px(255, 0, 0), px(0, 255, 0), px(0, 0, 255), px(255, 255, 255),
                                         px(0, 0, 0),   px(255, 255, 0), px(0, 255, 255), px(255, 0, 255)};
  auto &bus = tft->bus();
  const uint32_t hz0 = tft->busClock();
  tft->setBusClock(5000);
  s.prev = REG_READ(GPIO_IN_REG);
  bus.setWaitHook(Sniff::hook, &s);
  int mark[4];
  mark[0] = s.n;
  tft->fillRect(1, 2, 3, 2, C_NAVY);  // 6 px 0x000F: ожидание 00 0f ×6
  mark[1] = s.n;
  tft->drawPixel(5, 6, C_MAGENTA);  // f8 1f
  mark[2] = s.n;
  tft->pushImage(8, 9, 4, 2, img);  // f8 00 07 e0 00 1f ff ff 00 00 ff e0 07 ff f8 1f
  mark[3] = s.n;
  const int64_t tEnd = esp_timer_get_time() + 3000;
  while (esp_timer_get_time() < tEnd) s.poll();
  bus.setWaitHook(nullptr, nullptr);
  tft->setBusClock(hz0);
  Serial.printf("[sniffg] rot=%d, байт %d, пачек CS %d, фронтов WR при CS=1: %d\n", tft->getRotation(), s.n,
                s.bursts, s.wrIdle);
  Serial.println("[sniffg] fillRect(1,2,3,2,0x000F):");
  sniffPrint(s, mark[0], mark[1]);
  Serial.println("[sniffg] drawPixel(5,6,0xF81F):");
  sniffPrint(s, mark[1], mark[2]);
  Serial.println("[sniffg] pushImage(8,9,4,2) R G B W K Y C M:");
  sniffPrint(s, mark[2], s.n);
}

// ---------- Этап 2: вывод кадра полосами (display/tft35_parlio.hpp) ----------
// Источник — как у JPEGDEC с JPEG_USES_DMA: куски до 64×16 слева направо, по очереди в две половины буфера.
// Кадр источника srcLen(W) × srcLen(H), растянутый в 2^s раз (s = 3 — в 1.5), занимает весь экран.

static constexpr int CH_W = 64, CH_H = 16;
static uint16_t s_chunk[2][CH_W * CH_H];

static constexpr uint8_t S15 = Tft35Parlio::SCALE_3_2;
static int srcLen(int n, uint8_t s) { return s == S15 ? n * 2 / 3 : n >> s; }  // 480×320 ×1.5 — из 320×213
static int toScreen(int x, uint8_t s) { return s == S15 ? x * 3 / 2 : x << s; }
static const char *scaleName(uint8_t s) {
  static const char *const n[] = {"x1", "x2", "x4", "x1.5"};
  return n[s & 3];
}

// src == nullptr: каждый кусок — узор detail (растянутый должен выглядеть как команда detail);
// иначе куски берутся из готовой полосы src шириной MAX_W — замер шины и CPU вывода без генерации
static void feedFrame(uint8_t s, uint32_t phase, const uint16_t *src) {
  const int sw = srcLen(W(), s), sh = srcLen(H(), s);
  tft->startWrite();
  Tft35Parlio::beginFrame(*tft, 0, 0, sw, sh, s);
  int half = 0;
  for (int sy = 0; sy < sh; sy += CH_H)
    for (int sx = 0; sx < sw; sx += CH_W, half ^= 1) {
      const int w = min(CH_W, sw - sx), h = min(CH_H, sh - sy);
      if (src) {
        Tft35Parlio::put(sx, sy, w, h, MAX_W, src + sx);
        continue;
      }
      uint16_t *c = s_chunk[half];
      for (int r = 0; r < h; r++)
        for (int x = 0; x < w; x++) c[r * w + x] = detailPx(toScreen(sx + x, s), toScreen(sy + r, s), phase).raw;
      Tft35Parlio::put(sx, sy, w, h, w, c);
    }
  Tft35Parlio::finish();
  tft->endWrite();
}

static void runPDetail(uint8_t s) {
  Tft35Parlio::resetStats();
  feedFrame(s, 0);
  const auto &st = Tft35Parlio::stats();
  Serial.printf("[pdetail] %s: источник %dx%d, полос %u, передач %u; должно выглядеть как detail\n", scaleName(s),
                srcLen(W(), s), srcLen(H(), s), (unsigned)st.strips, (unsigned)st.sends);
}

// Текст и тонкие линии, нарисованные в разрешении источника (спрайт), растянутые на весь экран: сравнить
// читаемость ×1.5 (источник 320×213) и ×2 (240×160) глазами
static void runPText(uint8_t s) {
  const int sw = srcLen(W(), s), sh = srcLen(H(), s);
  LGFX_Sprite sp(tft);
  sp.setColorDepth(16);  // RGB565 big-endian в памяти — как у JPEGDEC
  if (!sp.createSprite(sw, sh)) {
    Serial.printf("[ptext] нет памяти под спрайт %dx%d\n", sw, sh);
    return;
  }
  sp.fillScreen(C_WHITE);
  sp.setTextColor(C_BLACK);
  sp.setTextSize(1);
  static const char *const lines[] = {
      "static void put32(int sx, int w, int h) {",
      "  const int ox = outLen(sx, SCALE_3_2);",
      "  for (int r = 0; r < h; r += 2) {",
      "    expand32(a, px, w);  // a (a+b)/2 b",
      "The quick brown fox jumps over 0123456789",
      "il1| I/O mm WW #%@ {}[] ;:,. -+=*_~^`'\"",
  };
  int y = 2;
  for (const char *l : lines) {
    sp.setCursor(2, y);
    sp.print(l);
    y += 10;
  }
  sp.setTextColor(C_RED);
  sp.setCursor(2, y);
  sp.printf("%s  src %dx%d -> %dx%d", scaleName(s), sw, sh, W(), H());
  y += 14;
  for (int i = 0; i < 6; i++) sp.drawFastHLine(2, y + i * 3, sw / 2, C_BLACK);  // линии 1 px через 2
  for (int i = 0; i < 12; i++) sp.drawFastVLine(sw / 2 + 10 + i * 2, y, 16, C_BLUE);  // вертикальные через 1
  sp.drawCircle(sw - 30, y + 8, 18, C_BLACK);
  y += 24;
  for (int x = 0; x < sw; x++) sp.drawFastVLine(x, y, sh - y, sp.color565(x * 255 / sw, 128, 255 - x * 255 / sw));
  sp.setTextColor(C_WHITE);
  sp.setCursor(4, y + 4);
  sp.print("white text on gradient");

  const uint16_t *buf = (const uint16_t *)sp.getBuffer();
  Tft35Parlio::resetStats();
  tft->startWrite();
  Tft35Parlio::beginFrame(*tft, 0, 0, sw, sh, s);
  for (int sy = 0; sy < sh; sy += CH_H)
    for (int sx = 0; sx < sw; sx += CH_W)
      Tft35Parlio::put(sx, sy, min(CH_W, sw - sx), min(CH_H, sh - sy), sw, buf + sy * sw + sx);
  Tft35Parlio::finish();
  tft->endWrite();
  sp.deleteSprite();
  Serial.printf("[ptext] %s: источник %dx%d, CPU вывода %.2f мс\n", scaleName(s), sw, sh,
                Tft35Parlio::stats().cpuUs / 1e3);
}

// Критерий этапа 2: кадр ×1 — шина <= 16.6 мс на 20 МГц, CPU вывода < 3 мс
static void runPBench() {
  fillDetailBand(band[0], 56, CH_H, 0);  // источник — 16 строк градиента красного
  const uint16_t *src = (const uint16_t *)band[0];
  Serial.printf("[pbench] шина %.2f МГц; кадр — полосы источника (куски 64x16) на весь экран\n",
                tft->busClock() / 1e6);
  {  // нижняя граница CPU ×1: копия 300 КБ (memcpy из полосы в полосу)
    int64_t t = esp_timer_get_time();
    for (int i = 0; i < 10; i++) memcpy(Tft35Parlio::s_band[0], src, Tft35Parlio::BAND_BYTES);
    Serial.printf("[pbench] memcpy 300 КБ: %.2f мс\n", (esp_timer_get_time() - t) / 1e3f / 10 * 300.0f / 30.0f);
  }
  Serial.println("[pbench] scale | frame_ms fps | cpu_ms wait_ms | полос передач");
  for (uint8_t s : {(uint8_t)0, S15, (uint8_t)1, (uint8_t)2}) {
    const int iters = 20;
    Tft35Parlio::resetStats();
    const int64_t t0 = esp_timer_get_time();
    for (int i = 0; i < iters; i++) feedFrame(s, 0, src);
    const float us = (esp_timer_get_time() - t0) / (float)iters;
    const auto &st = Tft35Parlio::stats();
    Serial.printf("[pbench] %5s | %8.2f %5.1f | %6.2f %7.2f | %5u %7u\n", scaleName(s), us / 1e3, 1e6 / us,
                  st.cpuUs / 1e3 / iters, st.waitUs / 1e3 / iters, (unsigned)(st.strips / iters),
                  (unsigned)(st.sends / iters));
  }
}

// Анализатор на стык полос: кадр с известными пикселями, на шине — окно и затем строки экрана подряд
static uint16_t sniffSrc(int x, int y) { return (uint16_t)(x * 0x0123 + y * 0x1F05 + 0x3A5C); }

static void sniffArm(Sniff &s) {
  const int8_t D[8] = {PIN_LCD_D0, PIN_LCD_D1, PIN_LCD_D2, PIN_LCD_D3, PIN_LCD_D4, PIN_LCD_D5, PIN_LCD_D6, PIN_LCD_D7};
  memcpy(s.d, D, sizeof(D));
  for (int8_t p : D) PIN_INPUT_ENABLE(GPIO_PIN_MUX_REG[p]);
  PIN_INPUT_ENABLE(GPIO_PIN_MUX_REG[PIN_LCD_WR]);
  PIN_INPUT_ENABLE(GPIO_PIN_MUX_REG[PIN_LCD_CS]);
  PIN_INPUT_ENABLE(GPIO_PIN_MUX_REG[PIN_LCD_RS]);
  s.wrM = 1u << PIN_LCD_WR;
  s.csM = 1u << PIN_LCD_CS;
  s.dcM = 1u << PIN_LCD_RS;
  s.bursts = s.n = s.wrIdle = 0;
  s.prev = REG_READ(GPIO_IN_REG);
}

// Кадр sw×sh источника ×2^sc в (10, 20) кусками cw×chh. Возвращает true, если пиксели совпали байт в байт
static bool psniffCase(uint8_t sc, int sw, int sh, int cw, int chh) {
  static Sniff s;
  sniffArm(s);
  auto &bus = tft->bus();
  bus.setWaitHook(Sniff::hook, &s);
  Tft35Parlio::resetStats();
  tft->startWrite();
  Tft35Parlio::beginFrame(*tft, 10, 20, sw, sh, sc);
  int half = 0;
  for (int sy = 0; sy < sh; sy += chh)
    for (int sx = 0; sx < sw; sx += cw, half ^= 1) {
      const int w = min(cw, sw - sx), h = min(chh, sh - sy);
      uint16_t *c = s_chunk[half];
      for (int r = 0; r < h; r++)
        for (int x = 0; x < w; x++) c[r * w + x] = __builtin_bswap16(sniffSrc(sx + x, sy + r));  // big-endian
      Tft35Parlio::put(sx, sy, w, h, w, c);
      s.poll();
    }
  Tft35Parlio::finish();
  tft->endWrite();
  const int64_t tEnd = esp_timer_get_time() + 3000;
  while (esp_timer_get_time() < tEnd) s.poll();
  bus.setWaitHook(nullptr, nullptr);

  // Пиксели — от RAMWR до следующей команды (NOP, который LovyanGFX шлёт в endWrite)
  const int nb = s.n < Sniff::MAXB ? s.n : Sniff::MAXB;
  int px0 = 0, pxEnd = nb;
  while (px0 < nb && !(!s.dc[px0] && s.got[px0] == 0x2C)) px0++;
  px0++;
  for (int i = px0; i < nb; i++)
    if (!s.dc[i]) {
      pxEnd = i;
      break;
    }
  const int lw = Tft35Parlio::outLen(sw, sc), lh = Tft35Parlio::outLen(sh, sc), want = lw * lh * 2,
            n = pxEnd - px0;
  // Ожидание ×1.5 — независимо от put32: тройка экрана k*3+m из пары 2k, 2k+1 (m = 1 — среднее), хвост — 2k
  auto be = [&](int x, int y) { return __builtin_bswap16(sniffSrc(x, y)); };
  auto row15 = [&](int X, int y) -> uint16_t {
    const int k = X / 3, m = X % 3;
    if (2 * k + 1 >= sw || m == 0) return be(2 * k, y);
    return m == 2 ? be(2 * k + 1, y) : Tft35Parlio::avg565(be(2 * k, y), be(2 * k + 1, y));
  };
  auto px15 = [&](int X, int Y) -> uint16_t {
    const int k = Y / 3, m = Y % 3;
    if (2 * k + 1 >= sh || m == 0) return __builtin_bswap16(row15(X, 2 * k));
    return __builtin_bswap16(m == 2 ? row15(X, 2 * k + 1) : Tft35Parlio::avg565(row15(X, 2 * k), row15(X, 2 * k + 1)));
  };
  int bad = -1;
  for (int i = 0; i < n && i < want && px0 + i < Sniff::MAXB; i++) {
    const int p = i / 2, x = p % lw, y = p / lw;
    const uint16_t v = sc == S15 ? px15(x, y) : sniffSrc(x >> sc, y >> sc);
    if (s.got[px0 + i] != (uint8_t)((i & 1) ? v : v >> 8)) {
      bad = i;
      break;
    }
  }
  const auto &st = Tft35Parlio::stats();
  Serial.printf("[psniff] %s %dx%d кусками %dx%d -> %dx%d: полос %u, передач %u, пачек CS %d, фронтов WR при "
                "CS=1: %d; пикселей %d Б из %d\n",
                scaleName(sc), sw, sh, cw, chh, lw, lh, (unsigned)st.strips, (unsigned)st.sends, s.bursts, s.wrIdle, n,
                want);
  sniffPrint(s, 0, px0 + 8);
  if (bad >= 0) {
    const int p = bad / 2;
    Serial.printf("[psniff] расхождение с байта %d (x=%d y=%d):", bad, p % lw, p / lw);
    for (int i = bad; i < bad + 8 && i < n; i++) Serial.printf(" %02x", s.got[px0 + i]);
    Serial.println();
  }
  const bool ok = bad < 0 && n == want;
  Serial.printf("[psniff] %s\n", ok ? "совпало байт в байт" : "НЕ совпало");
  return ok;
}

static void runPSniff() {
  const uint32_t hz0 = tft->busClock();
  tft->setBusClock(5000);
  int ok = 0;
  ok += psniffCase(0, 40, 6, 16, 3);   // полоса 240 Б — через кэш шины; последний кусок 8 px
  ok += psniffCase(1, 24, 4, 8, 2);    // ×2: полосы по 384 Б — DMA без копии
  ok += psniffCase(2, 4, 10, 4, 10);   // ×4: 40 строк — два буфера (1024 + 256 Б)
  // ×1.5: 23×7 -> 35×11 — нечётные ширина (последний кусок 7 px -> хвост ×2) и высота (последняя строка ×2),
  // строка экрана нечётной длины (пиксели не выровнены на 4: путь по одному)
  ok += psniffCase(S15, 23, 7, 8, 4);
  // ×1.5: 16×4 -> 24×6 — всё выровнено, средние строки словами по два пикселя
  ok += psniffCase(S15, 16, 4, 8, 4);
  tft->setBusClock(hz0);
  Serial.printf("[psniff] итог %d/5\n", ok);
}

// ---------- Команды ----------

// Сила выхода линий шины (данные, WR, RS, CS): слабее — мягче фронты и меньше звона на проводах
static uint8_t s_drive = GPIO_DRIVE_CAP_0;  // как в Bus_ParlioC6::config_t::drive
static void setDrive(int cap) {
  s_drive = (uint8_t)constrain(cap, 0, 3);
  static const int8_t pins[] = {PIN_LCD_D0, PIN_LCD_D1, PIN_LCD_D2, PIN_LCD_D3, PIN_LCD_D4, PIN_LCD_D5,
                                PIN_LCD_D6, PIN_LCD_D7, PIN_LCD_WR, PIN_LCD_RS, PIN_LCD_CS};
  for (int8_t p : pins) gpio_set_drive_capability((gpio_num_t)p, (gpio_drive_cap_t)s_drive);
}

static void printInfo() {
  Serial.printf("[info] ili9486 rot=%d %dx%d bus=%.2f МГц drv=%u inv=%d rgb=%d CPU %u МГц heap=%u (largest %u)\n",
                tft->getRotation(), W(), H(), tft->busClock() / 1e6, s_drive, prefs.getBool("inv", false),
                tft->rgbOrder(), (unsigned)getCpuFrequencyMhz(), (unsigned)ESP.getFreeHeap(),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
}

static void handle(String line) {
  line.trim();
  if (!line.length()) return;
  int sp = line.indexOf(' ');
  String cmd = sp < 0 ? line : line.substring(0, sp);
  String arg = sp < 0 ? "" : line.substring(sp + 1);
  arg.trim();

  if (cmd == "info") printInfo();
  else if (cmd == "bars") drawBars();
  else if (cmd == "frame") drawFrame();
  else if (cmd == "detail") { pushDetail(0); Serial.println("[detail] шахматка 1px, градиенты R/G/B/серый, клетка"); }
  else if (cmd == "rot") { tft->setRotation(arg.toInt() & 3); prefs.putUChar("rot", tft->getRotation()); drawFrame(); }
  else if (cmd == "inv") {
    bool on = arg.toInt() != 0;
    tft->invertDisplay(on);
    prefs.putBool("inv", on);
    Serial.printf("[inv] %d\n", on);
  } else if (cmd == "rgb") {
    tft->setRgbOrder(arg.toInt() != 0);
    prefs.putBool("rgb", tft->rgbOrder());
    drawBars();
    Serial.printf("[rgb] rgb_order=%d\n", tft->rgbOrder());
  } else if (cmd == "clk") {
    s_busHz = Bus_ParlioC6::realHz((uint32_t)(arg.toFloat() * 1e6f + 0.5f));
    tft->setBusClock(s_busHz);
    prefs.putUInt("clk", s_busHz);
    Serial.printf("[clk] %.2f МГц, сохранено (240 МГц / целый делитель: 30, 24, 20 …)\n", tft->busClock() / 1e6);
  } else if (cmd == "bench") runBench();
  else if (cmd == "drv") {
    setDrive(arg.toInt());
    prefs.putUChar("drv", s_drive);
    Serial.printf("[drv] сила выхода шины %u (0 — слабее, 3 — сильнее; по умолчанию 0), сохранено\n", s_drive);
  } else if (cmd == "anim") runAnim(arg.length() ? arg.toInt() : 100);
  else if (cmd == "tour") runTour();
  else if (cmd == "sniff") runSniff();
  else if (cmd == "sniffg") runSniffGfx();
  else if (cmd == "pdetail") runPDetail(arg == "1.5" ? S15 : (uint8_t)constrain(arg.toInt(), 0, 2));
  else if (cmd == "ptext") runPText(arg == "1.5" ? S15 : (uint8_t)constrain(arg.toInt(), 0, 2));
  else if (cmd == "pbench") runPBench();
  else if (cmd == "psniff") runPSniff();
  else if (cmd == "bbh") {
    tft->bus().setBitbangHold(arg.toInt());
    prefs.putUInt("bbh", arg.toInt());
    tft->setRotation(tft->getRotation());  // MADCTL заново — ногодрыгом с новой паузой
    drawFrame();
    Serial.printf("[bbh] пауза ногодрыга %u записей (~%u нс до фронта WR), сохранено\n", (unsigned)arg.toInt(),
                  (unsigned)(arg.toInt() + 1) * 25);
  }
  else if (cmd == "reboot") ESP.restart();
  else
    Serial.println("cmd: info | bars | frame | detail | rot N | inv 0|1 | rgb 0|1 | clk MHz | bench | drv 0..3 | "
                   "anim N | tour | sniff | sniffg | bbh N | pdetail 0..2|1.5 | ptext 0..2|1.5 | pbench | psniff | reboot");
}

void setup() {
  Serial.begin(115200);
  delay(300);
  prefs.begin("tft35c6", false);
  tft = new LGFX_TFT35_C6(prefs.getBool("rgb", false));
  s_busHz = prefs.getUInt("clk", TFT35_BUS_HZ);
  tft->setBusClock(s_busHz);
  tft->bus().setBitbangHold(prefs.getUInt("bbh", 8));
  Serial.printf("\n=== TFT35C6TEST ili9486 PARLIO bus=%.2fMHz ===\n", tft->busClock() / 1e6);

  for (auto &b : band) {
    b = (lgfx::swap565_t *)heap_caps_malloc(MAX_W * BAND_ROWS * sizeof(lgfx::swap565_t), MALLOC_CAP_DMA);
    if (!b) {
      Serial.println("[err] нет памяти под полосу кадра");
      return;
    }
  }
  if (!tft->init()) {
    Serial.println("[err] tft.init() failed (PARLIO не создан?)");
    return;
  }
  if (!Tft35Parlio::begin(*tft)) {
    Serial.println("[err] нет памяти под полосы вывода (tft35_parlio)");
    return;
  }
  tft->invertDisplay(prefs.getBool("inv", false));
  tft->setRotation(prefs.getUChar("rot", 1));  // 1 — альбомная 480×320
  setDrive(prefs.getUChar("drv", GPIO_DRIVE_CAP_0));
  printInfo();

  drawBars();
  delay(1500);
  runAnim(30);
  Serial.println("[ready] команды: help; без ввода — визуальный тур по кругу");
  runTour();
}

void loop() {
  static String line;
  if (!band[1] || !tft) return;
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\n') { handle(line); line = ""; }
    else if (c != '\r') line += c;
  }
}
