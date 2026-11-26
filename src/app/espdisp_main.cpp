// ============================================================
// espdisp — приёмник потока кадров с ПК (протокол ESPD v2) по USB Serial/JTAG и Wi-Fi UDP
// Плата: ESP32-C3 SuperMini + ST7789 240×240 по SPI (docs/c3_st7789.md). Пара на ПК: host/espdisp
// (python -m espdisp --port COMx | --host espdisp.local). Логи — UART0, GPIO21 (внешний USB-UART адаптер).
//
// rx_task (prio 5):  USB -> COBS -> пакет -> CRC -> FRAME в очередь / ответы на HELLO, PING, CONFIG
// onUdp (AsyncUDP):  датаграмма -> CRC -> сборка фрагментов FRAME в буфер -> очередь / ответы
// render_task (4):   самый свежий кадр -> RAW: DMA, JPEG: JPEGDEC + DMA по полосам -> ACK тем же маршрутом
// wifi_task (2):     сеть из NVS (задаётся по USB: WIFI_SET) или include/secrets.h; поиск сетей; переподключение
// Ядро одно: вывод в SPI идёт по DMA параллельно с декодом.
// Буферы: ESPD_NUM_BUFS приёмных по ESPD_BUF_PAYLOAD (USB держит 1, сборка UDP 1, render 1, свежий кадр в очереди 1);
// CAPS.max_payload = размер буфера — больший кадр ПК сжимает сильнее.
// ============================================================

#include <Arduino.h>
#include <JPEGDEC.h>
#include <atomic>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_rom_crc.h>
#include <esp_rom_sys.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>

#include <AsyncUDP.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <WiFi.h>

#if __has_include("secrets.h")  // необязателен: сеть можно задать по USB (python -m espdisp.wifi)
#include "secrets.h"
#define HAVE_SECRETS 1
#else
#define HAVE_SECRETS 0
#endif
#ifndef ESPD_WIFI_TX_POWER
#define ESPD_WIFI_TX_POWER WIFI_POWER_11dBm
#endif

#include "proto.h"
#include "proto/cobs.h"

#include "display/lgfx_st7789.hpp"
#include "transport/usb_jtag_link.h"
namespace Link = UsbJtagLink;
static LGFX_ST7789 tft;
static const char *const PROFILE_NAME = DISPLAY_PROFILE.name;
static constexpr uint8_t PROFILE_ROTATION = DISPLAY_PROFILE.rotation;
#define LOG Serial0  // UART0: GPIO21 (TX) — внешний USB-UART адаптер, моста на SuperMini нет
#define LINK_NAME "USB"

#define FW_NAME "espdisp 0.8"
#define HOSTNAME "espdisp"

// 1 — упорядоченный дизеринг при декоде JPEG в RGB565 (lib/JPEGDEC: setDither); 0 — отбрасывание младших битов
#ifndef ESPD_DITHER
#define ESPD_DITHER 1
#endif
// Число и размер приёмных буферов — под RAM чипа: с Wi-Fi после них должно оставаться ≥ ~60 КБ кучи
#ifndef ESPD_NUM_BUFS
#define ESPD_NUM_BUFS 3
#endif
#ifndef ESPD_BUF_PAYLOAD
#define ESPD_BUF_PAYLOAD 24576  // только JPEG: RAW565 240×240 (115 КБ) не помещается
#endif
#ifndef ESPD_UDP_PACE
#define ESPD_UDP_PACE 0  // CAPS.udp_pace: темп фрагментов UDP для ПК, 0 — без пауз
#endif
static constexpr int NUM_BUFS = ESPD_NUM_BUFS;
static constexpr uint32_t BUF_PAYLOAD = ESPD_BUF_PAYLOAD;
static inline uint32_t bufPayload() { return BUF_PAYLOAD; }
static inline uint32_t bufPacket() { return sizeof(EspdHdr) + BUF_PAYLOAD + ESPD_CRC_SIZE; }
// Минимум 3: USB держит 1 + окно ПК в 2 кадра (приём/сборка и показ)
static_assert(NUM_BUFS >= 3, "ESPD_NUM_BUFS: нужно не меньше 3 буферов");
static_assert(BUF_PAYLOAD >= ESPD_UDP_FRAG && BUF_PAYLOAD <= ESPD_MAX_PAYLOAD, "ESPD_BUF_PAYLOAD вне допустимого");

static uint8_t *s_bufs[NUM_BUFS];

static void freeBufs() {
  for (int i = 0; i < NUM_BUFS; i++) {
    if (s_bufs[i]) heap_caps_free(s_bufs[i]);
    s_bufs[i] = nullptr;
  }
}

// Все NUM_BUFS буферов под payload байт; не вышло — освободить уже взятые
static bool allocBufs(uint32_t payload) {
  const size_t pkt = sizeof(EspdHdr) + payload + ESPD_CRC_SIZE;
  for (int i = 0; i < NUM_BUFS; i++) {
    // Не DMA: кадр читает процессор (JPEGDEC)
    s_bufs[i] = (uint8_t *)heap_caps_aligned_alloc(4, pkt, MALLOC_CAP_8BIT);
    if (!s_bufs[i]) {
      freeBufs();
      return false;
    }
  }
  return true;
}
static QueueHandle_t s_freeQ;   // индексы свободных буферов
static QueueHandle_t s_readyQ;  // индексы буферов с принятым FRAME

