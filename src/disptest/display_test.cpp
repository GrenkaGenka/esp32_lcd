// ============================================================
// Фаза 1 — дисплей на DMA (LovyanGFX), тест-паттерны и бенчмарк SPI
// Логи и команды — Serial, 115200 — USB CDC (ARDUINO_USB_CDC_ON_BOOT=1), тот же COM-порт, что и прошивка
// Команды: help | bars | frame | detail | rot <0..3> | inv <0|1> | rgb <0|1>
//          spi <МГц> | bench | anim <кадров> | tour | gram | restore
// После старта: bars -> bench -> anim -> визуальный тур по кругу (до любого ввода)
// gram — разметка всей GRAM 240×320 для калибровки offset нового модуля
// ============================================================

#include <Arduino.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>

#include "display/lgfx_st7789.hpp"

static LGFX_ST7789 tft;
static constexpr uint16_t GRAM_MAX_W = ST7789_MAX_W, GRAM_MAX_H = ST7789_MAX_H;

// Кадровый буфер в DMA-памяти, байты уже в порядке панели (RGB565 big-endian)
static lgfx::swap565_t *fb = nullptr;
static constexpr size_t FB_PIXELS = DISPLAY_PROFILE.width * DISPLAY_PROFILE.height;

// Цвета строго uint16_t RGB565: целые/uint32_t LovyanGFX может трактовать как RGB888
static constexpr uint16_t C_BLACK = 0x0000, C_WHITE = 0xFFFF, C_RED = 0xF800, C_GREEN = 0x07E0,
                          C_BLUE = 0x001F, C_CYAN = 0x07FF, C_MAGENTA = 0xF81F, C_YELLOW = 0xFFE0,
                          C_NAVY = 0x000F;

static int W() { return tft.width(); }
static int H() { return tft.height(); }

static inline lgfx::swap565_t px(uint8_t r, uint8_t g, uint8_t b) {
  return lgfx::swap565_t(r, g, b);
}

// ---------- Генераторы кадров в fb ----------

// Мелкая деталь: шахматка 1 px, градиенты R/G/B/серый, бегущая полоса (phase)
static void fillDetail(uint32_t phase) {
  const int w = W(), h = H();
  for (int y = 0; y < h; y++) {
    for (int x = 0; x < w; x++) {
      lgfx::swap565_t c;
      int band = y * 6 / h;
      uint8_t v = (uint8_t)((x * 255) / (w - 1));
      switch (band) {
        case 0: c = ((x ^ y) & 1) ? px(255, 255, 255) : px(0, 0, 0); break;
        case 1: c = px(v, 0, 0); break;
        case 2: c = px(0, v, 0); break;
        case 3: c = px(0, 0, v); break;
        case 4: c = px(v, v, v); break;
        default: c = ((x / 4 + y / 4) & 1) ? px(255, 128, 0) : px(0, 64, 255); break;
      }
      // бегущая вертикальная полоса — видно разрывы/тиринг
      if (((x + (int)phase) % w) < 3) c = px(255, 255, 0);
      fb[y * w + x] = c;
    }
  }
}

static void pushFb() {
  tft.startWrite();
  tft.pushImageDMA(0, 0, W(), H(), fb);
  tft.endWrite();  // ждёт окончания DMA
}

// ---------- Тест-паттерны (рисуются напрямую) ----------

static void drawBars() {
  // uint16_t обязательно: uint32_t LovyanGFX трактует как RGB888, а TFT_* — это RGB565
  struct Bar { uint16_t c; const char *n; };
  static const Bar bars[] = {
      {C_RED, "R"}, {C_GREEN, "G"}, {C_BLUE, "B"}, {C_WHITE, "W"},
      {C_CYAN, "C"}, {C_MAGENTA, "M"}, {C_YELLOW, "Y"}, {C_BLACK, "K"},
  };
  const int n = sizeof(bars) / sizeof(bars[0]);
  tft.startWrite();
  for (int i = 0; i < n; i++) {
    int x0 = i * W() / n, x1 = (i + 1) * W() / n;
    tft.fillRect(x0, 0, x1 - x0, H(), bars[i].c);
    tft.setTextColor(bars[i].c == C_WHITE || bars[i].c == C_YELLOW ||
                             bars[i].c == C_CYAN
                         ? C_BLACK
                         : C_WHITE);
    tft.setCursor(x0 + 2, H() / 2 - 4);
    tft.print(bars[i].n);
  }
  tft.endWrite();
  Serial.println("[bars] слева направо: R G B W C M Y K");
}

