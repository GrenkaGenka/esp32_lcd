// ============================================================
// Тест 3.5" 320×480 (8 бит 8080) на ESP32-WROOM-32 DevKit — подключение см. docs/tft35_esp32.md
// Логи и команды — Serial (UART0 / CP2102, тот же порт, что и для прошивки), 115200
// Команды: help | info | bars | frame | detail | rot <0..3> | inv <0|1> | rgb <0|1>
//          panel <ili9486|ili9488|st7796|hx8357d|ili9481> | clk <МГц> | bench | anim <кадров> | tour
// panel/inv/rgb/rot сохраняются в NVS; panel перезапускает плату (контроллер выбирается при старте).
// После старта — визуальный тур по кругу до любого ввода.
// ============================================================

#include <Arduino.h>
#include <Preferences.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>

#include "display/lgfx_tft35.hpp"

static LGFX_TFT35 *tft = nullptr;
static Preferences prefs;

// Полный кадр 480×320×2 = 300 КБ в RAM без PSRAM не помещается — кадр рисуется полосами
static constexpr int BAND_ROWS = 32;
static constexpr int MAX_W = 480;
static lgfx::swap565_t *band = nullptr;

// Цвета строго uint16_t RGB565: целые/uint32_t LovyanGFX может трактовать как RGB888
static constexpr uint16_t C_BLACK = 0x0000, C_WHITE = 0xFFFF, C_RED = 0xF800, C_GREEN = 0x07E0,
                          C_BLUE = 0x001F, C_CYAN = 0x07FF, C_MAGENTA = 0xF81F, C_YELLOW = 0xFFE0,
                          C_NAVY = 0x000F;

static int W() { return tft->width(); }
static int H() { return tft->height(); }

static inline lgfx::swap565_t px(uint8_t r, uint8_t g, uint8_t b) { return lgfx::swap565_t(r, g, b); }

// ---------- Кадр «деталь» полосами ----------

// Шахматка 1 px, градиенты R/G/B/серый, клетка, бегущая полоса (phase)
static void fillDetailBand(int y0, int rows, uint32_t phase) {
  const int w = W(), h = H();
  for (int r = 0; r < rows; r++) {
    const int y = y0 + r;
    const int bandNo = y * 6 / h;
    for (int x = 0; x < w; x++) {
      lgfx::swap565_t c;
      uint8_t v = (uint8_t)((x * 255) / (w - 1));
      switch (bandNo) {
        case 0: c = ((x ^ y) & 1) ? px(255, 255, 255) : px(0, 0, 0); break;
        case 1: c = px(v, 0, 0); break;
        case 2: c = px(0, v, 0); break;
        case 3: c = px(0, 0, v); break;
        case 4: c = px(v, v, v); break;
        default: c = ((x / 8 + y / 8) & 1) ? px(255, 128, 0) : px(0, 64, 255); break;
      }
      if (((x + (int)phase) % w) < 4) c = px(255, 255, 0);
      band[r * w + x] = c;
    }
  }
}

static void pushDetail(uint32_t phase) {
  tft->startWrite();
  for (int y = 0; y < H(); y += BAND_ROWS) {
    int rows = min(BAND_ROWS, H() - y);
    fillDetailBand(y, rows, phase);
    tft->pushImage(0, y, W(), rows, band);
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
  tft->printf("%s %.1f MHz", tft->kindName(), tft->busClock() / 1e6);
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

// I2S в режиме LCD: 80 МГц / делитель — 20, 16, 13.3, 10, 8 МГц
static void runBench() {
  static const uint32_t freqs[] = {8000000, 10000000, 13333333, 16000000, 20000000};
  const uint32_t bytes = (uint32_t)W() * H() * 2;
  Serial.printf("[bench] кадр %dx%d = %u Б; fill — заливка цветом, image — кадр полосами из RAM\n", W(), H(),
                (unsigned)bytes);
  Serial.println("[bench] bus_MHz | fill_ms | fill_fps | image_ms | image_fps | image_MB/s");
  for (uint32_t f : freqs) {
    tft->setBusClock(f);
    const int iters = 10;
    int64_t t0 = esp_timer_get_time();
    for (int i = 0; i < iters; i++) tft->fillScreen((i & 1) ? C_BLUE : C_RED);
    float fill_us = (esp_timer_get_time() - t0) / (float)iters;
    // полосы заполняем один раз — меряется только вывод
    fillDetailBand(0, BAND_ROWS, 0);
    t0 = esp_timer_get_time();
    for (int i = 0; i < iters; i++) {
      tft->startWrite();
      for (int y = 0; y < H(); y += BAND_ROWS) tft->pushImage(0, y, W(), min(BAND_ROWS, H() - y), band);
      tft->endWrite();
    }
    float img_us = (esp_timer_get_time() - t0) / (float)iters;
    Serial.printf("[bench] %7.2f | %7.1f | %8.1f | %8.1f | %9.1f | %10.2f\n", f / 1e6, fill_us / 1e3,
                  1e6 / fill_us, img_us / 1e3, 1e6 / img_us, bytes / img_us);
  }
  tft->setBusClock(TFT35_BUS_HZ);
  Serial.printf("[bench] done, частота возвращена на %.2f МГц\n", TFT35_BUS_HZ / 1e6);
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

// Визуальный тур по кругу до любого ввода: цвета -> 4 поворота -> анимация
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
      uint32_t t0 = millis();
      for (uint32_t i = 0; millis() - t0 < 5000; i++) {
        pushDetail(i * 4);
        if (Serial.available()) goto done;
      }
    }
  }
done:
  tft->setRotation(rot0);
  Serial.println("[tour] стоп");
}