static volatile int s_pendingRotation = -1;  // CONFIG: применяет render_task
static volatile uint16_t s_W, s_H;

// Счётчики меняют несколько задач → atomic
struct Counters {
  std::atomic<uint32_t> shown{0}, dropped{0}, crcErr{0}, framingErr{0}, rxBytes{0}, shownLastSec{0}, udpLost{0};
  std::atomic<uint32_t> rxFrames{0}, decErr{0}, nackSent{0};  // DIAG: кадров принято / не декодировано / NACK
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

static AsyncUDP s_udp;
static Route s_udpPeer = {ROUTE_UDP, 0, 0};
static std::atomic<uint32_t> s_udpPeerSeenMs{0};
static volatile bool s_netChanged = false;

// Сеть: NVS (задана по USB) важнее secrets.h. Меняет только wifi_task; остальные читают.
static char s_ssid[33], s_pass[65];
static volatile uint8_t s_wifiSource = ESPD_WIFI_SRC_NONE;
static volatile uint8_t s_wifiState = ESPD_WIFI_STOPPED;  // радио включает wifi_task (см. «Wi-Fi и USB»)
static volatile bool s_radioOn = false;      // меняет только wifi_task
static volatile bool s_usbSeen = false;      // HELLO по USB уже был: ПК за кабелем
static volatile bool s_wifiForced = false;   // радио включено командой с ПК — до следующего HELLO по USB
static volatile uint8_t s_wifiReason = 0;
static volatile uint32_t s_selfDisconnectMs = 0;  // когда мы сами разорвали связь (см. onWiFiEvent)

// Команды по USB -> wifi_task (WiFi API и NVS — вне приёма кадров: поиск сетей длится секунды)
struct WifiCmd {
  uint8_t type;  // ESPD_WIFI_SET / GET / SCAN
  EspdWifiSet set;
};
static QueueHandle_t s_wifiQ;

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
    Link::write(enc, m);
  } else if (r.ip) {
    s_udp.writeTo(raw, n, IPAddress(r.ip), r.port);
  }
}

static void sendCaps(const Route &r) {
  EspdCaps c = {};
  c.width = s_W;
  c.height = s_H;
  c.rotation = tft.getRotation();
  // RAW565 — только если полный кадр помещается в буфер (площадь от поворота не зависит)
  bool rawOk = bufPayload() >= (uint32_t)s_W * s_H * 2;
  c.enc_mask = (rawOk ? 1 << ESPD_ENC_RAW565 : 0) | (1 << ESPD_ENC_JPEG);
  c.rx_buffers = NUM_BUFS;
  c.udp_pace = ESPD_UDP_PACE;
  c.max_payload = bufPayload();  // больше буфер не примет: ПК снижает качество JPEG
  strncpy(c.profile, PROFILE_NAME, sizeof(c.profile) - 1);
  strncpy(c.firmware, FW_NAME, sizeof(c.firmware) - 1);
  sendPacket(r, ESPD_CAPS, 0, &c, sizeof(c));
}

static void sendAck(const Route &r, uint16_t frameId, uint8_t status, uint32_t decodeUs) {
  EspdAck a = {frameId, status, (uint8_t)uxQueueMessagesWaiting(s_freeQ), decodeUs};
  sendPacket(r, ESPD_ACK, frameId, &a, sizeof(a));
}

// Битый пакет по USB: сказать ПК сразу, а не молчать (иначе слот окна ACK висит до тайм-аута). p/len — то, что успел
// собрать декодер: заголовок читаем, только если он целиком и с нашей магией
static void sendRxError(const uint8_t *p, size_t len) {
  if (len < sizeof(EspdHdr)) return;  // обрывок: не кадр (шум при старте, хвост после дыры)
  const EspdHdr *h = (const EspdHdr *)p;
  uint16_t fid = 0xFFFF;
  if (h->magic[0] == ESPD_MAGIC0 && h->magic[1] == ESPD_MAGIC1 && h->version == ESPD_VERSION && h->type == ESPD_FRAME)
    fid = h->frame_id;
  s_cnt.nackSent++;
  sendAck(USB_ROUTE, fid, ESPD_ACK_RX_ERROR, 0);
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
  s_cnt.rxFrames++;
  s_bufRoute[idx] = r;
  uint8_t i = idx;
  xQueueSend(s_readyQ, &i, portMAX_DELAY);
}

// Не-FRAME пакеты одинаково для USB и UDP
static void handleControl(const Route &r, const EspdHdr *h, const uint8_t *payload) {
  switch (h->type) {
    case ESPD_HELLO:
      // ПК за кабелем: Wi-Fi не нужен и мешает потоку (поиск точки, прерывания, куча) — wifi_task выключит радио
      if (r.kind == ROUTE_USB) {
        s_usbSeen = true;
        s_wifiForced = false;
      }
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
    case ESPD_WIFI_SET:
    case ESPD_WIFI_GET:
    case ESPD_WIFI_SCAN: {
      // Только по USB: перенастроить сеть платы из самой сети нельзя
      if (r.kind != ROUTE_USB) break;
      WifiCmd c = {};
      c.type = h->type;
      if (h->type == ESPD_WIFI_SET) {
        if (h->len != sizeof(EspdWifiSet)) {
          s_cnt.framingErr++;
          break;
        }
        memcpy(&c.set, payload, sizeof(c.set));
        c.set.ssid[32] = 0;
        c.set.password[64] = 0;
      }
      xQueueSend(s_wifiQ, &c, 0);
      break;
    }
    default:
      s_cnt.framingErr++;
      break;
  }
}

