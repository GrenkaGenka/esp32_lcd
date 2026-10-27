// ============================================================
// Фаза 2 — бенчмарк каналов ПК -> ESP32-C3: USB Serial/JTAG, UART0 (внешний адаптер на GPIO20/21), TCP, UDP
// Пара к host/tools/bench_link.py
//
// Протокол на потоковых каналах (USB, UART, TCP) — текстовые команды:
//   PING <hex>      -> PONG <hex>                      (RTT)
//   RX <n>          -> OK, затем n байт данных -> DONE <n> <crc32> <us>
//   BAUD <n>        -> OK, затем UART переключается   (только UART)
//   INFO            -> INFO ip=... rssi=... heap=...
// UDP (порт 5005): датаграмма [magic 'LB' u16][test u16][seq u32][payload...]
//   'Q' + test u16  -> ответ "UDPSTAT <test> <pkts> <bytes> <maxseq> <us>"
//   'P' + данные    -> эхо (RTT)
// ============================================================

#include <Arduino.h>
#include <AsyncUDP.h>
#include <WiFi.h>
#include <esp_rom_crc.h>
#include <esp_timer.h>
#include <esp_wifi.h>

#include "transport/usb_jtag_stream.h"

#if __has_include("secrets.h")
#include "secrets.h"
#define HAVE_WIFI 1
#else
#define HAVE_WIFI 0
#endif

static constexpr uint16_t TCP_PORT = 5006;
static constexpr uint16_t UDP_PORT = 5005;
static constexpr uint32_t RX_IDLE_TIMEOUT_MS = 3000;

// USB Serial/JTAG — прямое чтение FIFO (HWCDC теряет данные, см. usb_jtag_stream.h)
static UsbJtagStream usbData;

// ---------- Потоковые каналы ----------

struct Channel {
  const char *name;
  Stream *s;
  char line[160];
  size_t len;
};

static uint8_t rxBuf[4096];

static String infoLine() {
  char b[160];
#if HAVE_WIFI
  snprintf(b, sizeof(b), "INFO ip=%s rssi=%d ch=%d heap=%u", WiFi.localIP().toString().c_str(),
           (int)WiFi.RSSI(), (int)WiFi.channel(), (unsigned)ESP.getFreeHeap());
#else
  snprintf(b, sizeof(b), "INFO ip=none heap=%u", (unsigned)ESP.getFreeHeap());
#endif
  return String(b);
}

// Приём n байт с подсчётом CRC32 (совместим с zlib.crc32) и времени первый->последний байт
static void doRx(Channel &ch, uint32_t n) {
  ch.s->print("OK\n");
  ch.s->flush();
  uint32_t got = 0, crc = 0;
  int64_t tFirst = 0, tLast = 0;
  uint32_t lastData = millis();
  while (got < n) {
    int avail = ch.s->available();
    if (avail <= 0) {
      if (millis() - lastData > RX_IDLE_TIMEOUT_MS) break;
      delay(0);
      continue;
    }
    size_t room = min(sizeof(rxBuf), (size_t)(n - got));
    // USB: неблокирующее чтение FIFO сразу большим блоком; остальные — сколько доступно
    size_t r = (ch.s == &usbData) ? usbData.readBytes(rxBuf, room)
                                  : ch.s->readBytes(rxBuf, min((size_t)avail, room));
    if (!r) continue;
    int64_t now = esp_timer_get_time();
    if (!got) tFirst = now;
    tLast = now;
    crc = esp_rom_crc32_le(crc, rxBuf, r);
    got += r;
    lastData = millis();
  }
  ch.s->printf("DONE %u %08x %lld\n", (unsigned)got, (unsigned)crc, (long long)(tLast - tFirst));
  Serial0.printf("[%s] RX %u/%u B за %lld us\n", ch.name, (unsigned)got, (unsigned)n,
                 (long long)(tLast - tFirst));
}

static void handleLine(Channel &ch, char *cmd) {
  if (!strncmp(cmd, "PING ", 5)) {
    ch.s->printf("PONG %s\n", cmd + 5);
  } else if (!strncmp(cmd, "RX ", 3)) {
    doRx(ch, strtoul(cmd + 3, nullptr, 10));
  } else if (!strncmp(cmd, "BAUD ", 5) && ch.s == &Serial0) {
    uint32_t baud = strtoul(cmd + 5, nullptr, 10);
    Serial0.print("OK\n");
    Serial0.flush();
    delay(20);
    Serial0.updateBaudRate(baud);
  } else if (!strcmp(cmd, "INFO")) {
    ch.s->print(infoLine() + "\n");
  } else {
    ch.s->print("ERR\n");
  }
}

