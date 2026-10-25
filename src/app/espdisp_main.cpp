// ============================================================
// espdisp — приёмник потока кадров с ПК (протокол ESPD v1) по USB Serial/JTAG и Wi-Fi UDP
// Пара на ПК: host/espdisp (python -m espdisp --port COM9 | --host espdisp.local)
//
// rx_task (prio 5):  USB -> COBS -> пакет -> CRC -> FRAME в очередь / ответы на HELLO, PING, CONFIG
// onUdp (AsyncUDP):  датаграмма -> CRC -> сборка фрагментов FRAME в буфер -> очередь / ответы
// render_task (4):   самый свежий кадр -> RAW: DMA, JPEG: JPEGDEC + ping-pong DMA -> ACK тем же маршрутом
// Буферы: 4 приёмных (USB держит 1, сборка UDP 1, render 1, свежий кадр в очереди 1).
// Wi-Fi включается, если есть include/secrets.h. Логи — UART0 (COM8).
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

#if __has_include("secrets.h") && !defined(ESPD_NO_WIFI)  // -DESPD_NO_WIFI — собрать без Wi-Fi
#include <AsyncUDP.h>
#include <ESPmDNS.h>
#include <WiFi.h>

#include "secrets.h"
#define HAVE_WIFI 1
#ifndef ESPD_WIFI_TX_POWER
#define ESPD_WIFI_TX_POWER WIFI_POWER_11dBm
#endif
#else
#define HAVE_WIFI 0
#endif

#include "display/lgfx_st7735.hpp"
#include "proto.h"
#include "proto/cobs.h"
#include "transport/usb_jtag_link.h"

#define FW_NAME "espdisp 0.2"
#define HOSTNAME "espdisp"

static constexpr int NUM_BUFS = 4;

static LGFX_ST7735 tft;
static JPEGDEC jpeg;

static uint8_t *s_bufs[NUM_BUFS];
static QueueHandle_t s_freeQ;   // индексы свободных буферов
static QueueHandle_t s_readyQ;  // индексы буферов с принятым FRAME

static volatile int s_pendingRotation = -1;  // CONFIG: применяет render_task
static volatile uint16_t s_W, s_H;

// Счётчики меняют несколько задач → atomic
struct Counters {
  std::atomic<uint32_t> shown{0}, dropped{0}, crcErr{0}, framingErr{0}, rxBytes{0}, shownLastSec{0}, udpLost{0};
};
static Counters s_cnt;

// ---------- Маршруты ответов ----------

enum RouteKind : uint8_t { ROUTE_USB = 0, ROUTE_UDP = 1 };
struct Route {
  RouteKind kind;
  uint32_t ip;  // IPv4 (UDP)
  uint16_t port;
};
static const Route USB_ROUTE = {ROUTE_USB, 0, 0};
static Route s_bufRoute[NUM_BUFS];   // откуда пришёл кадр в буфере — туда и ACK
static Route s_configRoute = USB_ROUTE;  // кому слать CAPS после смены поворота

#if HAVE_WIFI
static AsyncUDP s_udp;
static Route s_udpPeer = {ROUTE_UDP, 0, 0};
static std::atomic<uint32_t> s_udpPeerSeenMs{0};
static volatile bool s_netChanged = false;
#endif

// ---------- Отправка пакетов ПК ----------

static void sendPacket(const Route &r, uint8_t type, uint16_t frameId, const void *payload, uint16_t len) {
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
  size_t n = sizeof(h) + len + 4;

  if (r.kind == ROUTE_USB) {
    uint8_t enc[sizeof(raw) + 4];
    size_t m = cobsEncode(raw, n, enc);
    enc[m++] = 0;
    UsbJtagLink::write(enc, m);
  }
#if HAVE_WIFI
  else if (r.ip) {
    s_udp.writeTo(raw, n, IPAddress(r.ip), r.port);
  }
#endif
}

static void sendCaps(const Route &r) {
  EspdCaps c = {};
  c.width = s_W;
  c.height = s_H;
  c.rotation = tft.getRotation();
  c.enc_mask = (1 << ESPD_ENC_RAW565) | (1 << ESPD_ENC_JPEG);
  c.rx_buffers = NUM_BUFS;
  c.max_payload = (uint32_t)s_W * s_H * 2;
  strncpy(c.profile, DISPLAY_PROFILE.name, sizeof(c.profile) - 1);
  strncpy(c.firmware, FW_NAME, sizeof(c.firmware) - 1);
  sendPacket(r, ESPD_CAPS, 0, &c, sizeof(c));
}

