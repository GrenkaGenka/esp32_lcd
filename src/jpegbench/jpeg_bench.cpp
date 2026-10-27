// ============================================================
// Фаза 3 — бенчмарк JPEG-декодеров на ESP32-C3
// Набор картинок: data/jpegbench/jpegs.bin (host/tools/make_test_jpegs.py)
// Вывод и команды — USB Serial/JTAG (единственный порт SuperMini без внешнего адаптера)
// Команды: list | bench [итераций] | show [индекс] | tour
//
// Режимы для каждой картинки:
//   dec   — JPEGDEC -> RGB565 BE в RAM-буфер кадра (чистый декод)
//   pipe  — JPEGDEC -> сразу на дисплей через DMA (JPEG_USES_DMA, ping-pong)
//   seq   — dec + pushImageDMA всего кадра (последовательно)
//   lgfx  — tjpgd из LovyanGFX (drawJpg) в спрайт в RAM
//   rom   — tjpgd из ROM чипа (RGB888) + перевод в RGB565 BE
// ============================================================

#include <Arduino.h>
#include <JPEGDEC.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>

#include "display/lgfx_st7735.hpp"
#include "esp32c3/rom/tjpgd.h"
#include "transport/usb_jtag_stream.h"

extern const uint8_t jpegs_start[] asm("_binary_data_jpegbench_jpegs_bin_start");

static LGFX_ST7735 tft;
static LGFX_Sprite sprite(&tft);
static UsbJtagStream out;
static JPEGDEC jpeg;

static lgfx::swap565_t *fb = nullptr;  // кадр W×H, RGB565 big-endian
static int W = 0, H = 0;

// ---------- Набор картинок ----------

#pragma pack(push, 1)
struct JpgRec {
  char name[12];
  uint8_t quality;
  uint8_t subsampling;  // 2 = 4:2:0, 0 = 4:4:4
  uint32_t offset;
  uint32_t length;
  float psnr;
};
#pragma pack(pop)

static uint16_t jpgCount = 0, jpgW = 0, jpgH = 0;
static const JpgRec *jpgRecs = nullptr;

static bool loadIndex() {
  if (memcmp(jpegs_start, "JPGS", 4)) return false;
  memcpy(&jpgCount, jpegs_start + 4, 2);
  memcpy(&jpgW, jpegs_start + 6, 2);
  memcpy(&jpgH, jpegs_start + 8, 2);
  jpgRecs = (const JpgRec *)(jpegs_start + 10);
  return true;
}
static const uint8_t *jpgData(int i) { return jpegs_start + jpgRecs[i].offset; }
static const char *ssName(uint8_t ss) { return ss == 2 ? "420" : "444"; }

// ---------- JPEGDEC ----------

static int cbToFb(JPEGDRAW *d) {
  const uint16_t *src = d->pPixels;
  for (int r = 0; r < d->iHeight; r++) {
    memcpy(&fb[(d->y + r) * W + d->x], src + r * d->iWidth, d->iWidthUsed * 2);
  }
  return 1;
}

static int cbToLcd(JPEGDRAW *d) {
  // JPEG_USES_DMA: декодер чередует половины буфера — предыдущая ещё уходит по DMA
  tft.pushImageDMA(d->x, d->y, d->iWidthUsed, d->iHeight, (const lgfx::swap565_t *)d->pPixels);
  return 1;
}

static bool decJpegdec(int i, bool toLcd) {
  if (!jpeg.openRAM((uint8_t *)jpgData(i), jpgRecs[i].length, toLcd ? cbToLcd : cbToFb)) return false;
  jpeg.setPixelType(RGB565_BIG_ENDIAN);
  if (toLcd) tft.startWrite();
  int ok = jpeg.decode(0, 0, toLcd ? JPEG_USES_DMA : 0);
  if (toLcd) tft.endWrite();  // дождаться последнего DMA
  jpeg.close();
  return ok == 1;
}

// ---------- tjpgd из ROM ----------

struct RomCtx {
  const uint8_t *data;
  uint32_t len, pos;
};
static uint8_t romWork[4096];

static UINT romIn(JDEC *jd, BYTE *buf, UINT n) {
  RomCtx *c = (RomCtx *)jd->device;
  n = min((uint32_t)n, c->len - c->pos);
  if (buf) memcpy(buf, c->data + c->pos, n);
  c->pos += n;
  return n;
}

static UINT romOut(JDEC *, void *bitmap, JRECT *r) {
  const uint8_t *p = (const uint8_t *)bitmap;  // RGB888
  for (int y = r->top; y <= r->bottom; y++) {
    lgfx::swap565_t *dst = &fb[y * W + r->left];
    for (int x = r->left; x <= r->right; x++, p += 3) *dst++ = lgfx::swap565_t(p[0], p[1], p[2]);
  }
  return 1;
}

static bool decRom(int i) {
  RomCtx ctx = {jpgData(i), jpgRecs[i].length, 0};
  JDEC jd;
  if (jd_prepare(&jd, romIn, romWork, sizeof(romWork), &ctx) != JDR_OK) return false;
  return jd_decomp(&jd, romOut, 0) == JDR_OK;
}

// ---------- Бенчмарк ----------

