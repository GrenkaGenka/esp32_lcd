// ============================================================
// Этап 0 переноса на C6 (docs/c6_migration.md) — декод JPEG 480×320 на ESP32-C6, без дисплея
// Набор: data/jpegbench480/jpegs.bin (host/tools/make_bench480.py) — кадры источников хоста, кодер потока
// Команды и вывод — USB Serial/JTAG (COM9): list | bench [итераций]; логи — UART0 (COM8)
//
// Режимы (JPEGDEC 1.8.4, RGB565 BE):
//   null  — JPEG из RAM, колбэк ничего не делает: чистый декод, буфер 2048 px (полосы 128×16)
//   dma   — то же с JPEG_USES_DMA: половины буфера по 1024 px (64×16), как в espdisp_main.cpp
//   fb    — dma + копия кусков в кадр 480×320 в RAM: столько же копирует колбэк в полосы этапа 2
//   flash — dma, но JPEG читается из flash через кэш (в прошивке кадр приходит в RAM — для сравнения)
// ============================================================

#include <Arduino.h>
#include <JPEGDEC.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>

#include "transport/usb_jtag_stream.h"

extern const uint8_t jpegs_start[] asm("_binary_data_jpegbench480_jpegs_bin_start");

static UsbJtagStream out;
static JPEGDEC jpeg;

static uint16_t *fb = nullptr;  // кадр 480×320 RGB565
static uint8_t *ram = nullptr;  // копия JPEG в RAM — как буфер кадра в прошивке
static constexpr int FB_W = 480, FB_H = 320;
static constexpr size_t RAM_MAX = 65536;

// ---------- Набор картинок ----------

#pragma pack(push, 1)
struct JpgRec {
  char name[12];
  uint16_t w, h;
  uint8_t quality;
  uint8_t subsampling;  // 2 = 4:2:0
  uint32_t offset;
  uint32_t length;
  float psnr;
};
#pragma pack(pop)

static uint16_t jpgCount = 0;
static const JpgRec *jpgRecs = nullptr;

static bool loadIndex() {
  if (memcmp(jpegs_start, "JPG2", 4)) return false;
  memcpy(&jpgCount, jpegs_start + 4, 2);
  jpgRecs = (const JpgRec *)(jpegs_start + 6);
  return true;
}
static const uint8_t *jpgData(int i) { return jpegs_start + jpgRecs[i].offset; }

// ---------- JPEGDEC ----------

static int cbNull(JPEGDRAW *) { return 1; }

static int cbToFb(JPEGDRAW *d) {
  const uint16_t *src = d->pPixels;
  for (int r = 0; r < d->iHeight; r++) memcpy(&fb[(d->y + r) * FB_W + d->x], src + r * d->iWidth, d->iWidthUsed * 2);
  return 1;
}

static bool decode(const uint8_t *p, uint32_t len, JPEG_DRAW_CALLBACK *cb, int flags) {
  if (!jpeg.openRAM((uint8_t *)p, len, cb)) return false;
  jpeg.setPixelType(RGB565_BIG_ENDIAN);
  const int ok = jpeg.decode(0, 0, flags);
  jpeg.close();
  return ok == 1;
}

enum Mode { M_NULL, M_DMA, M_FB, M_FLASH, M_COUNT };

static bool runMode(Mode m, int i) {
  const uint32_t len = jpgRecs[i].length;
  switch (m) {
    case M_NULL: return decode(ram, len, cbNull, 0);
    case M_DMA: return decode(ram, len, cbNull, JPEG_USES_DMA);
    case M_FB: return decode(ram, len, cbToFb, JPEG_USES_DMA);
    case M_FLASH: return decode(jpgData(i), len, cbNull, JPEG_USES_DMA);
    default: return false;
  }
}

