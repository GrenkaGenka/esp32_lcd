// ============================================================
// espdisp — приёмник потока кадров с ПК по USB Serial/JTAG (протокол ESPD v1)
// Пара на ПК: host/espdisp (python -m espdisp ...)
//
// rx_task (prio 5):     USB -> COBS -> пакет -> проверка CRC -> FRAME в очередь / ответы на HELLO, PING, CONFIG
// render_task (prio 4): берёт самый свежий кадр, RAW -> DMA, JPEG -> JPEGDEC + ping-pong DMA, шлёт ACK
// Буферы: 3 приёмных; render держит ≤1, rx заполняет 1, остальные — свежие кадры в очереди.
// Логи — UART0 (COM8); ESP-IDF лог перенаправлен с USB в UART, чтобы не портить поток.
// ============================================================

#include <Arduino.h>
#include <JPEGDEC.h>
#include <atomic>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_rom_crc.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>

#include "display/lgfx_st7735.hpp"
#include "proto.h"
#include "proto/cobs.h"
#include "transport/usb_jtag_link.h"

#define FW_NAME "espdisp 0.1"

static constexpr int NUM_BUFS = 3;

static LGFX_ST7735 tft;
static JPEGDEC jpeg;

static uint8_t *s_bufs[NUM_BUFS];
static QueueHandle_t s_freeQ;   // индексы свободных буферов
static QueueHandle_t s_readyQ;  // индексы буферов с принятым FRAME

static volatile int s_pendingRotation = -1;  // CONFIG: применяет render_task
static volatile uint16_t s_W, s_H;

// Счётчики меняют обе задачи (dropped — и rx, и render) → atomic
struct Counters {
  std::atomic<uint32_t> shown{0}, dropped{0}, crcErr{0}, framingErr{0}, rxBytes{0}, shownLastSec{0};
};
static Counters s_cnt;

// ---------- Отправка пакетов ПК ----------

static void sendPacket(uint8_t type, uint16_t frameId, const void *payload, uint16_t len) {
  uint8_t raw[sizeof(EspdHdr) + 64 + ESPD_CRC_SIZE];
  if (len > 64) return;
  EspdHdr h = {};
  h.magic[0] = ESPD_MAGIC0;
  h.magic[1] = ESPD_MAGIC1;
  h.version = ESPD_VERSION;
  h.type = type;
  h.frame_id = frameId;
  h.frag_cnt = 1;
  h.len = len;
  memcpy(raw, &h, sizeof(h));
  if (len) memcpy(raw + sizeof(h), payload, len);
  uint32_t crc = esp_rom_crc32_le(0, raw, sizeof(h) + len);
  memcpy(raw + sizeof(h) + len, &crc, 4);

  uint8_t enc[sizeof(raw) + 4];
  size_t n = cobsEncode(raw, sizeof(h) + len + 4, enc);
  enc[n++] = 0;
  UsbJtagLink::write(enc, n);
}

static void sendCaps() {
  EspdCaps c = {};
  c.width = s_W;
  c.height = s_H;
  c.rotation = tft.getRotation();
  c.enc_mask = (1 << ESPD_ENC_RAW565) | (1 << ESPD_ENC_JPEG);
  c.rx_buffers = NUM_BUFS;
  c.max_payload = (uint32_t)s_W * s_H * 2;
  strncpy(c.profile, DISPLAY_PROFILE.name, sizeof(c.profile) - 1);
  strncpy(c.firmware, FW_NAME, sizeof(c.firmware) - 1);
  sendPacket(ESPD_CAPS, 0, &c, sizeof(c));
}

static void sendAck(uint16_t frameId, uint8_t status, uint32_t decodeUs) {
  EspdAck a = {frameId, status, (uint8_t)uxQueueMessagesWaiting(s_freeQ), decodeUs};
  sendPacket(ESPD_ACK, frameId, &a, sizeof(a));
}

// ---------- Приём ----------

static const EspdHdr *hdrOf(int idx) { return (const EspdHdr *)s_bufs[idx]; }

// Проверка целостности пакета длиной n в буфере
static bool validPacket(const uint8_t *p, size_t n) {
  if (n < sizeof(EspdHdr) + ESPD_CRC_SIZE) return false;
  const EspdHdr *h = (const EspdHdr *)p;
  if (h->magic[0] != ESPD_MAGIC0 || h->magic[1] != ESPD_MAGIC1 || h->version != ESPD_VERSION) return false;
  if (sizeof(EspdHdr) + h->len + ESPD_CRC_SIZE != n) return false;
  return true;
}

static bool crcOk(const uint8_t *p, size_t n) {
  uint32_t crc;
  memcpy(&crc, p + n - 4, 4);
  return esp_rom_crc32_le(0, p, n - 4) == crc;
}