// ---------- Команды ----------

static void printInfo() {
  Serial.printf("[info] panel=%s rot=%d %dx%d bus=%.2f МГц inv=%d rgb=%d heap=%u (largest %u)\n", tft->kindName(),
                tft->getRotation(), W(), H(), tft->busClock() / 1e6, prefs.getBool("inv", false), tft->rgbOrder(),
                (unsigned)ESP.getFreeHeap(), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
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
  } else if (cmd == "panel") {
    for (int i = 0; i < (int)Tft35Panel::COUNT; i++) {
      if (arg.equalsIgnoreCase(TFT35_PANEL_NAMES[i])) {
        prefs.putUChar("panel", i);
        Serial.printf("[panel] %s сохранён, перезапуск\n", TFT35_PANEL_NAMES[i]);
        Serial.flush();
        ESP.restart();
      }
    }
    Serial.println("[panel] варианты: ili9486 ili9488 st7796 hx8357d ili9481");
  } else if (cmd == "clk") {
    tft->setBusClock((uint32_t)(arg.toFloat() * 1e6f));
    Serial.printf("[clk] %.2f МГц (I2S: 80 МГц / целый делитель, максимум 20)\n", tft->busClock() / 1e6);
  } else if (cmd == "bench") runBench();
  else if (cmd == "anim") runAnim(arg.length() ? arg.toInt() : 100);
  else if (cmd == "tour") runTour();
  else
    Serial.println("cmd: info | bars | frame | detail | rot N | inv 0|1 | rgb 0|1 | "
                   "panel ili9486|ili9488|st7796|hx8357d|ili9481 | clk MHz | bench | anim N | tour");
}

void setup() {
  Serial.begin(115200);
  delay(300);
  prefs.begin("tft35", false);
  uint8_t kind = prefs.getUChar("panel", (uint8_t)Tft35Panel::ILI9486);
  if (kind >= (uint8_t)Tft35Panel::COUNT) kind = (uint8_t)Tft35Panel::ILI9486;
  tft = new LGFX_TFT35((Tft35Panel)kind, prefs.getBool("rgb", false));
  Serial.printf("\n=== TFT35TEST panel=%s bus=%.2fMHz ===\n", tft->kindName(), TFT35_BUS_HZ / 1e6);

  band = (lgfx::swap565_t *)heap_caps_malloc(MAX_W * BAND_ROWS * sizeof(lgfx::swap565_t), MALLOC_CAP_DMA);
  if (!band) {
    Serial.println("[err] нет памяти под полосу кадра");
    return;
  }
  if (!tft->init()) {
    Serial.println("[err] tft.init() failed");
    return;
  }
  tft->invertDisplay(prefs.getBool("inv", false));
  tft->setRotation(prefs.getUChar("rot", 1));  // 1 — альбомная 480×320
  printInfo();

  drawBars();
  delay(1500);
  runBench();
  runAnim(60);
  Serial.println("[ready] команды: help; без ввода — визуальный тур по кругу");
  runTour();
}

void loop() {
  static String line;
  if (!band || !tft) return;
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\n') { handle(line); line = ""; }
    else if (c != '\r') line += c;
  }
}