static void sendAck(const Route &r, uint16_t frameId, uint8_t status, uint32_t decodeUs) {
  EspdAck a = {frameId, status, (uint8_t)uxQueueMessagesWaiting(s_freeQ), decodeUs};
  sendPacket(r, ESPD_ACK, frameId, &a, sizeof(a));
}

// ---------- Общая часть приёма ----------

static const EspdHdr *hdrOf(int idx) { return (const EspdHdr *)s_bufs[idx]; }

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

// Взять буфер под приём; если свободных нет — вытеснить самый старый готовый кадр.
// block=false: вернуть -1 вместо ожидания (из колбэка UDP ждать нельзя).
static int takeBuffer(bool block) {
  uint8_t idx;
  if (xQueueReceive(s_freeQ, &idx, 0) == pdTRUE) return idx;
  if (xQueueReceive(s_readyQ, &idx, 0) == pdTRUE) {
    s_cnt.dropped++;
    sendAck(s_bufRoute[idx], hdrOf(idx)->frame_id, ESPD_ACK_DROPPED, 0);
    return idx;
  }
  if (!block) return -1;
  xQueueReceive(s_freeQ, &idx, portMAX_DELAY);  // render скоро вернёт свой
  return idx;
}

static void releaseBuffer(int idx) {
  uint8_t i = idx;
  xQueueSend(s_freeQ, &i, portMAX_DELAY);
}

static void pushFrame(int idx, const Route &r) {
  s_bufRoute[idx] = r;
  uint8_t i = idx;
  xQueueSend(s_readyQ, &i, portMAX_DELAY);
}

// Не-FRAME пакеты одинаково для USB и UDP
static void handleControl(const Route &r, const EspdHdr *h, const uint8_t *payload) {
  switch (h->type) {
    case ESPD_HELLO:
      sendCaps(r);
      break;
    case ESPD_PING:
      sendPacket(r, ESPD_PONG, h->frame_id, payload, min<uint16_t>(h->len, 64));
      break;
    case ESPD_CONFIG:
      if (h->len >= 1) {
        s_configRoute = r;
        s_pendingRotation = payload[0] & 3;
      }
      break;
    default:
      s_cnt.framingErr++;
      break;
  }
}

static void sendStats(uint32_t now, uint32_t dtMs) {
  EspdStats st = {};
  st.uptime_ms = now;
  st.frames_shown = s_cnt.shown;
  st.frames_dropped = s_cnt.dropped;
  st.crc_errors = s_cnt.crcErr;
  st.framing_errors = s_cnt.framingErr;
  st.rx_bytes = s_cnt.rxBytes;
  st.free_heap = ESP.getFreeHeap();
  uint32_t shown = s_cnt.shown;
  st.fps_x100 = (uint16_t)((shown - s_cnt.shownLastSec) * 100000UL / dtMs);
  st.udp_lost = (uint16_t)s_cnt.udpLost;
  s_cnt.shownLastSec = shown;
  sendPacket(USB_ROUTE, ESPD_STATS, 0, &st, sizeof(st));
#if HAVE_WIFI
  if (s_udpPeer.ip && now - s_udpPeerSeenMs < 5000) sendPacket(s_udpPeer, ESPD_STATS, 0, &st, sizeof(st));
  Serial0.printf("[stats] fps=%.1f shown=%u drop=%u crc=%u frm=%u udp_lost=%u rx=%uKB heap=%u rssi=%d\n",
                 st.fps_x100 / 100.0f, (unsigned)st.frames_shown, (unsigned)st.frames_dropped,
                 (unsigned)st.crc_errors, (unsigned)st.framing_errors, (unsigned)s_cnt.udpLost,
                 (unsigned)(st.rx_bytes / 1024), (unsigned)st.free_heap, (int)WiFi.RSSI());
#else
  Serial0.printf("[stats] fps=%.1f shown=%u drop=%u crc=%u frm=%u rx=%uKB heap=%u\n", st.fps_x100 / 100.0f,
                 (unsigned)st.frames_shown, (unsigned)st.frames_dropped, (unsigned)st.crc_errors,
                 (unsigned)st.framing_errors, (unsigned)(st.rx_bytes / 1024), (unsigned)st.free_heap);
#endif
}

// ---------- Приём по USB ----------

