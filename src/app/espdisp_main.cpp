// ============================================================
// espdisp — приёмник потока кадров с ПК (протокол ESPD v2) по последовательному каналу и Wi-Fi UDP
// Пара на ПК: host/espdisp (python -m espdisp --port COMx | --host espdisp.local)
// Платы (выбор при сборке):
//   ESP32-C6 + ST7735 (по умолчанию): канал — USB Serial/JTAG, логи — UART0
//   -DESPD_BOARD_ESP32_TFT35: ESP32-WROOM-32 + 3.5" 320×480 ILI9486 (docs/tft35_esp32.md):
//     канал — UART0 через CP2102 (ESPD_UART_BAUD), логи — UART1 TX на PIN_LOG_TX
//   -DESPD_BOARD_C6_TFT35: ESP32-C6 + тот же шилд на PARLIO (docs/c6_migration.md): канал — USB Serial/JTAG,
//     логи — UART0; вывод — полосами на всю ширину (display/tft35_parlio.hpp), окно один раз на кадр
//
// rx_task (prio 5):  serial -> COBS -> пакет -> CRC -> FRAME в очередь / ответы на HELLO, PING, CONFIG
// onUdp (AsyncUDP):  датаграмма -> CRC -> сборка фрагментов FRAME в буфер -> очередь / ответы
// render_task (4):   самый свежий кадр -> RAW: DMA, JPEG: JPEGDEC + ping-pong DMA -> ACK тем же маршрутом
//   Два ядра (ESP32): render_task на ядре 1 только декодирует в ping-pong половины буфера JPEGDEC;
//   out_task (2, ядро 0) выводит их на шину и шлёт ACK. Шилд 3.5": вывод — свой DMA (display/tft35_dma.hpp,
//   ~7 мс ЦП на кадр); у LovyanGFX ЦП ждал каждую 128-байтную порцию (~37 мс на кадр).
//   Кадр из двух JPEG (ESPD_ENC_JPEG_SPLIT): верх декодирует render_task (ядро 1), низ — dec_task (1, ядро 0)
// wifi_task (2):     сеть из NVS (задаётся по USB: WIFI_SET) или include/secrets.h; поиск сетей; переподключение
// Буферы: ESPD_NUM_BUFS приёмных по ESPD_BUF_PAYLOAD (serial держит 1, сборка UDP 1, render 1, свежий кадр
// в очереди 1); CAPS.max_payload = размер буфера — больший кадр ПК сжимает сильнее. -DESPD_NO_WIFI — без Wi-Fi.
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

#if !defined(ESPD_NO_WIFI)  // -DESPD_NO_WIFI — собрать без Wi-Fi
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
#define HAVE_WIFI 1
#ifndef ESPD_WIFI_TX_POWER
#define ESPD_WIFI_TX_POWER WIFI_POWER_11dBm
#endif
#else
#define HAVE_WIFI 0
#endif

#include "proto.h"
#include "proto/cobs.h"

#if defined(ESPD_BOARD_ESP32_TFT35)
#include "board_pins_esp32.h"
#include "display/lgfx_tft35.hpp"
#include "display/tft35_dma.hpp"
#include "transport/uart_link.h"
#define USE_TFT35_DMA 1
namespace Link = UartLink;
static LGFX_TFT35 tft(Tft35Panel::ILI9486);
static const char *const PROFILE_NAME = "ili9486_320x480";
static constexpr uint8_t PROFILE_ROTATION = 1;  // альбомная 480×320
#define LOG Serial1  // UART0 занят каналом данных
#define LINK_NAME "UART"
// CP2102 на плате держит только скорости из своей таблицы: 1.5 Мбод — максимум (2 Мбод драйвер подменяет медленной)
#ifndef ESPD_UART_BAUD
#define ESPD_UART_BAUD 1500000
#endif
#elif defined(ESPD_BOARD_C6_TFT35)
#include "display/lgfx_tft35_c6.hpp"
#include "display/tft35_parlio.hpp"
#include "transport/usb_jtag_link.h"
namespace Link = UsbJtagLink;
static LGFX_TFT35_C6 tft;
static const char *const PROFILE_NAME = "ili9486_320x480";
static constexpr uint8_t PROFILE_ROTATION = 3;  // альбомная 480×320, перевёрнута на 180° относительно WROOM
#define LOG Serial0
#define LINK_NAME "USB"
#else
#include "display/lgfx_st7735.hpp"
#include "transport/usb_jtag_link.h"
namespace Link = UsbJtagLink;
static LGFX_ST7735 tft;
static const char *const PROFILE_NAME = DISPLAY_PROFILE.name;
static constexpr uint8_t PROFILE_ROTATION = DISPLAY_PROFILE.rotation;
#define LOG Serial0
#define LINK_NAME "USB"
#endif

// 0.7: растяжение ×1.5 (ESPD_FRAME_SCALE_3_2, только ESP32-C6 + шилд 3.5"); 0.6: ESPD_ENC_JPEG_SPLIT — кадр из двух
// JPEG; 0.5: FRAME.flags — растяжение ×2/×4
#define FW_NAME "espdisp 0.7"
// Растяжение ×1.5 умеет только вывод полосами tft35_parlio.hpp
#if defined(ESPD_BOARD_C6_TFT35)
static constexpr bool HAVE_SCALE_3_2 = true;
#else
static constexpr bool HAVE_SCALE_3_2 = false;
#endif
#define HOSTNAME "espdisp"