// Рамка 1 px по краю + угловые метки: проверка offset_x/y и поворотов
static void drawFrame() {
  tft.startWrite();
  tft.fillScreen(C_BLACK);
  tft.drawRect(0, 0, W(), H(), C_WHITE);
  tft.fillRect(1, 1, 6, 6, C_RED);              // левый верх — красный
  tft.fillRect(W() - 7, 1, 6, 6, C_GREEN);      // правый верх — зелёный
  tft.fillRect(1, H() - 7, 6, 6, C_BLUE);       // левый низ — синий
  tft.fillRect(W() - 7, H() - 7, 6, 6, C_YELLOW);  // правый низ — жёлтый
  tft.setTextColor(C_WHITE);
  tft.setCursor(10, H() / 2 - 12);
  tft.printf("rot=%d %dx%d", tft.getRotation(), W(), H());
  tft.setCursor(10, H() / 2);
  tft.print(DISPLAY_PROFILE.name);
  tft.endWrite();
  Serial.printf("[frame] rot=%d %dx%d: белая рамка 1px должна быть видна со всех 4 сторон; "
                "углы: ЛВ=красный ПВ=зелёный ЛН=синий ПН=жёлтый\n",
                tft.getRotation(), W(), H());
}

// ---------- Бенчмарк ----------

struct BenchResult {
  uint32_t hz;
  float issue_us;    // время CPU до возврата из pushImageDMA
  float dma_us;      // полное время передачи кадра (DMA)
  float block_us;    // блокирующий pushImage того же кадра
  float cpu_free;    // доля времени DMA, когда CPU свободен
};

static BenchResult benchAt(uint32_t hz, int iters) {
  tft.setSpiClock(hz);
  fillDetail(0);
  pushFb();  // прогрев: применить частоту, первый кадр

  int64_t issue = 0, total = 0, block = 0, busyLoops = 0, busyTime = 0;
  for (int i = 0; i < iters; i++) {
    tft.startWrite();
    int64_t t0 = esp_timer_get_time();
    tft.pushImageDMA(0, 0, W(), H(), fb);
    int64_t t1 = esp_timer_get_time();
    while (tft.dmaBusy()) busyLoops++;
    int64_t t2 = esp_timer_get_time();
    tft.endWrite();
    issue += t1 - t0;
    total += t2 - t0;
    busyTime += t2 - t1;
  }
  for (int i = 0; i < iters; i++) {
    tft.startWrite();
    int64_t t0 = esp_timer_get_time();
    tft.pushImage(0, 0, W(), H(), fb);
    tft.endWrite();
    block += esp_timer_get_time() - t0;
  }
  (void)busyLoops;
  BenchResult r;
  r.hz = hz;
  r.issue_us = (float)issue / iters;
  r.dma_us = (float)total / iters;
  r.block_us = (float)block / iters;
  r.cpu_free = total ? (float)busyTime / (float)total : 0;
  return r;
}

static void runBench() {
  static const uint32_t freqs[] = {10000000, 20000000, 27000000, 40000000, 80000000};
  const uint32_t frameBits = (uint32_t)W() * H() * 16;
  Serial.printf("[bench] кадр %dx%d = %u Б, 20 итераций на частоту\n", W(), H(),
                (unsigned)(W() * H() * 2));
  Serial.println("[bench] req_MHz | dma_us | issue_us | cpu_free | eff_Mbit | max_fps | block_us");
  for (uint32_t f : freqs) {
    BenchResult r = benchAt(f, 20);
    Serial.printf("[bench] %7.2f | %6.0f | %8.0f | %7.0f%% | %8.2f | %7.1f | %8.0f\n",
                  f / 1e6, r.dma_us, r.issue_us, r.cpu_free * 100, frameBits / r.dma_us,
                  1e6 / r.dma_us, r.block_us);
  }
  tft.setSpiClock(DISPLAY_PROFILE.spi_hz);
  Serial.printf("[bench] done, частота возвращена на %.2f МГц\n", DISPLAY_PROFILE.spi_hz / 1e6);
}