// Взять буфер под приём; если свободных нет — вытеснить самый старый готовый кадр
static int takeBuffer() {
  uint8_t idx;
  if (xQueueReceive(s_freeQ, &idx, 0) == pdTRUE) return idx;
  if (xQueueReceive(s_readyQ, &idx, 0) == pdTRUE) {
    s_cnt.dropped++;
    sendAck(hdrOf(idx)->frame_id, ESPD_ACK_DROPPED, 0);
    return idx;
  }
  xQueueReceive(s_freeQ, &idx, portMAX_DELAY);  // render скоро вернёт свой
  return idx;
}

static void rxTask(void *) {
  static uint8_t chunk[2048];
  CobsDecoder dec;
  int cur = takeBuffer();
  dec.setBuffer(s_bufs[cur], ESPD_MAX_PACKET);

  uint32_t lastStats = millis();
  for (;;) {
    size_t n = UsbJtagLink::read(chunk, sizeof(chunk), 20);
    s_cnt.rxBytes += n;
    for (size_t i = 0; i < n; i++) {
      CobsDecoder::Result r = dec.feed(chunk[i]);
      if (r == CobsDecoder::ERROR) {
        s_cnt.framingErr++;
        continue;
      }
      if (r != CobsDecoder::PACKET) continue;

      const uint8_t *p = s_bufs[cur];
      size_t len = dec.length();
      if (!validPacket(p, len)) {
        s_cnt.framingErr++;
        continue;
      }
      if (!crcOk(p, len)) {
        s_cnt.crcErr++;
        continue;
      }
      const EspdHdr *h = (const EspdHdr *)p;
      switch (h->type) {
        case ESPD_FRAME: {
          uint8_t idx = cur;
          xQueueSend(s_readyQ, &idx, portMAX_DELAY);
          cur = takeBuffer();
          dec.setBuffer(s_bufs[cur], ESPD_MAX_PACKET);
          break;
        }
        case ESPD_HELLO:
          sendCaps();
          break;
        case ESPD_PING:
          sendPacket(ESPD_PONG, h->frame_id, p + sizeof(EspdHdr), min<uint16_t>(h->len, 64));
          break;
        case ESPD_CONFIG:
          if (h->len >= 1) s_pendingRotation = p[sizeof(EspdHdr)] & 3;
          break;
        default:
          s_cnt.framingErr++;
          break;
      }
    }

    uint32_t now = millis();
    if (now - lastStats >= 1000) {
      EspdStats st = {};
      st.uptime_ms = now;
      st.frames_shown = s_cnt.shown;
      st.frames_dropped = s_cnt.dropped;
      st.crc_errors = s_cnt.crcErr;
      st.framing_errors = s_cnt.framingErr;
      st.rx_bytes = s_cnt.rxBytes;
      st.free_heap = ESP.getFreeHeap();
      uint32_t shown = s_cnt.shown;
      st.fps_x100 = (uint16_t)((shown - s_cnt.shownLastSec) * 100000UL / (now - lastStats));
      s_cnt.shownLastSec = shown;
      sendPacket(ESPD_STATS, 0, &st, sizeof(st));
      Serial0.printf("[stats] fps=%.1f shown=%u drop=%u crc=%u frm=%u rx=%uKB pauses=%u heap=%u\n",
                     st.fps_x100 / 100.0f, (unsigned)st.frames_shown, (unsigned)st.frames_dropped,
                     (unsigned)st.crc_errors, (unsigned)st.framing_errors,
                     (unsigned)(st.rx_bytes / 1024), (unsigned)UsbJtagLink::rxPauses(),
                     (unsigned)st.free_heap);
      lastStats = now;
    }
  }
}

// ---------- Вывод ----------

static int s_jpegX, s_jpegY;

static int jpegToLcd(JPEGDRAW *d) {
  tft.pushImageDMA(s_jpegX + d->x, s_jpegY + d->y, d->iWidthUsed, d->iHeight,
                   (const lgfx::swap565_t *)d->pPixels);
  return 1;
}