typedef bool (*DecFn)(int);
static bool fDec(int i) { return decJpegdec(i, false); }
static bool fPipe(int i) { return decJpegdec(i, true); }
static bool fSeq(int i) {
  if (!decJpegdec(i, false)) return false;
  tft.startWrite();
  tft.pushImageDMA(0, 0, W, H, fb);
  tft.endWrite();
  return true;
}
static bool fLgfx(int i) { return sprite.drawJpg(jpgData(i), jpgRecs[i].length, 0, 0); }
static bool fRom(int i) { return decRom(i); }

// Среднее время в мкс, -1 при ошибке декода
static float timeIt(DecFn fn, int i, int iters) {
  if (!fn(i)) return -1;  // прогрев + проверка
  int64_t t0 = esp_timer_get_time();
  for (int k = 0; k < iters; k++) fn(i);
  return (float)(esp_timer_get_time() - t0) / iters;
}

static void runBench(int iters) {
  out.printf("[bench] %u картинок %ux%u, %d итераций, SPI %.2f МГц, heap=%u, sizeof(JPEGDEC)=%u\n",
             jpgCount, jpgW, jpgH, iters, tft.spiClock() / 1e6, (unsigned)ESP.getFreeHeap(),
             (unsigned)sizeof(JPEGDEC));
  out.println("[bench] name   q  ss  bytes  psnr |  dec_ms  pipe_ms  seq_ms  lgfx_ms  rom_ms | fps(pipe)");
  for (int i = 0; i < jpgCount; i++) {
    const JpgRec &r = jpgRecs[i];
    float dec = timeIt(fDec, i, iters);
    float pipe = timeIt(fPipe, i, iters);
    float seq = timeIt(fSeq, i, iters);
    float lg = timeIt(fLgfx, i, iters);
    float rom = timeIt(fRom, i, iters);
    out.printf("[bench] %-6s %2u %s %6u %5.1f | %7.2f %8.2f %7.2f %8.2f %7.2f | %6.1f\n", r.name,
               r.quality, ssName(r.subsampling), (unsigned)r.length, r.psnr, dec / 1000, pipe / 1000,
               seq / 1000, lg / 1000, rom / 1000, pipe > 0 ? 1e6 / pipe : 0);
    delay(1);
  }
  out.printf("[bench] done, min_free_heap=%u\n", (unsigned)ESP.getMinFreeHeap());
}

// ---------- Показ для визуальной оценки ----------

static void showImage(int i) {
  decJpegdec(i, true);
  const JpgRec &r = jpgRecs[i];
  char label[32];
  snprintf(label, sizeof(label), "%d %s q%u %s", i, r.name, r.quality, ssName(r.subsampling));
  tft.setTextSize(1);
  int tw = tft.textWidth(label) + 2;
  tft.fillRect(W - tw, H - 9, tw, 9, (uint16_t)0x0000);
  tft.setTextColor((uint16_t)0xFFE0);
  tft.setCursor(W - tw + 1, H - 8);
  tft.print(label);
  out.printf("[show] %s\n", label);
}

static bool waitOrInput(uint32_t ms) {
  uint32_t t0 = millis();
  while (millis() - t0 < ms) {
    if (out.available()) return false;
    delay(10);
  }
  return true;
}

// По кругу все картинки, 3 с на каждую, до любого ввода
static void runTour() {
  out.println("[tour] старт, любой ввод — стоп");
  for (;;) {
    for (int i = 0; i < jpgCount; i++) {
      showImage(i);
      if (!waitOrInput(3000)) {
        out.println("[tour] стоп");
        return;
      }
    }
  }
}

// ---------- Команды ----------

static void handle(char *line) {
  char *arg = strchr(line, ' ');
  if (arg) *arg++ = 0;
  if (!strcmp(line, "list")) {
    for (int i = 0; i < jpgCount; i++)
      out.printf("[list] %2d %-6s q%u %s %u B psnr %.1f\n", i, jpgRecs[i].name, jpgRecs[i].quality,
                 ssName(jpgRecs[i].subsampling), (unsigned)jpgRecs[i].length, jpgRecs[i].psnr);
  } else if (!strcmp(line, "bench")) {
    runBench(arg ? atoi(arg) : 10);
  } else if (!strcmp(line, "show")) {
    showImage(arg ? constrain(atoi(arg), 0, jpgCount - 1) : 0);
  } else if (!strcmp(line, "tour")) {
    runTour();
  } else {
    out.println("cmd: list | bench [N] | show [i] | tour");
  }
}

void setup() {
  Serial0.begin(115200);
  if (!loadIndex()) {
    Serial0.println("[err] jpegs.bin не найден/повреждён");
    return;
  }
  tft.init();
  tft.setRotation(DISPLAY_PROFILE.rotation);
  W = tft.width();
  H = tft.height();
  fb = (lgfx::swap565_t *)heap_caps_malloc(W * H * 2, MALLOC_CAP_DMA);
  sprite.setColorDepth(16);
  sprite.createSprite(W, H);
  if (jpgW != W || jpgH != H) Serial0.printf("[warn] картинки %ux%u, экран %dx%d\n", jpgW, jpgH, W, H);
  showImage(0);
}

void loop() {
  static char line[64];
  static size_t len = 0;
  while (out.available()) {
    char c = (char)out.read();
    if (c == '\r') continue;
    if (c == '\n') {
      line[len] = 0;
      len = 0;
      handle(line);
    } else if (len < sizeof(line) - 1) {
      line[len++] = c;
    }
  }
  delay(1);
}