// Анимация через DMA: реальный fps «генерация + вывод»
static void runAnim(int frames) {
  int64_t t0 = esp_timer_get_time();
  for (int i = 0; i < frames; i++) {
    fillDetail(i * 2);
    pushFb();
  }
  float sec = (esp_timer_get_time() - t0) / 1e6f;
  Serial.printf("[anim] %d кадров за %.2f с = %.1f fps @ %.2f МГц\n", frames, sec, frames / sec,
                tft.spiClock() / 1e6);
}

// Разметка всей GRAM (240×320; rotation 0, offset 0): у каждого края линии 1 px на отступах
// 0..4 — красная, зелёная, синяя, жёлтая, белая. Самая внешняя видимая линия на стороне
// = сколько пикселей GRAM спрятано за краем стекла с этой стороны.
static void drawGram() {
  static const uint16_t ring[] = {C_RED, C_GREEN, C_BLUE, C_YELLOW, C_WHITE};
  tft.setRotation(0);
  tft.setGeometry(GRAM_MAX_W, GRAM_MAX_H, GRAM_MAX_W, GRAM_MAX_H, 0, 0);
  const int w = W(), h = H();
  tft.startWrite();
  tft.fillScreen(C_BLACK);
  for (int d = 0; d < 5; d++) {
    tft.drawFastHLine(0, d, w, ring[d]);          // верх
    tft.drawFastHLine(0, h - 1 - d, w, ring[d]);  // низ
    tft.drawFastVLine(d, 0, h, ring[d]);          // лево
    tft.drawFastVLine(w - 1 - d, 0, h, ring[d]);  // право
  }
  tft.setTextColor(C_WHITE);
  tft.setTextSize(1);
  tft.setCursor(w / 2 - 9, 10);
  tft.print("TOP");
  tft.setCursor(20, h / 2 - 8);
  tft.printf("GRAM %dx%d", w, h);
  tft.setCursor(20, h / 2 + 4);
  tft.print("R G B Y W = 0..4");
  tft.endWrite();
  Serial.printf("[gram] разметка GRAM %dx%d в rot 0: внешняя видимая линия на каждой стороне "
                "(R=0 G=1 B=2 Y=3 W=4) = сколько px скрыто. 'restore' — вернуть профиль\n", w, h);
}

// Экран-подпись перед шагом тура (шрифт только латиница)
static void drawCaption(const char *l1, const char *l2) {
  tft.startWrite();
  tft.fillScreen(C_NAVY);
  tft.setTextColor(C_WHITE);
  tft.setTextSize(2);
  tft.setCursor(6, H() / 2 - 18);
  tft.print(l1);
  tft.setTextSize(1);
  tft.setCursor(6, H() / 2 + 6);
  tft.print(l2);
  tft.endWrite();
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

// Визуальный тур по кругу до любого ввода: цвета -> 4 поворота -> деталь на 27/40/80 МГц
static void runTour() {
  static const uint32_t freqs[] = {DISPLAY_PROFILE.spi_hz};
  const uint8_t rot0 = tft.getRotation();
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
      drawCaption(l1, "frame 1px all 4 sides");
      if (!waitOrInput(1200)) goto done;
      tft.setRotation(r);
      drawFrame();
      if (!waitOrInput(3500)) goto done;
    }
    tft.setRotation(rot0);
    for (uint32_t f : freqs) {
      char l1[16];
      snprintf(l1, sizeof(l1), "3 SPI %u", (unsigned)(f / 1000000));
      drawCaption(l1, "MHz: look for noise");
      if (!waitOrInput(1500)) goto done;
      tft.setSpiClock(f);
      uint32_t t0 = millis();
      for (uint32_t i = 0; millis() - t0 < 5000; i++) {
        fillDetail(i * 2);
        pushFb();
        if (Serial.available()) goto done;
      }
      tft.setSpiClock(DISPLAY_PROFILE.spi_hz);
    }
  }
done:
  tft.setSpiClock(DISPLAY_PROFILE.spi_hz);
  tft.setRotation(rot0);
  tft.setTextSize(1);
  Serial.println("[tour] стоп");
}

// ---------- Команды ----------