// Число и размер приёмных буферов — под RAM чипа (флаги сборки в platformio.ini)
#ifndef ESPD_NUM_BUFS
#define ESPD_NUM_BUFS 4
#endif
#ifndef ESPD_BUF_PAYLOAD
#define ESPD_BUF_PAYLOAD (132 * 162 * 2)  // полный кадр GRAM ST7735 в RGB565
#endif
#ifndef ESPD_UDP_PACE
#define ESPD_UDP_PACE 0  // CAPS.udp_pace: темп фрагментов UDP для ПК, 0 — без пауз
#endif
static constexpr int NUM_BUFS = ESPD_NUM_BUFS;
// Малый размер — с Wi-Fi: радио нужно ≥ ~60 КБ свободной кучи. -DESPD_BUF_PAYLOAD_USB=N — большой размер для работы
// по USB, когда радио остановлено (кадр при q40 бывает больше 18 КБ — тогда ПК его не мог отправить вовсе):
// плата переходит на него после HELLO по USB и возвращается к малому перед включением Wi-Fi (см. serviceBufResize)
static constexpr uint32_t BUF_PAYLOAD_SMALL = ESPD_BUF_PAYLOAD;
#if defined(ESPD_BUF_PAYLOAD_USB) && !defined(ESPD_NO_WIFI)
#define HAVE_BUF_RESIZE 1
static constexpr uint32_t BUF_PAYLOAD_USB = ESPD_BUF_PAYLOAD_USB;
static_assert(ESPD_BUF_PAYLOAD_USB >= ESPD_BUF_PAYLOAD && ESPD_BUF_PAYLOAD_USB <= ESPD_MAX_PAYLOAD, "ESPD_BUF_PAYLOAD_USB вне допустимого");
#else
#define HAVE_BUF_RESIZE 0
#endif
static volatile uint32_t s_bufPayload = BUF_PAYLOAD_SMALL;  // текущий размер payload буфера (меняет только rx_task)
static inline uint32_t bufPayload() { return s_bufPayload; }
static inline uint32_t bufPacket() { return sizeof(EspdHdr) + s_bufPayload + ESPD_CRC_SIZE; }
#if HAVE_BUF_RESIZE
// Режим «USB»: на первый HELLO по USB плата один раз перезагружается (метка в RTC переживает программный сброс) и
// стартует с чистой кучей: без радио, с буферами кадров максимального размера (до BUF_PAYLOAD_USB, сколько влезет с
// запасом кучи). Вырастить буферы на ходу после работы Wi-Fi не выходит — куча раздроблена (3 × 28 КБ уже не
// помещались, 24 КБ — да). Wi-Fi по команде сжимает буферы на месте (serviceBufResize) и включает радио.
enum : uint8_t { BUF_REQ_NONE = 0, BUF_REQ_SHRINK = 2 };
static volatile uint8_t s_bufReq = BUF_REQ_NONE;  // просьба вернуть малые буферы: выполняет rx_task
static volatile uint32_t s_bufReqMs;
static SemaphoreHandle_t s_bufDone;               // rx_task закончил смену (успешно или нет)
// DIAG.buf_flags: бит 0 — не хватило памяти, бит 1 — не дождались смены, бит 2 — буферы сжаты, бит 3 — режим USB
static volatile uint8_t s_bufFlags = 0, s_bufLargestKb = 0;
static bool s_usbMode = false;                    // загружены в режиме USB: большие буферы, радио не стартует
static RTC_NOINIT_ATTR uint32_t s_rtcMode;
static constexpr uint32_t RTC_MODE_USB = 0x55534221;
// Куча, которую оставляем после больших буферов (стеки, очереди, UART; в режиме USB больше ничего не растёт)
static constexpr uint32_t USB_HEAP_RESERVE = 32 * 1024;
#endif
// Минимум 3: serial держит 1 + окно ПК в 2 кадра (приём/сборка и показ)
static_assert(NUM_BUFS >= 3, "ESPD_NUM_BUFS: нужно не меньше 3 буферов");
static_assert(BUF_PAYLOAD_SMALL >= ESPD_UDP_FRAG && BUF_PAYLOAD_SMALL <= ESPD_MAX_PAYLOAD, "ESPD_BUF_PAYLOAD вне допустимого");

// Конвейер «декод на ядре 1 -> вывод на ядре 0» (только на двухъядерных чипах: на C6/C3 вывод по SPI
// и так идёт DMA параллельно с декодом). Полосы — две половины буфера JPEGDEC (JPEG_USES_DMA, до 1024 пикселей),
// без копирования: свои буферы полос (16 КБ) отнимали у Wi-Fi память — плата падала при подключении к AP
#if portNUM_PROCESSORS > 1
#define OUT_PIPELINE 1
#else
#define OUT_PIPELINE 0
#endif
// Два декодера (кадр ESPD_ENC_JPEG_SPLIT) — только с конвейером вывода: оба кладут полосы в одну очередь out_task
#define DUAL_DECODE OUT_PIPELINE