static bool renderFrame(const EspdHdr *h, const uint8_t *payload) {
  if (h->x + h->w > s_W || h->y + h->h > s_H || !h->w || !h->h) return false;
  if (h->enc == ESPD_ENC_RAW565) {
    if (h->len != (uint32_t)h->w * h->h * 2) return false;
    tft.startWrite();
    tft.pushImageDMA(h->x, h->y, h->w, h->h, (const lgfx::swap565_t *)payload);
    while (tft.dmaBusy()) vTaskDelay(1);  // отдать CPU приёму, пока идёт DMA
    tft.endWrite();
    return true;
  }
  if (h->enc == ESPD_ENC_JPEG) {
    if (!jpeg.openRAM((uint8_t *)payload, h->len, jpegToLcd)) return false;
    if (jpeg.getWidth() != h->w || jpeg.getHeight() != h->h) {
      jpeg.close();
      return false;
    }
    jpeg.setPixelType(RGB565_BIG_ENDIAN);
    s_jpegX = h->x;
    s_jpegY = h->y;
    tft.startWrite();
    int ok = jpeg.decode(0, 0, JPEG_USES_DMA);
    tft.endWrite();
    jpeg.close();
    return ok == 1;
  }
  return false;
}

static void applyRotation(int rot) {
  tft.setRotation(rot);
  s_W = tft.width();
  s_H = tft.height();
  tft.fillScreen((uint16_t)0x0000);
  sendCaps();
}

static void renderTask(void *) {
  for (;;) {
    uint8_t idx;
    if (xQueueReceive(s_readyQ, &idx, pdMS_TO_TICKS(100)) != pdTRUE) {
      int rot = s_pendingRotation;
      if (rot >= 0) {
        s_pendingRotation = -1;
        applyRotation(rot);
      }
      continue;
    }
    // Свежесть важнее полноты: показать последний, старые вернуть
    uint8_t newer;
    while (xQueueReceive(s_readyQ, &newer, 0) == pdTRUE) {
      s_cnt.dropped++;
      sendAck(hdrOf(idx)->frame_id, ESPD_ACK_DROPPED, 0);
      xQueueSend(s_freeQ, &idx, portMAX_DELAY);
      idx = newer;
    }
    const EspdHdr *h = hdrOf(idx);
    int64_t t0 = esp_timer_get_time();
    bool ok = renderFrame(h, s_bufs[idx] + sizeof(EspdHdr));
    uint32_t us = (uint32_t)(esp_timer_get_time() - t0);
    uint16_t fid = h->frame_id;
    xQueueSend(s_freeQ, &idx, portMAX_DELAY);
    if (ok) s_cnt.shown++;
    sendAck(fid, ok ? ESPD_ACK_OK : ESPD_ACK_DECODE_ERROR, us);
  }
}

// ---------- Старт ----------

static int uartVprintf(const char *fmt, va_list ap) {
  char b[200];
  int n = vsnprintf(b, sizeof(b), fmt, ap);
  Serial0.write((const uint8_t *)b, min(n, (int)sizeof(b) - 1));
  return n;
}

static void drawSplash() {
  tft.fillScreen((uint16_t)0x0000);
  tft.setTextColor((uint16_t)0x07FF);
  tft.setTextSize(1);
  tft.setCursor(4, 4);
  tft.print(FW_NAME);
  tft.setTextColor((uint16_t)0xFFFF);
  tft.setCursor(4, 18);
  tft.printf("%s", DISPLAY_PROFILE.name);
  tft.setCursor(4, 30);
  tft.printf("%ux%u rot %d", s_W, s_H, tft.getRotation());
  tft.setCursor(4, 46);
  tft.setTextColor((uint16_t)0xFFE0);
  tft.print("USB: waiting for host");
}

void setup() {
  Serial0.begin(115200);
  esp_log_set_vprintf(uartVprintf);  // ESP-IDF лог — только в UART, не в USB-поток

  tft.init();
  tft.setRotation(DISPLAY_PROFILE.rotation);
  s_W = tft.width();
  s_H = tft.height();
  drawSplash();

  s_freeQ = xQueueCreate(NUM_BUFS, 1);
  s_readyQ = xQueueCreate(NUM_BUFS, 1);
  for (uint8_t i = 0; i < NUM_BUFS; i++) {
    s_bufs[i] = (uint8_t *)heap_caps_aligned_alloc(4, ESPD_MAX_PACKET, MALLOC_CAP_DMA);
    if (!s_bufs[i]) {
      Serial0.println("[err] нет памяти под буферы кадров");
      return;
    }
    xQueueSend(s_freeQ, &i, 0);
  }
  if (!UsbJtagLink::begin(16384)) {
    Serial0.println("[err] USB link init failed");
    return;
  }
  xTaskCreate(rxTask, "rx", 4096, nullptr, 5, nullptr);
  xTaskCreate(renderTask, "render", 6144, nullptr, 4, nullptr);
  Serial0.printf("[%s] %s %ux%u, буферы %u×%u Б, heap=%u\n", FW_NAME, DISPLAY_PROFILE.name, s_W, s_H,
                 NUM_BUFS, (unsigned)ESPD_MAX_PACKET, (unsigned)ESP.getFreeHeap());
}

void loop() { vTaskDelete(nullptr); }