static void handle(String line) {
  line.trim();
  if (!line.length()) return;
  int sp = line.indexOf(' ');
  String cmd = sp < 0 ? line : line.substring(0, sp);
  String arg = sp < 0 ? "" : line.substring(sp + 1);

  if (cmd == "bars") drawBars();
  else if (cmd == "frame") drawFrame();
  else if (cmd == "detail") { fillDetail(0); pushFb(); Serial.println("[detail] шахматка 1px, градиенты R/G/B/серый, клетка"); }
  else if (cmd == "rot") { tft.setRotation(arg.toInt() & 3); drawFrame(); }
  else if (cmd == "inv") { tft.invertDisplay(arg.toInt() != 0); Serial.printf("[inv] %d\n", arg.toInt() != 0); }
  else if (cmd == "rgb") { tft.setRgbOrder(arg.toInt() != 0); drawBars(); Serial.printf("[rgb] rgb_order=%d\n", tft.rgbOrder()); }
  else if (cmd == "spi") { tft.setSpiClock((uint32_t)(arg.toFloat() * 1e6f)); Serial.printf("[spi] %.2f МГц\n", tft.spiClock() / 1e6); }
  else if (cmd == "mode") {
    tft.setSpiMode(arg.toInt() & 3);
    bool ok = tft.init();
    tft.setRotation(DISPLAY_PROFILE.rotation);
    Serial.printf("[mode] SPI mode %d, init %s\n", arg.toInt() & 3, ok ? "ok" : "FAIL");
    drawBars();
  }
  else if (cmd == "pins") {
    // Проверка проводки мультиметром/светодиодом: по очереди каждый пин 3 с HIGH (3.3 В), затем 1 с LOW
    static const struct { int pin; const char *name; } list[] = {
        {PIN_TFT_SCK, "SCL"}, {PIN_TFT_MOSI, "SDA"}, {PIN_TFT_DC, "DC"}, {PIN_TFT_RST, "RES"}};
    tft.releaseBus();
    for (auto &p : list) {
      pinMode(p.pin, OUTPUT);
      digitalWrite(p.pin, HIGH);
      Serial.printf("[pins] %s (GPIO%d): HIGH 3 с\n", p.name, p.pin);
      delay(3000);
      digitalWrite(p.pin, LOW);
      delay(1000);
    }
    bool ok = tft.init();
    tft.setRotation(DISPLAY_PROFILE.rotation);
    Serial.printf("[pins] готово, init %s\n", ok ? "ok" : "FAIL");
    drawBars();
  }
  else if (cmd == "bench") runBench();
  else if (cmd == "anim") runAnim(arg.length() ? arg.toInt() : 200);
  else if (cmd == "tour") runTour();
  else if (cmd == "gram") drawGram();
  else if (cmd == "restore") { tft.restoreGeometry(); tft.setRotation(DISPLAY_PROFILE.rotation); drawFrame(); }
  else Serial.println("cmd: bars | mode N | pins | frame | detail | rot N | inv 0|1 | rgb 0|1 | spi MHz | bench | anim N | tour | gram | restore");
}

void setup() {
  Serial.begin(115200);
#if ARDUINO_USB_CDC_ON_BOOT
  // Serial — USB CDC (C3 SuperMini): без терминала на стороне ПК вывод теряется, ждём его до 5 с
  for (uint32_t t0 = millis(); !Serial && millis() - t0 < 5000;) delay(10);
#endif
  delay(300);
  Serial.printf("\n=== DISPTEST profile=%s %ux%u spi=%.2fMHz ===\n", DISPLAY_PROFILE.name,
                DISPLAY_PROFILE.width, DISPLAY_PROFILE.height, DISPLAY_PROFILE.spi_hz / 1e6);

  fb = (lgfx::swap565_t *)heap_caps_malloc(FB_PIXELS * sizeof(lgfx::swap565_t), MALLOC_CAP_DMA);
  if (!fb) {
    Serial.println("[err] нет памяти под framebuffer");
    return;
  }

  if (!tft.init()) {
    Serial.println("[err] tft.init() failed");
    return;
  }
  tft.setRotation(DISPLAY_PROFILE.rotation);
  Serial.printf("[init] ok, rot=%d %dx%d, fb=%u Б, heap=%u\n", tft.getRotation(), W(), H(),
                (unsigned)(FB_PIXELS * 2), (unsigned)ESP.getFreeHeap());

  drawBars();
  delay(1500);
  runBench();
  runAnim(200);
  Serial.println("[ready] команды: help; без ввода — визуальный тур по кругу");
  runTour();
}

void loop() {
  static String line;
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\n') { handle(line); line = ""; }
    else if (c != '\r') line += c;
  }
}