// Замер этапов (при OUT_PIPELINE; на ESPD_BOARD_C6_TFT35 — 1 и 2), время в ACK: 0 — медленный этап (как обычно); 1 — чистый декод, полосы
// не выводятся (экран не меняется); 2 — чистое время вывода полос (CPU out_task, без ожиданий);
// 3 / 4 — кадр из двух JPEG: декод верха (ядро 1) / низа (ядро 0), с выводом
// 1 — дизер при декоде JPEG в RGB565 (нужен патченный JPEGDEC с setDither: lib_patched/, env:espdisp_c6_tft35);
// 0 — стоковое усечение младших битов
#ifndef ESPD_DITHER
#define ESPD_DITHER 0
#endif
// 1 — вывод 555: у каждого пикселя младший бит G — копия старшего, как панель расширяет R и B до 6 бит. Зелёный
// 5 бит, серый без оттенка, ступени всех каналов в одних местах. CAPS объявляет ESPD_CAPS_555 (страница шлёт
// данные на сетке 555 без дизера). Только ESP32-C6 + 3.5" (Tft35Parlio)
#ifndef ESPD_555
#define ESPD_555 0
#endif
#ifndef ESPD_BENCH
#define ESPD_BENCH 0
#endif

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
    // Не DMA: кадр читает процессор (JPEGDEC), в DMA идут только собственные буферы вывода. Память без DMA-признака
    // даёт ещё блоки (самый большой DMA-блок бывает вдвое меньше), нужные для больших буферов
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

#if HAVE_WIFI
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
    Link::write(enc, m);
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
  // RAW565 — только если полный кадр помещается в буфер (площадь от поворота не зависит)
  bool rawOk = bufPayload() >= (uint32_t)s_W * s_H * 2;
  c.enc_mask = (rawOk ? 1 << ESPD_ENC_RAW565 : 0) | (1 << ESPD_ENC_JPEG) | (DUAL_DECODE ? 1 << ESPD_ENC_JPEG_SPLIT : 0) |
               (HAVE_SCALE_3_2 ? ESPD_CAPS_SCALE_3_2 : 0) | (ESPD_555 ? ESPD_CAPS_555 : 0);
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
#if HAVE_WIFI
      // ПК за кабелем: Wi-Fi не нужен и мешает потоку (поиск точки, прерывания, куча) — wifi_task выключит радио
      if (r.kind == ROUTE_USB) {
        s_usbSeen = true;
        s_wifiForced = false;
#if HAVE_BUF_RESIZE && !defined(ESPD_WIFI_ALWAYS_ON)
        if (!s_usbMode) {
          // Не в режиме USB: перезагрузка с чистой кучей и большими буферами. Ответ CAPS — уже новой загрузкой
          // (ПК повторяет HELLO каждые 0.5 с, ждёт 5 с)
          LOG.println("[boot] HELLO по USB: перезагрузка в режим USB");
          s_rtcMode = RTC_MODE_USB;
          vTaskDelay(pdMS_TO_TICKS(100));
          esp_restart();
        }
#endif
      }
#endif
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
#if HAVE_WIFI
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
#endif
    default:
      s_cnt.framingErr++;
      break;
  }
}

static uint32_t s_rxProcPeakUs;  // за период DIAG: самая долгая обработка порции в rx_task

static void sendDiag() {
  EspdDiag d = {};
#if defined(ESPD_BOARD_ESP32_TFT35)
  const UartLink::RxStats u = UartLink::takeStats(true);
#else
  const struct { uint32_t fifoOvf, ringFull, lineErr, ringPeak; } u = {};
#endif
  d.frames_rx = s_cnt.rxFrames;
  d.decode_errors = s_cnt.decErr;
  d.uart_fifo_ovf = u.fifoOvf;
  d.uart_ring_full = u.ringFull;
  d.uart_line_err = u.lineErr;
  d.nack_sent = s_cnt.nackSent;
  d.ring_peak = u.ringPeak;
  d.rx_proc_peak_us = s_rxProcPeakUs;
  d.min_free_heap = ESP.getMinFreeHeap();
  d.largest_block = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
#if HAVE_WIFI
  d.wifi_state = s_wifiState;
#endif
  d.buf_kb = (uint8_t)(bufPayload() / 1024);
#if HAVE_BUF_RESIZE
  d.buf_flags = s_bufFlags;
  d.buf_largest_kb = s_bufLargestKb;
#endif
  s_rxProcPeakUs = 0;
  sendPacket(USB_ROUTE, ESPD_DIAG, 0, &d, sizeof(d));
  LOG.printf("[diag] rx=%u dec_err=%u nack=%u fifo_ovf=%u ring_full=%u line_err=%u ring_peak=%u proc_peak=%uus min_heap=%u largest=%u\n",
             (unsigned)d.frames_rx, (unsigned)d.decode_errors, (unsigned)d.nack_sent, (unsigned)d.uart_fifo_ovf,
             (unsigned)d.uart_ring_full, (unsigned)d.uart_line_err, (unsigned)d.ring_peak, (unsigned)d.rx_proc_peak_us,
             (unsigned)d.min_free_heap, (unsigned)d.largest_block);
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
#if HAVE_WIFI
  if (s_udpPeer.ip && now - s_udpPeerSeenMs < 5000) sendPacket(s_udpPeer, ESPD_STATS, 0, &st, sizeof(st));
  LOG.printf("[stats] fps=%.1f shown=%u drop=%u crc=%u frm=%u udp_lost=%u rx=%uKB heap=%u rssi=%d\n",
                 st.fps_x100 / 100.0f, (unsigned)st.frames_shown, (unsigned)st.frames_dropped,
                 (unsigned)st.crc_errors, (unsigned)st.framing_errors, (unsigned)s_cnt.udpLost,
                 (unsigned)(st.rx_bytes / 1024), (unsigned)st.free_heap, s_wifiState == ESPD_WIFI_CONNECTED ? (int)WiFi.RSSI() : 0);
#else
  LOG.printf("[stats] fps=%.1f shown=%u drop=%u crc=%u frm=%u rx=%uKB heap=%u\n", st.fps_x100 / 100.0f,
                 (unsigned)st.frames_shown, (unsigned)st.frames_dropped, (unsigned)st.crc_errors,
                 (unsigned)st.framing_errors, (unsigned)(st.rx_bytes / 1024), (unsigned)st.free_heap);
#endif
}