static void pollChannel(Channel &ch) {
  if (!ch.s) return;
  while (ch.s->available()) {
    char c = (char)ch.s->read();
    if (c == '\r') continue;
    if (c == '\n') {
      ch.line[ch.len] = 0;
      ch.len = 0;
      handleLine(ch, ch.line);
      return;
    }
    if (ch.len < sizeof(ch.line) - 1) ch.line[ch.len++] = c;
  }
}

static Channel chUsb = {"USB", &usbData, {}, 0};
static Channel chUart = {"UART", &Serial0, {}, 0};

// ---------- Wi-Fi ----------

#if HAVE_WIFI
static WiFiServer tcpServer(TCP_PORT);
static WiFiClient tcpClient;
static Channel chTcp = {"TCP", nullptr, {}, 0};
static AsyncUDP udp;

struct UdpStat {
  volatile uint16_t test;
  volatile uint32_t pkts, bytes, maxSeq;
  volatile int64_t tFirst, tLast;
};
static UdpStat us = {};

#pragma pack(push, 1)
struct UdpHdr {
  uint16_t magic;  // 'LB'
  uint16_t test;
  uint32_t seq;
};
#pragma pack(pop)

// Колбэк в задаче lwIP: только счётчики, без печати
static void onUdp(AsyncUDPPacket &p) {
  const uint8_t *d = p.data();
  size_t n = p.length();
  if (n >= sizeof(UdpHdr) && d[0] == 'L' && d[1] == 'B') {
    const UdpHdr *h = (const UdpHdr *)d;
    int64_t now = esp_timer_get_time();
    if (h->test != us.test) {
      us.test = h->test;
      us.pkts = us.bytes = us.maxSeq = 0;
      us.tFirst = now;
    }
    us.pkts = us.pkts + 1;
    us.bytes = us.bytes + n;
    if (h->seq > us.maxSeq) us.maxSeq = h->seq;
    us.tLast = now;
  } else if (n >= 3 && d[0] == 'Q') {
    char b[96];
    int len = snprintf(b, sizeof(b), "UDPSTAT %u %u %u %u %lld", (unsigned)us.test,
                       (unsigned)us.pkts, (unsigned)us.bytes, (unsigned)us.maxSeq,
                       (long long)(us.tLast - us.tFirst));
    p.write((const uint8_t *)b, len);
  } else if (n >= 1 && d[0] == 'P') {
    p.write(d, n);  // эхо для RTT
  }
}

static void wifiStart() {
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);  // WIFI_PS_NONE: без power save, минимальная задержка
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial0.printf("[wifi] подключение к '%s'...\n", WIFI_SSID);
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 20000) delay(100);
  if (WiFi.status() != WL_CONNECTED) {
    Serial0.println("[wifi] не удалось подключиться");
    return;
  }
  wifi_phy_mode_t phy;
  esp_wifi_sta_get_negotiated_phymode(&phy);
  Serial0.printf("[wifi] %s, phy=%d (4=HT40 3=HT20; у C3 нет 11ax)\n", infoLine().c_str(), (int)phy);
  tcpServer.begin();
  tcpServer.setNoDelay(true);
  if (udp.listen(UDP_PORT)) udp.onPacket(onUdp);
  Serial0.printf("[wifi] TCP :%u, UDP :%u\n", TCP_PORT, UDP_PORT);
}

static void pollTcp() {
  if (!tcpClient || !tcpClient.connected()) {
    WiFiClient c = tcpServer.accept();
    if (c) {
      tcpClient = c;
      tcpClient.setNoDelay(true);
      chTcp.s = &tcpClient;
      chTcp.len = 0;
      Serial0.printf("[tcp] клиент %s\n", tcpClient.remoteIP().toString().c_str());
    } else {
      chTcp.s = nullptr;
    }
  }
  pollChannel(chTcp);
}
#endif

void setup() {
  Serial0.setRxBufferSize(16384);
  Serial0.begin(115200);
  delay(300);
  Serial0.println("\n=== LINKBENCH ===");
#if HAVE_WIFI
  wifiStart();
#else
  Serial0.println("[wifi] нет include/secrets.h — Wi-Fi отключён");
#endif
  Serial0.println("[ready]");
}

void loop() {
  pollChannel(chUsb);
  pollChannel(chUart);
#if HAVE_WIFI
  pollTcp();
#endif
  delay(0);
}