// Среднее и минимум в мкс; min < 0 — ошибка декода
static void timeIt(Mode m, int i, int iters, float &avg, float &mn) {
  mn = -1;
  avg = -1;
  if (!runMode(m, i)) return;  // прогрев кэша + проверка
  int64_t sum = 0, best = INT64_MAX;
  for (int k = 0; k < iters; k++) {
    const int64_t t0 = esp_timer_get_time();
    runMode(m, i);
    const int64_t dt = esp_timer_get_time() - t0;
    sum += dt;
    best = min(best, dt);
  }
  avg = (float)sum / iters;
  mn = (float)best;
}

static void runBench(int iters) {
  out.printf("[bench] %u картинок, %d итераций, CPU %u МГц, heap=%u, sizeof(JPEGDEC)=%u\n", jpgCount, iters,
             (unsigned)getCpuFrequencyMhz(), (unsigned)ESP.getFreeHeap(), (unsigned)sizeof(JPEGDEC));
  out.println("[bench] name       size     q  bytes  psnr |  null_ms   dma_ms    fb_ms flash_ms | min(fb) fps(fb)");
  for (int i = 0; i < jpgCount; i++) {
    const JpgRec &r = jpgRecs[i];
    if (r.length > RAM_MAX || r.w > FB_W || r.h > FB_H) {
      out.printf("[bench] %-10s пропуск: %u Б, %ux%u\n", r.name, (unsigned)r.length, r.w, r.h);
      continue;
    }
    memcpy(ram, jpgData(i), r.length);
    float avg[M_COUNT], mn[M_COUNT];
    for (int m = 0; m < M_COUNT; m++) timeIt((Mode)m, i, iters, avg[m], mn[m]);
    out.printf("[bench] %-10s %3ux%-3u %2u %6u %5.1f | %8.2f %8.2f %8.2f %8.2f | %7.2f %6.1f\n", r.name, r.w, r.h,
               r.quality, (unsigned)r.length, r.psnr, avg[M_NULL] / 1000, avg[M_DMA] / 1000, avg[M_FB] / 1000,
               avg[M_FLASH] / 1000, mn[M_FB] / 1000, avg[M_FB] > 0 ? 1e6 / avg[M_FB] : 0);
    delay(1);  // IDLE, task WDT
  }
  out.printf("[bench] done, min_free_heap=%u\n", (unsigned)ESP.getMinFreeHeap());
}

// ---------- Команды ----------

static void handle(char *line) {
  char *arg = strchr(line, ' ');
  if (arg) *arg++ = 0;
  if (!strcmp(line, "list")) {
    for (int i = 0; i < jpgCount; i++)
      out.printf("[list] %2d %-10s %ux%u q%u %u B psnr %.1f\n", i, jpgRecs[i].name, jpgRecs[i].w, jpgRecs[i].h,
                 jpgRecs[i].quality, (unsigned)jpgRecs[i].length, jpgRecs[i].psnr);
  } else if (!strcmp(line, "bench")) {
    runBench(arg ? max(1, atoi(arg)) : 10);
  } else {
    out.println("cmd: list | bench [N]");
  }
}

void setup() {
  Serial0.begin(115200);
  delay(300);
  Serial0.println("\n=== JPEG BENCH 480x320 ===");
  if (!loadIndex()) {
    Serial0.println("[err] jpegs.bin не найден/повреждён");
    return;
  }
  fb = (uint16_t *)heap_caps_malloc(FB_W * FB_H * 2, MALLOC_CAP_8BIT);
  ram = (uint8_t *)heap_caps_malloc(RAM_MAX, MALLOC_CAP_8BIT);
  Serial0.printf("[ready] %u картинок, fb %s, ram %s, heap=%u\n", jpgCount, fb ? "ok" : "НЕТ", ram ? "ok" : "НЕТ",
                 (unsigned)ESP.getFreeHeap());
}

void loop() {
  static char line[64];
  static size_t len = 0;
  while (out.available()) {
    const char c = (char)out.read();
    if (c == '\r') continue;
    if (c == '\n') {
      line[len] = 0;
      len = 0;
      if (fb && ram) handle(line);
    } else if (len < sizeof(line) - 1) {
      line[len++] = c;
    }
  }
  delay(1);
}