static uint32_t s_rxProcPeakUs;  // за период DIAG: самая долгая обработка порции в rx_task

static void sendDiag() {
  EspdDiag d = {};
  d.frames_rx = s_cnt.rxFrames;
  d.decode_errors = s_cnt.decErr;
  d.nack_sent = s_cnt.nackSent;
  d.rx_proc_peak_us = s_rxProcPeakUs;
  d.min_free_heap = ESP.getMinFreeHeap();
  d.largest_block = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
  d.wifi_state = s_wifiState;
  d.buf_kb = (uint8_t)(bufPayload() / 1024);
  s_rxProcPeakUs = 0;
  sendPacket(USB_ROUTE, ESPD_DIAG, 0, &d, sizeof(d));
  LOG.printf("[diag] rx=%u dec_err=%u nack=%u proc_peak=%uus min_heap=%u largest=%u\n", (unsigned)d.frames_rx,
             (unsigned)d.decode_errors, (unsigned)d.nack_sent, (unsigned)d.rx_proc_peak_us, (unsigned)d.min_free_heap,
             (unsigned)d.largest_block);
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
  sendDiag();
  if (s_udpPeer.ip && now - s_udpPeerSeenMs < 5000) sendPacket(s_udpPeer, ESPD_STATS, 0, &st, sizeof(st));
  LOG.printf("[stats] fps=%.1f shown=%u drop=%u crc=%u frm=%u udp_lost=%u rx=%uKB heap=%u rssi=%d\n",
                 st.fps_x100 / 100.0f, (unsigned)st.frames_shown, (unsigned)st.frames_dropped,
                 (unsigned)st.crc_errors, (unsigned)st.framing_errors, (unsigned)s_cnt.udpLost,
                 (unsigned)(st.rx_bytes / 1024), (unsigned)st.free_heap, s_wifiState == ESPD_WIFI_CONNECTED ? (int)WiFi.RSSI() : 0);
}

// ---------- Приём по последовательному каналу ----------

static void expireAssembly();

static void rxTask(void *) {
  static uint8_t chunk[2048];
  CobsDecoder dec;
  int cur = takeBuffer(true);
  dec.setBuffer(s_bufs[cur], bufPacket());

  uint32_t lastStats = millis();
  for (;;) {
    size_t n = Link::read(chunk, sizeof(chunk), 20);
    s_cnt.rxBytes += n;
    const int64_t procT0 = esp_timer_get_time();
    for (size_t i = 0; i < n; i++) {
      CobsDecoder::Result r = dec.feed(chunk[i]);
      if (r == CobsDecoder::ERROR) {
        s_cnt.framingErr++;
        sendRxError(s_bufs[cur], dec.length());
        continue;
      }
      if (r != CobsDecoder::PACKET) continue;

      const uint8_t *p = s_bufs[cur];
      size_t len = dec.length();
      if (!validPacket(p, len)) {
        s_cnt.framingErr++;
        sendRxError(p, len);
        continue;
      }
      if (!crcOk(p, len)) {
        s_cnt.crcErr++;
        sendRxError(p, len);
        continue;
      }
      const EspdHdr *h = (const EspdHdr *)p;
      if (h->type == ESPD_FRAME) {
        pushFrame(cur, USB_ROUTE);
        cur = takeBuffer(true);
        dec.setBuffer(s_bufs[cur], bufPacket());
      } else {
        handleControl(USB_ROUTE, h, p + sizeof(EspdHdr));
      }
    }
    if (n) {
      const uint32_t procUs = (uint32_t)(esp_timer_get_time() - procT0);
      if (procUs > s_rxProcPeakUs) s_rxProcPeakUs = procUs;
    }

    expireAssembly();
    uint32_t now = millis();
    if (now - lastStats >= 1000) {
      sendStats(now, now - lastStats);
      lastStats = now;
    }
  }
}

// ---------- Приём по Wi-Fi UDP ----------

// Сборка фрагментированного кадра. Меняют колбэк AsyncUDP и rx_task (тайм-аут) — под мьютексом.
// Тайм-аут обязателен: если последний кадр сессии потерял фрагмент, сборка держала буфер вечно —
// оставшихся двух не хватало, и следующий поток (в т. ч. по serial) терял каждый второй кадр.
struct Assembly {
  int idx = -1;
  uint16_t fid;
  uint8_t cnt, got;
  uint32_t total;
  uint32_t lastMs;  // время последнего фрагмента
  Route route;
  uint32_t mask[8];  // принятые фрагменты, до 256
};
static Assembly s_asm;
static SemaphoreHandle_t s_asmMutex;
static constexpr uint32_t ASM_TIMEOUT_MS = 500;