// ---------- Приём по последовательному каналу ----------

#if HAVE_WIFI
static void expireAssembly();
#endif
#if HAVE_BUF_RESIZE
static void serviceBufResize(CobsDecoder &dec, int &cur);
#endif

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
#if HAVE_BUF_RESIZE
    serviceBufResize(dec, cur);
#endif
    if (n) {
      const uint32_t procUs = (uint32_t)(esp_timer_get_time() - procT0);
      if (procUs > s_rxProcPeakUs) s_rxProcPeakUs = procUs;
    }

#if HAVE_WIFI
    expireAssembly();
#endif
    uint32_t now = millis();
    if (now - lastStats >= 1000) {
      sendStats(now, now - lastStats);
      lastStats = now;
    }
  }
}

// ---------- Приём по Wi-Fi UDP ----------

#if HAVE_WIFI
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

#if HAVE_BUF_RESIZE
// Вернуть малые буферы кадров (Wi-Fi нужны ≥ ~60 КБ кучи). rx_task, между пакетами: все буферы, кроме приёмного,
// свободны (render закончил, очередь пуста), сборки UDP нет. Не вышло за 3 с — отказ, радио не включается.
static void serviceBufResize(CobsDecoder &dec, int &cur) {
  if (s_bufReq != BUF_REQ_SHRINK || !dec.idle()) return;
  const bool ready = uxQueueMessagesWaiting(s_freeQ) == NUM_BUFS - 1 && s_asm.idx < 0;
  const bool giveUp = millis() - s_bufReqMs > 3000;
  if (bufPayload() == BUF_PAYLOAD_SMALL) {
    // уже малые
  } else if (!ready && !giveUp) {
    return;  // ещё не время: повторим на следующем проходе rx_task
  } else if (ready) {
    uint8_t i;
    while (xQueueReceive(s_freeQ, &i, 0) == pdTRUE) {
    }
    freeBufs();
    if (!allocBufs(BUF_PAYLOAD_SMALL)) {
      LOG.println("[err] буферы кадров не пересозданы, перезагрузка");
      ESP.restart();
    }
    s_bufPayload = BUF_PAYLOAD_SMALL;
    s_usbMode = false;
    s_bufFlags = (s_bufFlags & ~8) | 4;
    for (uint8_t k = 1; k < NUM_BUFS; k++) xQueueSend(s_freeQ, &k, 0);
    cur = 0;
    dec.setBuffer(s_bufs[cur], bufPacket());
    LOG.printf("[buf] буферы сжаты до %u Б payload, heap=%u largest=%u\n", (unsigned)BUF_PAYLOAD_SMALL,
               (unsigned)ESP.getFreeHeap(), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
  } else {
    LOG.println("[buf] сжать буферы не удалось: заняты");
    s_bufFlags |= 2;
  }
  s_bufReq = BUF_REQ_NONE;
  xSemaphoreGive(s_bufDone);
}
#endif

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
  // Пики тока передатчика на полной мощности (19.5 дБм) просаживают питание платы: встроенный
  // USB-хаб CH334 переподключается каждые 10–20 с (фаза 6). Сигнал −44 дБм — запас большой.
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

#if HAVE_BUF_RESIZE
// Wi-Fi нужны ≥ ~60 КБ кучи — вернуть малые буферы кадров (rx_task сделает между пакетами)
static bool shrinkBuffersForWifi() {
  if (bufPayload() == BUF_PAYLOAD_SMALL) return true;
  xSemaphoreTake(s_bufDone, 0);
  s_bufReqMs = millis();
  s_bufReq = BUF_REQ_SHRINK;
  xSemaphoreTake(s_bufDone, pdMS_TO_TICKS(4000));
  return bufPayload() == BUF_PAYLOAD_SMALL;
}
#endif

static void radioStart(Preferences &prefs) {
#if HAVE_BUF_RESIZE
  if (!shrinkBuffersForWifi()) {
    LOG.println("[wifi] малые буферы не вернулись — радио не включено");
    s_wifiForced = false;
    return;
  }
#endif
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

#ifdef ESPD_WIFI_ALWAYS_ON  // для замеров: радио работает всегда, как до режима «Wi-Fi по HELLO»
    const bool want = true;
#else
    const bool want = s_wifiForced || (!s_usbSeen && millis() >= ESPD_WIFI_BOOT_WAIT_MS);
#endif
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
#endif

// ---------- Вывод ----------

static uint8_t frameScale(const EspdHdr *h) { return h->flags & ESPD_FRAME_SCALE_MASK; }

// Пикселей экрана из n пикселей кадра: ×2^s; s = ESPD_FRAME_SCALE_3_2 — ×1.5 (как Tft35Parlio::outLen)
static uint32_t scaledLen(uint32_t n, uint8_t s) {
  return s == ESPD_FRAME_SCALE_3_2 ? 3 * (n >> 1) + 2 * (n & 1) : n << s;
}

// Кадр (с учётом растяжения) помещается в экран
static bool fitsScreen(const EspdHdr *h) {
  uint8_t s = frameScale(h);
  return h->x + scaledLen(h->w, s) <= s_W && h->y + scaledLen(h->h, s) <= s_H;
}

// Вывести w×h пикселей (RGB565 big-endian, шаг строки stride), растянув в 2^s раз повтором пикселей:
// строка расширяется в s_line и пишется 2^s раз. Вызывать между startWrite/endWrite; синхронно.
// stride > w — правая полоса JPEGDEC, когда ширина кадра не кратна MCU (120 px при MCU 16)
static constexpr int SCALE_LINE_PX = 480;  // ширина строки экрана, px (480×320 и меньше)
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

#ifndef USE_TFT35_DMA
#define USE_TFT35_DMA 0
#endif

// Декодер JPEG: свой экземпляр JPEGDEC (~17 КБ) и место картинки на экране. Второй — для нижнего JPEG
// кадра ESPD_ENC_JPEG_SPLIT (dec_task на ядре 0)
struct Dec {
  JPEGDEC jpeg;
  int x, y;
  uint8_t scale;  // FRAME.flags: растяжение в 2^scale раз
#if OUT_PIPELINE
  // Половины буфера JPEGDEC: жетонов + невыведенных полос = 1. Колбэк ставит полосу k и берёт жетон — ждёт
  // вывода полосы k-1, в чью половину декодер запишет k+1. Счётный (до 2): обе полосы могут успеть выйти до take
  SemaphoreHandle_t halfFree;
#endif
};
static Dec s_dec[DUAL_DECODE ? 2 : 1];

#if OUT_PIPELINE
enum OutKind : uint8_t { OUT_PIXELS, OUT_FRAME_END, OUT_FENCE };
struct OutItem {
  OutKind kind;
  uint8_t status;         // OUT_FRAME_END: статус ACK
  uint16_t fid;           // OUT_FRAME_END
  uint8_t scale;          // OUT_PIXELS: растяжение в 2^scale раз
  int16_t x, y, w, h;     // OUT_PIXELS: x, y — на экране; w×h — пикселей в pixels
  int16_t stride;         // OUT_PIXELS: шаг строки в pixels
  const uint16_t *pixels; // OUT_PIXELS: половина буфера JPEGDEC
  SemaphoreHandle_t halfFree;  // OUT_PIXELS: жетон половины — вернуть после вывода
  uint32_t decodeUs;      // OUT_FRAME_END: декод, вместе с ожиданием вывода
  Route route;            // OUT_FRAME_END
};
static QueueHandle_t s_outQ;         // полосы и концы кадров — в порядке декода
static SemaphoreHandle_t s_outIdle;  // out_task дошёл до OUT_FENCE

static void outTask(void *) {
#if USE_TFT35_DMA
  Tft35Dma::begin();  // прерывание конца передачи — на этом ядре
#endif
  bool writing = false;
  uint32_t busyUs = 0;  // вывод текущего кадра
  for (;;) {
    OutItem it;
    xQueueReceive(s_outQ, &it, portMAX_DELAY);
    int64_t t0 = esp_timer_get_time();
    if (it.kind == OUT_PIXELS) {
      if (!writing) {
        tft.startWrite();
        writing = true;
      }
#if USE_TFT35_DMA
      // Полоса разложена в буфер DMA — половина свободна сразу, передача идёт дальше сама
      Tft35Dma::writeRect(it.x, it.y, it.w, it.h, it.stride, it.pixels, it.scale, tft.busClock());
#else
      // Синхронно (Bus_Parallel8 копирует данные в свой кэш) — половина свободна сразу
      pushScaled(it.x, it.y, it.w, it.h, it.stride, it.pixels, it.scale);
#endif
      xSemaphoreGive(it.halfFree);
      busyUs += (uint32_t)(esp_timer_get_time() - t0);
      continue;
    }
    if (writing) {
#if USE_TFT35_DMA
      Tft35Dma::finish(tft);
#endif
      tft.endWrite();
      writing = false;
    }
    if (it.kind == OUT_FENCE) {
      xSemaphoreGive(s_outIdle);
      continue;
    }
    busyUs += (uint32_t)(esp_timer_get_time() - t0);
    if (it.status == ESPD_ACK_OK) s_cnt.shown++;
    else s_cnt.decErr++;
    // В ACK — время медленного этапа конвейера: по нему ПК оценивает загрузку платы
    sendAck(it.route, it.fid, it.status,
            ESPD_BENCH == 2 ? busyUs : ESPD_BENCH >= 3 ? it.decodeUs : max(it.decodeUs, busyUs));
    busyUs = 0;
    // Без паузы IDLE ядра 0 может не получить CPU (его проверяет task WDT)
    vTaskDelay(1);
  }
}

// Дождаться, пока out_task выведет всё поставленное и отпустит шину, — перед рисованием из render_task
static void outFence() {
  OutItem it = {};
  it.kind = OUT_FENCE;
  xQueueSend(s_outQ, &it, portMAX_DELAY);
  xSemaphoreTake(s_outIdle, portMAX_DELAY);
}

static int jpegDraw(JPEGDRAW *d) {
  if (ESPD_BENCH == 1) return 1;
  const Dec *dec = (const Dec *)d->pUser;
  OutItem it = {};
  it.kind = OUT_PIXELS;
  it.scale = dec->scale;
  it.x = dec->x + (d->x << dec->scale);
  it.y = dec->y + (d->y << dec->scale);
  it.w = d->iWidthUsed;
  it.h = d->iHeight;
  it.stride = d->iWidth;
  it.pixels = d->pPixels;
  it.halfFree = dec->halfFree;
  xQueueSend(s_outQ, &it, portMAX_DELAY);
  xSemaphoreTake(dec->halfFree, portMAX_DELAY);
  return 1;
}
#elif defined(ESPD_BOARD_C6_TFT35)
// Кусок полосы MCU — в полосу экрана (копия: половина буфера JPEGDEC свободна сразу); полоса уходит по DMA сама
static int jpegDraw(JPEGDRAW *d) {
  if (ESPD_BENCH == 1) return 1;
  return Tft35Parlio::put(d->x, d->y, d->iWidthUsed, d->iHeight, d->iWidth, d->pPixels) ? 1 : 0;
}
#else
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
#endif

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

#if defined(ESPD_BOARD_C6_TFT35)
static uint32_t s_outCpuUs;  // ESPD_BENCH 2: CPU вывода полос последнего кадра (без ожиданий шины)
#endif

static bool decodeOpened(Dec &d, int x, int y, uint8_t s) {
#if ESPD_DITHER
  // Дизер при переводе в RGB565 (патченный JPEGDEC из lib_patched/); после openRAM — он обнуляет состояние.
  // Фаза узора — место кадра на экране, как у rgb565() страницы и на C3
  d.jpeg.setDither(1, x, y);
#endif
  d.x = x;
  d.y = y;
  d.scale = s;
#if OUT_PIPELINE
  // decode() каждый раз начинает с первой половины — дождаться вывода последней полосы прошлого кадра
  xSemaphoreTake(d.halfFree, portMAX_DELAY);
  xSemaphoreGive(d.halfFree);
  int ok = d.jpeg.decode(0, 0, JPEG_USES_DMA);
#elif defined(ESPD_BOARD_C6_TFT35)
  tft.startWrite();
  Tft35Parlio::resetStats();
  int ok = Tft35Parlio::beginFrame(tft, x, y, d.jpeg.getWidth(), d.jpeg.getHeight(), s) &&
           d.jpeg.decode(0, 0, JPEG_USES_DMA) == 1;
  Tft35Parlio::finish();
  tft.endWrite();
  s_outCpuUs = Tft35Parlio::stats().cpuUs;
#else
  tft.startWrite();
  int ok = d.jpeg.decode(0, 0, JPEG_USES_DMA);
  tft.endWrite();
#endif
  d.jpeg.close();
  return ok == 1;
}

#if DUAL_DECODE
// Нижний JPEG кадра ESPD_ENC_JPEG_SPLIT: render_task (ядро 1) -> dec_task (ядро 0) -> результат обратно
struct DecJob {
  const uint8_t *p;
  uint32_t len;
  int x, y, w, h;
  uint8_t s;
};
static QueueHandle_t s_decJobQ, s_decDoneQ;
static uint32_t s_benchUs;  // ESPD_BENCH 3/4: время декода верха / низа последнего кадра
struct DecDone {
  bool ok;
  uint32_t us;
};

static void decTask(void *) {
  for (;;) {
    DecJob j;
    xQueueReceive(s_decJobQ, &j, portMAX_DELAY);
    Dec &d = s_dec[1];
    bool ok = openJpeg(d, j.p, j.len, j.w);
    if (ok && d.jpeg.getHeight() != j.h) {
      d.jpeg.close();
      ok = false;
    }
    const int64_t t0 = esp_timer_get_time();
    if (ok) ok = decodeOpened(d, j.x, j.y, j.s);
    DecDone r = {ok, (uint32_t)(esp_timer_get_time() - t0)};
    xQueueSend(s_decDoneQ, &r, portMAX_DELAY);
    // Ниже приоритетом out_task и приёма, но при полной загрузке ядра 0 IDLE может не получить CPU (task WDT)
    vTaskDelay(1);
  }
}
#endif

static bool renderFrame(const EspdHdr *h, const uint8_t *payload) {
  const uint8_t s = frameScale(h);
  if (!h->w || !h->h || (s > ESPD_FRAME_SCALE_MAX && !(HAVE_SCALE_3_2 && s == ESPD_FRAME_SCALE_3_2)) ||
      !fitsScreen(h) || scaledLen(h->w, s) > SCALE_LINE_PX)
    return false;
  if (h->enc == ESPD_ENC_RAW565) {
    // ×1.5 — только JPEG (растяжение в полосах tft35_parlio)
    if (h->len != (uint32_t)h->w * h->h * 2 || s == ESPD_FRAME_SCALE_3_2) return false;
#if ESPD_555 && defined(ESPD_BOARD_C6_TFT35)
    Tft35Parlio::to555((uint16_t *)payload, (size_t)h->w * h->h);  // буфер приёма: после вывода не нужен
#endif
#if OUT_PIPELINE
    outFence();
#endif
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
  Dec &a = s_dec[0];
  if (h->enc == ESPD_ENC_JPEG) {
    if (!openJpeg(a, payload, h->len, h->w)) return false;
    if (a.jpeg.getHeight() != h->h) {
      a.jpeg.close();
      return false;
    }
    return decodeOpened(a, h->x, h->y, s);
  }
#if DUAL_DECODE
  if (h->enc == ESPD_ENC_JPEG_SPLIT) {
    // [u32 LE: длина верхнего JPEG][верхний JPEG][нижний JPEG]: оба шириной w, высоты в сумме h
    uint32_t lenA;
    if (h->len < 4) return false;
    memcpy(&lenA, payload, 4);
    if (lenA + 4 >= h->len) return false;
    if (!openJpeg(a, payload + 4, lenA, h->w)) return false;
    const int ha = a.jpeg.getHeight();
    if (ha >= h->h) {
      a.jpeg.close();
      return false;
    }
    DecJob j = {payload + 4 + lenA, h->len - 4 - lenA, h->x, h->y + (ha << s), h->w, h->h - ha, s};
    xQueueSend(s_decJobQ, &j, portMAX_DELAY);
    const int64_t t0 = esp_timer_get_time();
    bool okA = decodeOpened(a, h->x, h->y, s);
    const uint32_t usA = (uint32_t)(esp_timer_get_time() - t0);
    DecDone b = {};
    xQueueReceive(s_decDoneQ, &b, portMAX_DELAY);  // буфер кадра освобождается после обоих
    s_benchUs = ESPD_BENCH == 3 ? usA : b.us;
    return okA && b.ok;
  }
#endif
  return false;
}

static void drawSplash() {
  // Масштаб шрифта под экран: 1 на 160×128, 2 на 480×320 (строки — в единицах 12 px × масштаб)
  const int ts = min(s_W, s_H) >= 240 ? 2 : 1;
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
#if HAVE_WIFI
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
#endif
}

static void applyRotation(int rot) {
  tft.setRotation(rot);
  s_W = tft.width();
  s_H = tft.height();
  tft.fillScreen((uint16_t)0x0000);
  sendCaps(s_configRoute);
}

// Поворот из CONFIG — и в паузе, и перед каждым кадром: при упоре в декод (ESP32 + 480x320) очередь
// кадров не пустеет, и поворот, применяемый только в паузе, не срабатывал до остановки потока
static bool applyPendingRotation() {
  int rot = s_pendingRotation;
  if (rot < 0) return false;
  s_pendingRotation = -1;
#if OUT_PIPELINE
  outFence();
#endif
  applyRotation(rot);
  return true;
}

static void renderTask(void *) {
  uint32_t lastFrameMs = 0;
  for (;;) {
    uint8_t idx;
    if (xQueueReceive(s_readyQ, &idx, pdMS_TO_TICKS(100)) != pdTRUE) {
      applyPendingRotation();
#if HAVE_WIFI
      // Нет потока 2 с — показать заставку с актуальным адресом
      if (s_netChanged && millis() - lastFrameMs > 2000) {
        s_netChanged = false;
#if OUT_PIPELINE
        outFence();
#endif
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
    [[maybe_unused]] const uint8_t enc = h->enc;
    Route r = s_bufRoute[idx];
    releaseBuffer(idx);
    lastFrameMs = millis();
#if OUT_PIPELINE
    // ACK — после вывода последней полосы: его шлёт out_task
    OutItem it = {};
    it.kind = OUT_FRAME_END;
    it.status = ok ? ESPD_ACK_OK : ESPD_ACK_DECODE_ERROR;
    it.fid = fid;
    it.decodeUs = us;
#if DUAL_DECODE
    if (ESPD_BENCH >= 3 && enc == ESPD_ENC_JPEG_SPLIT) it.decodeUs = s_benchUs;
#endif
    it.route = r;
    xQueueSend(s_outQ, &it, portMAX_DELAY);
#else
    if (ok) s_cnt.shown++;
    else s_cnt.decErr++;
#if defined(ESPD_BOARD_C6_TFT35)
    if (ESPD_BENCH == 2 && enc != ESPD_ENC_RAW565) us = s_outCpuUs;
#endif
    sendAck(r, fid, ok ? ESPD_ACK_OK : ESPD_ACK_DECODE_ERROR, us);
#if defined(ESPD_BOARD_C6_TFT35)
    // Ядро одно, а декод идёт подряд кадр за кадром: без паузы IDLE не получит CPU (его проверяет task WDT)
    vTaskDelay(1);
#endif
#endif
  }
}

// ---------- Старт ----------

static int uartVprintf(const char *fmt, va_list ap) {
  char b[200];
  int n = vsnprintf(b, sizeof(b), fmt, ap);
  LOG.write((const uint8_t *)b, min(n, (int)sizeof(b) - 1));
  return n;
}

// Ошибка старта: в лог, на экран и — пока канал не запущен — в UART0 (на ESP32 + CP2102 логи на GPIO2
// без адаптера не видны, а UART0 до Link::begin ещё консоль загрузчика, 115200)
static void fatal(const char *fmt, ...) {
  char b[160];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(b, sizeof(b), fmt, ap);
  va_end(ap);
  LOG.printf("[err] %s\n", b);
#if defined(ESPD_BOARD_ESP32_TFT35)
  esp_rom_printf("[espdisp] %s\n", b);
#endif
  tft.setTextColor((uint16_t)0xF800, (uint16_t)0x0000);
  tft.setCursor(4, s_H - 40);
  tft.print(b);
}

void setup() {
#if defined(ESPD_BOARD_ESP32_TFT35)
  // Только TX: при rx=-1 и заданном tx ядро не подставляет RX1 по умолчанию (он занят шиной LCD)
  LOG.begin(115200, SERIAL_8N1, PIN_LOG_RX, PIN_LOG_TX);
#else
  LOG.begin(115200);
#endif
  esp_log_set_vprintf(uartVprintf);  // ESP-IDF лог — только в UART логов, не в канал данных

  tft.init();
#if defined(ESPD_BOARD_C6_TFT35)
  if (!Tft35Parlio::begin(tft)) LOG.println("[err] no RAM for tft35_parlio bands");
  LOG.printf("[boot] after display: heap=%u largest=%u\n", (unsigned)ESP.getFreeHeap(),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
#endif
  tft.setRotation(PROFILE_ROTATION);
  s_W = tft.width();
  s_H = tft.height();
  drawSplash();

  // Канал — до буферов кадров: его кольцу приёма нужен непрерывный блок, а после буферов
  // ESP32 без PSRAM остаётся с кусками по ~16 КБ
#if defined(ESPD_BOARD_ESP32_TFT35)
  esp_rom_printf("[espdisp] %s, heap=%u, largest=%u; UART0 -> %u baud, bench %d\n", FW_NAME, (unsigned)ESP.getFreeHeap(),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT), (unsigned)ESPD_UART_BAUD, ESPD_BENCH);
  if (!Link::begin(ESPD_UART_BAUD, 16384)) {
#else
  if (!Link::begin(16384)) {
#endif
    fatal(LINK_NAME " link init failed");
    return;
  }
  s_freeQ = xQueueCreate(NUM_BUFS, 1);
  s_readyQ = xQueueCreate(NUM_BUFS, 1);
#if HAVE_BUF_RESIZE
  s_bufDone = xSemaphoreCreateBinary();
#endif
#if HAVE_BUF_RESIZE
  // Режим USB — после перезагрузки по HELLO (см. объявления выше). Метка живёт одну загрузку.
  s_usbMode = esp_reset_reason() == ESP_RST_SW && s_rtcMode == RTC_MODE_USB;
  s_rtcMode = 0;
  if (s_usbMode) {
    bool big = false;
    for (uint32_t c = BUF_PAYLOAD_USB; c > BUF_PAYLOAD_SMALL && !big; c -= 4096) {
      if (!allocBufs(c)) continue;
      if (ESP.getFreeHeap() >= USB_HEAP_RESERVE) {
        s_bufPayload = c;
        big = true;
      } else {
        freeBufs();
      }
    }
    s_bufFlags = big ? 8 : 9;  // 9: буферы побольше не нашлись — остались малые
    s_usbSeen = true;          // ПК за кабелем: радио не стартует само
    s_bufLargestKb = (uint8_t)min<size_t>(255, heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) / 1024);
  }
#endif
  if (!s_bufs[0] && !allocBufs(BUF_PAYLOAD_SMALL)) {
    fatal("no RAM for frame buffers (%u B x %d), heap=%u, largest=%u", (unsigned)bufPacket(), NUM_BUFS,
          (unsigned)ESP.getFreeHeap(), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA));
    return;
  }
  for (uint8_t i = 0; i < NUM_BUFS; i++) xQueueSend(s_freeQ, &i, 0);
#if OUT_PIPELINE
  s_outQ = xQueueCreate(8, sizeof(OutItem));
  s_outIdle = xSemaphoreCreateBinary();
  for (Dec &d : s_dec) d.halfFree = xSemaphoreCreateCounting(2, 1);
#endif
#if DUAL_DECODE
  s_decJobQ = xQueueCreate(1, sizeof(DecJob));
  s_decDoneQ = xQueueCreate(1, sizeof(DecDone));
#endif
#if HAVE_WIFI
  s_asmMutex = xSemaphoreCreateMutex();  // до rx_task: он проверяет тайм-аут сборки UDP
#endif
#if portNUM_PROCESSORS > 1
  // Два ядра (ESP32): декод (~60 мс на кадр 480×320) — на ядре 1; приём и вывод на шину (~40 мс) — на ядре 0.
  // Вывод ниже приоритетом, чем rx_task (5) и AsyncUDP (3): в одной задаче с декодом без закрепления он отнимал
  // процессор у AsyncUDP — фрагменты терялись, ACK опаздывали на 1.5 с
  xTaskCreatePinnedToCore(rxTask, "rx", 4096, nullptr, 5, nullptr, 0);
  xTaskCreatePinnedToCore(outTask, "out", 4096, nullptr, 2, nullptr, 0);
  xTaskCreatePinnedToCore(renderTask, "render", 6144, nullptr, 4, nullptr, 1);
  // Нижний JPEG кадра ESPD_ENC_JPEG_SPLIT — ниже вывода (2): тот только раскладывает полосы и ждёт DMA
  xTaskCreatePinnedToCore(decTask, "dec", 6144, nullptr, 1, nullptr, 0);
#else
  xTaskCreate(rxTask, "rx", 4096, nullptr, 5, nullptr);
  xTaskCreate(renderTask, "render", 6144, nullptr, 4, nullptr);
#endif
#if HAVE_WIFI
  s_wifiQ = xQueueCreate(4, sizeof(WifiCmd));
  xTaskCreate(wifiTask, "wifi", 6144, nullptr, 2, nullptr);
#endif
  LOG.printf("[%s] %s %ux%u, буферы %u×%u Б, heap=%u (largest %u), wifi=%d\n", FW_NAME, PROFILE_NAME, s_W, s_H,
             NUM_BUFS, (unsigned)bufPacket(), (unsigned)ESP.getFreeHeap(),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT), HAVE_WIFI);
}

void loop() { vTaskDelete(nullptr); }