static void rxTask(void *) {
  static uint8_t chunk[2048];
  CobsDecoder dec;
  int cur = takeBuffer(true);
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
      if (h->type == ESPD_FRAME) {
        pushFrame(cur, USB_ROUTE);
        cur = takeBuffer(true);
        dec.setBuffer(s_bufs[cur], ESPD_MAX_PACKET);
      } else {
        handleControl(USB_ROUTE, h, p + sizeof(EspdHdr));
      }
    }

    uint32_t now = millis();
    if (now - lastStats >= 1000) {
      sendStats(now, now - lastStats);
      lastStats = now;
    }
  }
}

// ---------- Приём по Wi-Fi UDP ----------

#if HAVE_WIFI
// Сборка фрагментированного кадра (только из колбэка AsyncUDP — одна задача)
struct Assembly {
  int idx = -1;
  uint16_t fid;
  uint8_t cnt, got;
  uint32_t total;
  uint32_t mask[8];  // принятые фрагменты, до 256
};
static Assembly s_asm;

static void dropAssembly(const Route &r) {
  if (s_asm.idx < 0) return;
  s_cnt.udpLost++;
  sendAck(r, s_asm.fid, ESPD_ACK_DROPPED, 0);  // ПК сразу освободит окно
  releaseBuffer(s_asm.idx);
  s_asm.idx = -1;
}

static void onUdp(AsyncUDPPacket &pkt) {
  const uint8_t *p = pkt.data();
  size_t n = pkt.length();
  s_cnt.rxBytes += n;
  if (!validPacket(p, n)) {
    s_cnt.framingErr++;
    return;
  }
  if (!crcOk(p, n)) {
    s_cnt.crcErr++;
    return;
  }
  const EspdHdr *h = (const EspdHdr *)p;
  const uint8_t *payload = p + sizeof(EspdHdr);
  Route r = {ROUTE_UDP, (uint32_t)pkt.remoteIP(), pkt.remotePort()};
  s_udpPeer = r;
  s_udpPeerSeenMs = millis();

  if (h->type != ESPD_FRAME) {
    handleControl(r, h, payload);
    return;
  }
  if (h->frag_cnt <= 1) {  // кадр в одной датаграмме
    int idx = takeBuffer(false);
    if (idx < 0) {
      s_cnt.dropped++;
      return;
    }
    memcpy(s_bufs[idx], p, sizeof(EspdHdr) + h->len);
    pushFrame(idx, r);
    return;
  }

  // Новый кадр — незавершённый предыдущий потерян
  if (s_asm.idx < 0 || h->frame_id != s_asm.fid) {
    dropAssembly(r);
    int idx = takeBuffer(false);
    if (idx < 0) {
      s_cnt.dropped++;
      return;
    }
    s_asm.idx = idx;
    s_asm.fid = h->frame_id;
    s_asm.cnt = h->frag_cnt;
    s_asm.got = 0;
    s_asm.total = 0;
    memset(s_asm.mask, 0, sizeof(s_asm.mask));
    memcpy(s_bufs[idx], h, sizeof(EspdHdr));
  }
  uint32_t off = (uint32_t)h->frag_idx * ESPD_UDP_FRAG;
  if (h->frag_idx >= s_asm.cnt || off + h->len > ESPD_MAX_PAYLOAD ||
      (h->frag_idx + 1 < s_asm.cnt && h->len != ESPD_UDP_FRAG)) {
    s_cnt.framingErr++;
    return;
  }
  uint32_t bit = 1u << (h->frag_idx & 31);
  uint32_t &word = s_asm.mask[h->frag_idx >> 5];
  if (word & bit) return;  // дубликат
  word |= bit;
  memcpy(s_bufs[s_asm.idx] + sizeof(EspdHdr) + off, payload, h->len);
  s_asm.got++;
  if (h->frag_idx + 1 == s_asm.cnt) s_asm.total = off + h->len;

  if (s_asm.got == s_asm.cnt) {
    EspdHdr *fh = (EspdHdr *)s_bufs[s_asm.idx];
    fh->len = (uint16_t)s_asm.total;
    fh->frag_idx = 0;
    fh->frag_cnt = 1;
    pushFrame(s_asm.idx, r);
    s_asm.idx = -1;
  }
}