static void dropAssembly() {
  if (s_asm.idx < 0) return;
  s_cnt.udpLost++;
  sendAck(s_asm.route, s_asm.fid, ESPD_ACK_DROPPED, 0);  // ПК сразу освободит окно
  releaseBuffer(s_asm.idx);
  s_asm.idx = -1;
}

static void expireAssembly() {
  if (s_asm.idx < 0) return;  // чтение без мьютекса — только подсказка, решение — под ним
  xSemaphoreTake(s_asmMutex, portMAX_DELAY);
  if (s_asm.idx >= 0 && millis() - s_asm.lastMs > ASM_TIMEOUT_MS) dropAssembly();
  xSemaphoreGive(s_asmMutex);
}

static void onFragment(const EspdHdr *h, const uint8_t *payload, const Route &r) {
  // Новый кадр — незавершённый предыдущий потерян
  if (s_asm.idx < 0 || h->frame_id != s_asm.fid) {
    dropAssembly();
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
    s_asm.route = r;
    memset(s_asm.mask, 0, sizeof(s_asm.mask));
    memcpy(s_bufs[idx], h, sizeof(EspdHdr));
  }
  uint32_t off = (uint32_t)h->frag_idx * ESPD_UDP_FRAG;
  if (h->frag_idx >= s_asm.cnt || off + h->len > bufPayload() ||
      (h->frag_idx + 1 < s_asm.cnt && h->len != ESPD_UDP_FRAG)) {
    s_cnt.framingErr++;
    return;
  }
  s_asm.lastMs = millis();
  uint32_t bit = 1u << (h->frag_idx & 31);
  uint32_t &word = s_asm.mask[h->frag_idx >> 5];
  if (word & bit) return;  // дубликат
  word |= bit;
  memcpy(s_bufs[s_asm.idx] + sizeof(EspdHdr) + off, payload, h->len);
  s_asm.got++;
  if (h->frag_idx + 1 == s_asm.cnt) s_asm.total = off + h->len;

  if (s_asm.got == s_asm.cnt) {
    EspdHdr *fh = (EspdHdr *)s_bufs[s_asm.idx];
    fh->len = s_asm.total;
    fh->frag_idx = 0;
    fh->frag_cnt = 1;
    pushFrame(s_asm.idx, r);
    s_asm.idx = -1;
  }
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
  xSemaphoreTake(s_asmMutex, portMAX_DELAY);
  onFragment(h, payload, r);
  xSemaphoreGive(s_asmMutex);
}

// Коды отключения ESP-IDF (wifi_err_reason_t) -> что показать пользователю
static uint8_t stateForReason(uint8_t reason) {
  switch (reason) {
    case 201:  // NO_AP_FOUND
    case 210:  // NO_AP_FOUND_W_COMPATIBLE_SECURITY
    case 211:  // NO_AP_FOUND_IN_AUTHMODE_THRESHOLD
    case 212:  // NO_AP_FOUND_IN_RSSI_THRESHOLD
      return ESPD_WIFI_NO_AP;
    case 2:    // AUTH_EXPIRE
    case 15:   // 4WAY_HANDSHAKE_TIMEOUT — почти всегда неверный пароль WPA2
    case 202:  // AUTH_FAIL
    case 204:  // HANDSHAKE_TIMEOUT
      return ESPD_WIFI_AUTH_FAIL;
    default:
      return ESPD_WIFI_DISCONNECTED;
  }
}

static void onWiFiEvent(WiFiEvent_t event, WiFiEventInfo_t info) {
  switch (event) {
    case ARDUINO_EVENT_WIFI_STA_GOT_IP:
      s_wifiState = ESPD_WIFI_CONNECTED;
      s_wifiReason = 0;
      LOG.printf("[wifi] IP %s, RSSI %d, канал %d\n", WiFi.localIP().toString().c_str(), (int)WiFi.RSSI(),
                     (int)WiFi.channel());
      MDNS.end();
      if (MDNS.begin(HOSTNAME)) MDNS.addService("espdisp", "udp", ESPD_UDP_PORT);
      s_netChanged = true;
      break;
    case ARDUINO_EVENT_WIFI_STA_DISCONNECTED: {
      if (s_wifiState == ESPD_WIFI_STOPPED) break;  // радио остановили мы сами
      uint8_t reason = info.wifi_sta_disconnected.reason;
      uint8_t st = stateForReason(reason);
      // Наш же WiFi.disconnect() перед новой попыткой даёт ASSOC_LEAVE (8) или 36 — не ошибка связи
      if (st == ESPD_WIFI_DISCONNECTED && millis() - s_selfDisconnectMs < 1000) break;
      // «Нет сети»/«неверный пароль» после потери связи (роутер перезагружается) — это просто обрыв
      if (s_wifiState == ESPD_WIFI_CONNECTED || s_wifiState == ESPD_WIFI_DISCONNECTED) {
        if (st != ESPD_WIFI_AUTH_FAIL) st = ESPD_WIFI_DISCONNECTED;
      }
      // Идёт попытка: разрыв прежней связи (смена сети) — не ошибка; показываем только «нет сети»/«пароль»
      if (s_wifiState == ESPD_WIFI_CONNECTING && st == ESPD_WIFI_DISCONNECTED) st = ESPD_WIFI_CONNECTING;
      if (s_wifiSource != ESPD_WIFI_SRC_NONE) s_wifiState = st;
      if (reason != s_wifiReason) LOG.printf("[wifi] отключено, причина %u\n", reason);
      s_wifiReason = reason;
      s_netChanged = true;
      break;
    }
    default:
      break;
  }
}

static void sendWifiStatus() {
  EspdWifiStatus w = {};
  w.state = s_wifiState;
  w.source = s_wifiSource;
  w.reason = s_wifiReason;
  if (s_wifiState == ESPD_WIFI_CONNECTED) {
    w.rssi = (int8_t)WiFi.RSSI();
    w.channel = (uint8_t)WiFi.channel();
    w.ip = (uint32_t)WiFi.localIP();
  }
  memcpy(w.ssid, s_ssid, sizeof(w.ssid));  // s_ssid[33] всегда с нулём в конце
  sendPacket(USB_ROUTE, ESPD_WIFI_STATUS, 0, &w, sizeof(w));
}

// Сеть: NVS (задана по USB) -> include/secrets.h -> нет
static void loadCredentials(Preferences &prefs) {
  s_ssid[0] = s_pass[0] = 0;
  s_wifiSource = ESPD_WIFI_SRC_NONE;
  if (prefs.isKey("ssid") && prefs.getString("ssid", s_ssid, sizeof(s_ssid)) > 0 && s_ssid[0]) {
    prefs.getString("pass", s_pass, sizeof(s_pass));
    s_wifiSource = ESPD_WIFI_SRC_NVS;
    return;
  }
#if HAVE_SECRETS
  strncpy(s_ssid, WIFI_SSID, sizeof(s_ssid) - 1);
  strncpy(s_pass, WIFI_PASSWORD, sizeof(s_pass) - 1);
  s_wifiSource = ESPD_WIFI_SRC_SECRETS;
#endif
}

static uint32_t s_lastAttemptMs;

static void connectNow() {
  s_selfDisconnectMs = millis();
  WiFi.disconnect(false, false);  // прервать текущую попытку/связь, радио не выключать
  s_lastAttemptMs = millis();
  if (s_wifiSource == ESPD_WIFI_SRC_NONE) {
    s_wifiState = ESPD_WIFI_OFF;
    LOG.println("[wifi] сеть не задана — задайте по USB: python -m espdisp.wifi --port COMx");
    s_netChanged = true;
    return;
  }
  s_wifiState = ESPD_WIFI_CONNECTING;
  s_wifiReason = 0;
  WiFi.begin(s_ssid, s_pass[0] ? s_pass : nullptr);
  // Мощность по умолчанию 11 дБм: пики тока на полной (19.5 дБм) просаживают питание платы
  WiFi.setTxPower(ESPD_WIFI_TX_POWER);
  LOG.printf("[wifi] подключение к '%s' (%s)\n", s_ssid, s_wifiSource == ESPD_WIFI_SRC_NVS ? "NVS" : "secrets.h");
  s_netChanged = true;
}

static void doScan() {
  // Пока плата безуспешно подключается, поиск занят попытками — остановить их на время поиска
  bool resume = s_wifiState != ESPD_WIFI_CONNECTED && s_wifiSource != ESPD_WIFI_SRC_NONE;
  if (resume) {
    s_selfDisconnectMs = millis();
    WiFi.disconnect(false, false);
  }
  int n = WiFi.scanNetworks(false, false);
  LOG.printf("[wifi] поиск сетей: %d\n", n);
  if (n <= 0) {
    EspdWifiScanResult r = {};
    r.flags = ESPD_SCAN_LAST | ESPD_SCAN_EMPTY;
    sendPacket(USB_ROUTE, ESPD_WIFI_SCAN_RESULT, 0, &r, sizeof(r));
  } else {
    int cnt = min(n, 30);
    for (int i = 0; i < cnt; i++) {
      EspdWifiScanResult r = {};
      r.index = i;
      r.count = cnt;
      r.flags = i + 1 == cnt ? ESPD_SCAN_LAST : 0;
      r.rssi = (int8_t)WiFi.RSSI(i);
      r.channel = (uint8_t)WiFi.channel(i);
      r.secure = WiFi.encryptionType(i) != WIFI_AUTH_OPEN;
      strncpy(r.ssid, WiFi.SSID(i).c_str(), sizeof(r.ssid) - 1);
      sendPacket(USB_ROUTE, ESPD_WIFI_SCAN_RESULT, 0, &r, sizeof(r));
    }
  }
  WiFi.scanDelete();
  if (resume) connectNow();
}

// ---------- Wi-Fi и USB ----------
// Радио и работа по USB мешают друг другу: после загрузки или потери связи плата ищет точку доступа (WiFi.begin раз
// в 5–10 с — сканирование всех каналов на ядре 0, где работает rx_task), занимает кучу и прерывания. Поэтому:
//   * после включения ждём HELLO по USB ESPD_WIFI_BOOT_WAIT_MS: пришёл — ПК за кабелем, радио не включаем;
//     не пришёл — плата питается отдельно, Wi-Fi стартует как раньше;
//   * HELLO по USB позже (ПК подключился к уже работающей плате) радио выключает полностью (WIFI_MODE_NULL —
//     куча и прерывания освобождаются);
//   * по требованию: WIFI_SET с флагом START (а также настройка сети или поиск сетей) включает радио до следующего
//     HELLO по USB, с флагом STOP — выключает и не даёт включиться само.
#ifndef ESPD_WIFI_BOOT_WAIT_MS
#define ESPD_WIFI_BOOT_WAIT_MS 3000
#endif
static bool s_udpUp = false;