static void onWiFiEvent(WiFiEvent_t event) {
  switch (event) {
    case ARDUINO_EVENT_WIFI_STA_GOT_IP:
      Serial0.printf("[wifi] IP %s, RSSI %d, канал %d\n", WiFi.localIP().toString().c_str(), (int)WiFi.RSSI(),
                     (int)WiFi.channel());
      MDNS.end();
      if (MDNS.begin(HOSTNAME)) MDNS.addService("espdisp", "udp", ESPD_UDP_PORT);
      s_netChanged = true;
      break;
    case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
      Serial0.println("[wifi] отключено, переподключение…");
      s_netChanged = true;
      break;
    default:
      break;
  }
}

static void wifiStart() {
  WiFi.onEvent(onWiFiEvent);
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(HOSTNAME);
  WiFi.setSleep(false);  // без power save: меньше задержка и потери
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  // Пики тока передатчика на полной мощности (19.5 дБм) просаживают питание платы: встроенный
  // USB-хаб CH334 переподключается каждые 10–20 с (фаза 6). Сигнал −44 дБм — запас большой.
  WiFi.setTxPower(ESPD_WIFI_TX_POWER);
  if (s_udp.listen(ESPD_UDP_PORT)) s_udp.onPacket(onUdp);
  Serial0.printf("[wifi] подключение к '%s', UDP :%u\n", WIFI_SSID, ESPD_UDP_PORT);
}
#endif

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
  tft.setTextColor((uint16_t)0xFFE0);
  tft.setCursor(4, 46);
  tft.print("USB: COM / waiting");
#if HAVE_WIFI
  tft.setCursor(4, 58);
  if (WiFi.status() == WL_CONNECTED)
    tft.printf("WiFi: %s", WiFi.localIP().toString().c_str());
  else
    tft.printf("WiFi: %.14s...", WIFI_SSID);
  tft.setCursor(4, 70);
  tft.print(HOSTNAME ".local:5005");
#endif
}

static void applyRotation(int rot) {
  tft.setRotation(rot);
  s_W = tft.width();
  s_H = tft.height();
  tft.fillScreen((uint16_t)0x0000);
  sendCaps(s_configRoute);
}

static void renderTask(void *) {
  uint32_t lastFrameMs = 0;
  for (;;) {
    uint8_t idx;
    if (xQueueReceive(s_readyQ, &idx, pdMS_TO_TICKS(100)) != pdTRUE) {
      int rot = s_pendingRotation;
      if (rot >= 0) {
        s_pendingRotation = -1;
        applyRotation(rot);
      }
#if HAVE_WIFI
      // Нет потока 2 с — показать заставку с актуальным адресом
      if (s_netChanged && millis() - lastFrameMs > 2000) {
        s_netChanged = false;
        drawSplash();
      }
#endif
      continue;
    }
    // Свежесть важнее полноты: показать последний, старые вернуть
    uint8_t newer;
    while (xQueueReceive(s_readyQ, &newer, 0) == pdTRUE) {
      s_cnt.dropped++;
      sendAck(s_bufRoute[idx], hdrOf(idx)->frame_id, ESPD_ACK_DROPPED, 0);
      releaseBuffer(idx);
      idx = newer;
    }
    const EspdHdr *h = hdrOf(idx);
    int64_t t0 = esp_timer_get_time();
    bool ok = renderFrame(h, s_bufs[idx] + sizeof(EspdHdr));
    uint32_t us = (uint32_t)(esp_timer_get_time() - t0);
    uint16_t fid = h->frame_id;
    Route r = s_bufRoute[idx];
    releaseBuffer(idx);
    if (ok) s_cnt.shown++;
    lastFrameMs = millis();
    sendAck(r, fid, ok ? ESPD_ACK_OK : ESPD_ACK_DECODE_ERROR, us);
  }
}

// ---------- Старт ----------

static int uartVprintf(const char *fmt, va_list ap) {
  char b[200];
  int n = vsnprintf(b, sizeof(b), fmt, ap);
  Serial0.write((const uint8_t *)b, min(n, (int)sizeof(b) - 1));
  return n;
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
#if HAVE_WIFI
  wifiStart();
#endif
  Serial0.printf("[%s] %s %ux%u, буферы %u×%u Б, heap=%u, wifi=%d\n", FW_NAME, DISPLAY_PROFILE.name, s_W, s_H,
                 NUM_BUFS, (unsigned)ESPD_MAX_PACKET, (unsigned)ESP.getFreeHeap(), HAVE_WIFI);
}

void loop() { vTaskDelete(nullptr); }