static void radioStart(Preferences &prefs) {
  LOG.printf("[wifi] радио включается, heap=%u largest=%u\n", (unsigned)ESP.getFreeHeap(),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(HOSTNAME);
  WiFi.setSleep(false);         // без power save: меньше задержка и потери
  WiFi.setAutoReconnect(false); // переподключаемся сами (ниже): встроенное сдаётся после долгой пропажи AP
  if (!s_udpUp && s_udp.listen(ESPD_UDP_PORT)) {
    s_udp.onPacket(onUdp);
    s_udpUp = true;
  }
  s_radioOn = true;
  loadCredentials(prefs);
  connectNow();
}

static void radioStop() {
  s_selfDisconnectMs = millis();
  s_wifiState = ESPD_WIFI_STOPPED;
  s_wifiReason = 0;
  MDNS.end();
  xSemaphoreTake(s_asmMutex, portMAX_DELAY);
  dropAssembly();  // недособранный кадр UDP: ПК получит ACK и освободит слот
  xSemaphoreGive(s_asmMutex);
  s_udp.close();
  s_udpUp = false;
  s_udpPeer.ip = 0;
  WiFi.disconnect(true, false);
  WiFi.mode(WIFI_OFF);
  s_radioOn = false;  // только теперь: rx_task растит буферы, когда память Wi-Fi уже освобождена
  s_netChanged = true;
  LOG.printf("[wifi] радио выключено, heap=%u largest=%u\n", (unsigned)ESP.getFreeHeap(),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
}

static void wifiTask(void *) {
  Preferences prefs;
  prefs.begin("espdisp", false);
  WiFi.persistent(false);  // сеть храним сами (NVS "espdisp"), не в конфиге Wi-Fi ESP-IDF
  WiFi.onEvent(onWiFiEvent);
  loadCredentials(prefs);  // сразу: WIFI_GET по USB показывает сохранённую сеть и при выключенном радио

  for (;;) {
    WifiCmd c;
    if (xQueueReceive(s_wifiQ, &c, pdMS_TO_TICKS(200)) == pdTRUE) {
      if (c.type == ESPD_WIFI_GET) {
        sendWifiStatus();
      } else if (c.type == ESPD_WIFI_SET && (c.set.flags & ESPD_WIFI_STOP)) {
        s_wifiForced = false;
        s_usbSeen = true;  // выключено намеренно: само не включится
        if (s_radioOn) radioStop();
        sendWifiStatus();
      } else {
        // START, настройка сети, поиск — всё это требует радио
        s_wifiForced = true;
        if (!s_radioOn) radioStart(prefs);
        if (!s_radioOn) {
          sendWifiStatus();  // радио не включилось (нет памяти) — ПК увидит состояние «выключено»
        } else if (c.type == ESPD_WIFI_SCAN) {
          doScan();
        } else if (c.set.flags & ESPD_WIFI_START) {
          sendWifiStatus();
        } else {
          if (c.set.flags & ESPD_WIFI_FORGET) {
            prefs.remove("ssid");
            prefs.remove("pass");
            LOG.println("[wifi] сеть из NVS стёрта");
          } else {
            prefs.putString("ssid", c.set.ssid);
            prefs.putString("pass", c.set.password);
            LOG.printf("[wifi] новая сеть '%s' сохранена в NVS\n", c.set.ssid);
          }
          loadCredentials(prefs);
          connectNow();
          sendWifiStatus();
        }
      }
    }

    const bool want = s_wifiForced || (!s_usbSeen && millis() >= ESPD_WIFI_BOOT_WAIT_MS);
    if (want && !s_radioOn) radioStart(prefs);
    else if (!want && s_radioOn) radioStop();

    // Переподключение: нет связи — новая попытка (роутер перезагрузился, ушли из зоны, неверный пароль).
    // Идущей попытке даём 10 с (WPA3/медленный DHCP), после ошибки — повтор через 5 с.
    uint32_t wait = s_wifiState == ESPD_WIFI_CONNECTING ? 10000 : 5000;
    if (s_radioOn && s_wifiSource != ESPD_WIFI_SRC_NONE && s_wifiState != ESPD_WIFI_CONNECTED &&
        millis() - s_lastAttemptMs > wait) {
      connectNow();
    }
  }
}

// ---------- Вывод ----------

static uint8_t frameScale(const EspdHdr *h) { return h->flags & ESPD_FRAME_SCALE_MASK; }

// Пикселей экрана из n пикселей кадра: ×2^s
static uint32_t scaledLen(uint32_t n, uint8_t s) { return n << s; }

// Кадр (с учётом растяжения) помещается в экран
static bool fitsScreen(const EspdHdr *h) {
  uint8_t s = frameScale(h);
  return h->x + scaledLen(h->w, s) <= s_W && h->y + scaledLen(h->h, s) <= s_H;
}

// Вывести w×h пикселей (RGB565 big-endian, шаг строки stride), растянув в 2^s раз повтором пикселей:
// строка расширяется в s_line и пишется 2^s раз. Вызывать между startWrite/endWrite; синхронно.
// stride > w — правая полоса JPEGDEC, когда ширина кадра не кратна MCU (120 px при MCU 16)
static constexpr int SCALE_LINE_PX = 240;  // ширина экрана, px
static uint16_t s_line[SCALE_LINE_PX];
static void pushScaled(int x, int y, int w, int h, int stride, const uint16_t *px, uint8_t s) {
  if (!s && stride == w) {
    tft.pushImage(x, y, w, h, (const lgfx::swap565_t *)px);
    return;
  }
  const int k = 1 << s, lw = w << s;
  tft.setAddrWindow(x, y, lw, h << s);
  for (int r = 0; r < h; r++, px += stride) {
    uint16_t *d = s_line;
    for (int c = 0; c < w; c++) {
      uint16_t v = px[c];
      for (int i = 0; i < k; i++) *d++ = v;
    }
    for (int i = 0; i < k; i++) tft.writePixels((const lgfx::swap565_t *)s_line, lw);
  }
}

// Декодер JPEG: экземпляр JPEGDEC (~17 КБ) и место картинки на экране
struct Dec {
  JPEGDEC jpeg;
  int x, y;
  uint8_t scale;  // FRAME.flags: растяжение в 2^scale раз
};
static Dec s_dec;

static int jpegDraw(JPEGDRAW *d) {
  const Dec *dec = (const Dec *)d->pUser;
  const uint8_t s = dec->scale;
  if (s) {  // растяжение синхронное: половина буфера JPEGDEC свободна сразу
    pushScaled(dec->x + (d->x << s), dec->y + (d->y << s), d->iWidthUsed, d->iHeight, d->iWidth, d->pPixels, s);
    return 1;
  }
  tft.pushImageDMA(dec->x + d->x, dec->y + d->y, d->iWidthUsed, d->iHeight, (const lgfx::swap565_t *)d->pPixels);
  return 1;
}

// Открыть JPEG шириной w; высоту — getHeight()
static bool openJpeg(Dec &d, const uint8_t *p, uint32_t len, int w) {
  if (!d.jpeg.openRAM((uint8_t *)p, len, jpegDraw)) return false;
  if (d.jpeg.getWidth() != w) {
    d.jpeg.close();
    return false;
  }
  d.jpeg.setPixelType(RGB565_BIG_ENDIAN);
  d.jpeg.setUserPointer(&d);  // после openRAM: он обнуляет состояние
  return true;
}

static bool decodeOpened(Dec &d, int x, int y, uint8_t s) {
  d.jpeg.setDither(ESPD_DITHER, x, y);  // после openRAM (он обнуляет состояние); фаза узора — как у rgb565() страницы
  d.x = x;
  d.y = y;
  d.scale = s;
  tft.startWrite();
  int ok = d.jpeg.decode(0, 0, JPEG_USES_DMA);
  tft.endWrite();
  d.jpeg.close();
  return ok == 1;
}

static bool renderFrame(const EspdHdr *h, const uint8_t *payload) {
  const uint8_t s = frameScale(h);
  if (!h->w || !h->h || s > ESPD_FRAME_SCALE_MAX || !fitsScreen(h) || scaledLen(h->w, s) > SCALE_LINE_PX)
    return false;
  if (h->enc == ESPD_ENC_RAW565) {
    if (h->len != (uint32_t)h->w * h->h * 2) return false;
    tft.startWrite();
    if (s) {
      pushScaled(h->x, h->y, h->w, h->h, h->w, (const uint16_t *)payload, s);
    } else {
      tft.pushImageDMA(h->x, h->y, h->w, h->h, (const lgfx::swap565_t *)payload);
      while (tft.dmaBusy()) vTaskDelay(1);  // отдать CPU приёму, пока идёт DMA
    }
    tft.endWrite();
    return true;
  }
  Dec &a = s_dec;
  if (h->enc == ESPD_ENC_JPEG) {
    if (!openJpeg(a, payload, h->len, h->w)) return false;
    if (a.jpeg.getHeight() != h->h) {
      a.jpeg.close();
      return false;
    }
    return decodeOpened(a, h->x, h->y, s);
  }
  return false;
}

static void drawSplash() {
  const int ts = 2;  // масштаб шрифта (строки — в единицах 12 px × ts)
  auto line = [ts](int y12) { tft.setCursor(4 * ts, y12 * ts); };
  tft.fillScreen((uint16_t)0x0000);
  tft.setTextColor((uint16_t)0x07FF);
  tft.setTextSize(ts);
  line(4);
  tft.print(FW_NAME);
  tft.setTextColor((uint16_t)0xFFFF);
  line(18);
  tft.printf("%s", PROFILE_NAME);
  line(30);
  tft.printf("%ux%u rot %d", s_W, s_H, tft.getRotation());
  tft.setTextColor((uint16_t)0xFFE0);
  line(46);
  tft.print(LINK_NAME ": COM / waiting");
  line(58);
  switch (s_wifiState) {
    case ESPD_WIFI_CONNECTED: tft.printf("WiFi: %s", WiFi.localIP().toString().c_str()); break;
    case ESPD_WIFI_OFF: tft.print("WiFi: not set (" LINK_NAME ")"); break;
    case ESPD_WIFI_STOPPED: tft.print("WiFi: off"); break;
    case ESPD_WIFI_NO_AP: tft.printf("WiFi: no %.12s", s_ssid); break;
    case ESPD_WIFI_AUTH_FAIL: tft.print("WiFi: bad password"); break;
    default: tft.printf("WiFi: %.14s...", s_ssid); break;
  }
  line(70);
  tft.print(HOSTNAME ".local:5005");
}

static void applyRotation(int rot) {
  tft.setRotation(rot);
  s_W = tft.width();
  s_H = tft.height();
  tft.fillScreen((uint16_t)0x0000);
  sendCaps(s_configRoute);
}

// Поворот из CONFIG — и в паузе, и перед каждым кадром: при упоре в декод очередь кадров не пустеет,
// и поворот, применяемый только в паузе, не срабатывал бы до остановки потока
static bool applyPendingRotation() {
  int rot = s_pendingRotation;
  if (rot < 0) return false;
  s_pendingRotation = -1;
  applyRotation(rot);
  return true;
}

static void renderTask(void *) {
  uint32_t lastFrameMs = 0;
  for (;;) {
    uint8_t idx;
    if (xQueueReceive(s_readyQ, &idx, pdMS_TO_TICKS(100)) != pdTRUE) {
      applyPendingRotation();
      // Нет потока 2 с — показать заставку с актуальным адресом
      if (s_netChanged && millis() - lastFrameMs > 2000) {
        s_netChanged = false;
        drawSplash();
      }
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
    // Кадр, закодированный под прежний поворот (поворот мог примениться и в паузе), не помещается
    // в экран — сброс, а не ошибка декода
    applyPendingRotation();
    if (!fitsScreen(h)) {
      s_cnt.dropped++;
      sendAck(s_bufRoute[idx], h->frame_id, ESPD_ACK_DROPPED, 0);
      releaseBuffer(idx);
      continue;
    }
    int64_t t0 = esp_timer_get_time();
    bool ok = renderFrame(h, s_bufs[idx] + sizeof(EspdHdr));
    uint32_t us = (uint32_t)(esp_timer_get_time() - t0);
    uint16_t fid = h->frame_id;
    Route r = s_bufRoute[idx];
    releaseBuffer(idx);
    lastFrameMs = millis();
    if (ok) s_cnt.shown++;
    else s_cnt.decErr++;
    sendAck(r, fid, ok ? ESPD_ACK_OK : ESPD_ACK_DECODE_ERROR, us);
  }
}

// ---------- Старт ----------

static int uartVprintf(const char *fmt, va_list ap) {
  char b[200];
  int n = vsnprintf(b, sizeof(b), fmt, ap);
  LOG.write((const uint8_t *)b, min(n, (int)sizeof(b) - 1));
  return n;
}

// Ошибка старта: в лог и на экран
static void fatal(const char *fmt, ...) {
  char b[160];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(b, sizeof(b), fmt, ap);
  va_end(ap);
  LOG.printf("[err] %s\n", b);
  tft.setTextColor((uint16_t)0xF800, (uint16_t)0x0000);
  tft.setCursor(4, s_H - 40);
  tft.print(b);
}

void setup() {
  LOG.begin(115200);
  esp_log_set_vprintf(uartVprintf);  // ESP-IDF лог — только в UART логов, не в канал данных

  tft.init();
  tft.setRotation(PROFILE_ROTATION);
  s_W = tft.width();
  s_H = tft.height();
  drawSplash();

  // Канал — до буферов кадров: его кольцу приёма нужен непрерывный блок, а после буферов
  // без PSRAM остаётся с кусками поменьше
  if (!Link::begin(16384)) {
    fatal(LINK_NAME " link init failed");
    return;
  }
  s_freeQ = xQueueCreate(NUM_BUFS, 1);
  s_readyQ = xQueueCreate(NUM_BUFS, 1);
  if (!allocBufs(BUF_PAYLOAD)) {
    fatal("no RAM for frame buffers (%u B x %d), heap=%u, largest=%u", (unsigned)bufPacket(), NUM_BUFS,
          (unsigned)ESP.getFreeHeap(), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA));
    return;
  }
  for (uint8_t i = 0; i < NUM_BUFS; i++) xQueueSend(s_freeQ, &i, 0);
  s_asmMutex = xSemaphoreCreateMutex();  // до rx_task: он проверяет тайм-аут сборки UDP
  xTaskCreate(rxTask, "rx", 4096, nullptr, 5, nullptr);
  xTaskCreate(renderTask, "render", 6144, nullptr, 4, nullptr);
  s_wifiQ = xQueueCreate(4, sizeof(WifiCmd));
  xTaskCreate(wifiTask, "wifi", 6144, nullptr, 2, nullptr);
  LOG.printf("[%s] %s %ux%u, буферы %u×%u Б, heap=%u (largest %u))\n", FW_NAME, PROFILE_NAME, s_W, s_H,
             NUM_BUFS, (unsigned)bufPacket(), (unsigned)ESP.getFreeHeap(),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
}

void loop() { vTaskDelete(nullptr); }
