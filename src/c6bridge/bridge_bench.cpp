// ============================================================
// Мост ESP32-C6: USB Serial/JTAG -> UART1 — замер скорости. Пара к host/tools/bridge_bench.py
// Вопрос: сколько C6 пропустит с ПК в UART — будущий канал ПК -> C6 -> UART2 ESP32-WROOM вместо его CP2102
// (113 КБ/с). Второй платы не нужно: перемычка UART1 TX (GPIO18) <-> RX (GPIO19), CRC принятого считает сама C6.
//
// Команды по USB (COM9), строки:
//   PING <hex>  -> PONG <hex>
//   BAUD <n>    -> OK <реальная скорость>      UART1 на n бод (такт 80 МГц: до 5 Мбод)
//   TX <n>      -> OK, затем n байт с ПК -> UART1 -> DONE (см. reportDone)
//   GEN <n>     -> DONE — данные генерирует сама C6: потолок UART без USB
// Логи — UART0 (CH343, COM8), 115200.
// ============================================================

#include <Arduino.h>
#include <atomic>
#include <driver/uart.h>
#include <esp_rom_crc.h>
#include <esp_timer.h>
#include <hal/uart_ll.h>  // UART_INTR_*

#include "transport/usb_jtag_stream.h"

static constexpr uart_port_t PORT = UART_NUM_1;
static constexpr int PIN_TX = 18, PIN_RX = 19;
static constexpr int RX_RING = 32768, TX_RING = 8192;
static constexpr uint32_t IN_IDLE_TIMEOUT_MS = 3000;  // ПК перестал слать
static constexpr uint32_t RX_IDLE_TIMEOUT_MS = 500;   // в UART больше ничего не придёт

static UsbJtagStream usbData;  // прямое чтение FIFO: HWCDC теряет данные (usb_jtag_stream.h)
static QueueHandle_t s_events;

// Приём UART1 — rx_task; сбрасывает перед замером loop, пока линия молчит
struct RxState {
  std::atomic<uint32_t> got{0}, crc{0};
  volatile int64_t tFirst = 0, tLast = 0;
  std::atomic<uint32_t> fifoOvf{0}, ringFull{0}, lineErr{0};
};
static RxState s_rx;
// Сброс перед замером делает сама rx_task: uart_read_bytes держит мьютекс приёма и во время ожидания, и задача
// ниже приоритетом (loop) не дожидалась его в uart_flush_input
static std::atomic<bool> s_resetReq{false};

static void drainEvents() {
  uart_event_t e;
  while (xQueueReceive(s_events, &e, 0) == pdTRUE) {
    switch (e.type) {
      case UART_FIFO_OVF: s_rx.fifoOvf++; break;
      case UART_BUFFER_FULL: s_rx.ringFull++; break;
      case UART_PARITY_ERR:
      case UART_FRAME_ERR:
      case UART_BREAK: s_rx.lineErr++; break;
      default: break;
    }
  }
}

static void doResetRx() {
  uart_flush_input(PORT);
  drainEvents();
  s_rx.got = 0;
  s_rx.crc = 0;
  s_rx.tFirst = 0;
  s_rx.tLast = 0;
  s_rx.fifoOvf = 0;
  s_rx.ringFull = 0;
  s_rx.lineErr = 0;
}

static void rxTask(void *) {
  static uint8_t b[4096];
  for (;;) {
    if (s_resetReq) {
      doResetRx();
      s_resetReq = false;
    }
    drainEvents();
    size_t avail = 0;
    uart_get_buffered_data_len(PORT, &avail);
    int r;
    if (!avail) {
      r = uart_read_bytes(PORT, b, 1, pdMS_TO_TICKS(20));  // ждём первый байт, остальное — без ожидания
    } else {
      r = uart_read_bytes(PORT, b, avail < sizeof(b) ? avail : sizeof(b), 0);
    }
    if (r <= 0) continue;
    const int64_t now = esp_timer_get_time();
    if (!s_rx.got) s_rx.tFirst = now;
    s_rx.tLast = now;
    s_rx.crc = esp_rom_crc32_le(s_rx.crc, b, r);
    s_rx.got += r;
  }
}

// Линия молчит: rx_task выходит из ожидания не позже чем через 20 мс
static void resetRx() {
  s_resetReq = true;
  while (s_resetReq) vTaskDelay(1);
}

static bool uartBegin(uint32_t baud) {
  uart_config_t cfg = {};
  cfg.baud_rate = (int)baud;
  cfg.data_bits = UART_DATA_8_BITS;
  cfg.parity = UART_PARITY_DISABLE;
  cfg.stop_bits = UART_STOP_BITS_1;
  cfg.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
  cfg.source_clk = UART_SCLK_DEFAULT;  // PLL 80 МГц
  if (uart_driver_install(PORT, RX_RING, TX_RING, 64, &s_events, 0) != ESP_OK) return false;
  if (uart_param_config(PORT, &cfg) != ESP_OK) return false;
  if (uart_set_pin(PORT, PIN_TX, PIN_RX, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE) != ESP_OK) return false;
  // FIFO 128 Б на 5 Мбод — 256 мкс. Приём: прерывание по половине FIFO; передача: дозаливка, когда осталась
  // половина (по умолчанию — 10 Б, ~20 мкс запаса до паузы на линии)
  uart_intr_config_t ic = {};
  ic.intr_enable_mask = UART_INTR_RXFIFO_FULL | UART_INTR_RXFIFO_TOUT | UART_INTR_RXFIFO_OVF | UART_INTR_BRK_DET |
                        UART_INTR_PARITY_ERR;
  ic.rx_timeout_thresh = 4;
  ic.txfifo_empty_intr_thresh = 64;
  ic.rxfifo_full_thresh = 64;
  return uart_intr_config(PORT, &ic) == ESP_OK;
}

// DONE <in> <rx> <crc in> <crc rx> <us in> <us rx> <fifo_ovf> <ring_full> <line_err>
// in — байт с USB (TX) или сгенерировано (GEN); us — от первого до последнего байта
static void reportDone(uint32_t in, uint32_t crcIn, int64_t usIn) {
  // Ждать хвост: UART медленнее USB, в кольце TX и на линии ещё есть данные
  uint32_t last = s_rx.got, lastMs = millis();
  while (s_rx.got < in && millis() - lastMs < RX_IDLE_TIMEOUT_MS) {
    vTaskDelay(pdMS_TO_TICKS(5));
    if (s_rx.got != last) {
      last = s_rx.got;
      lastMs = millis();
    }
  }
  drainEvents();
  const int64_t usRx = s_rx.tLast - s_rx.tFirst;
  usbData.printf("DONE %u %u %08x %08x %lld %lld %u %u %u\n", (unsigned)in, (unsigned)s_rx.got, (unsigned)crcIn,
                 (unsigned)s_rx.crc, (long long)usIn, (long long)usRx, (unsigned)s_rx.fifoOvf,
                 (unsigned)s_rx.ringFull, (unsigned)s_rx.lineErr);
  Serial0.printf("[bench] in %u rx %u за %lld us, ovf %u full %u line %u\n", (unsigned)in, (unsigned)s_rx.got,
                 (long long)usRx, (unsigned)s_rx.fifoOvf, (unsigned)s_rx.ringFull, (unsigned)s_rx.lineErr);
}

static uint8_t s_buf[4096];

// n байт с USB -> UART1. uart_write_bytes ждёт места в кольце TX; пока ждёт, FIFO USB не читается —
// хост получает NAK, это и есть управление потоком
static void doTx(uint32_t n) {
  resetRx();
  usbData.print("OK\n");
  usbData.flush();
  uint32_t got = 0, crc = 0;
  int64_t tFirst = 0, tLast = 0;
  uint32_t lastMs = millis();
  int64_t lastUs = esp_timer_get_time();
  while (got < n) {
    size_t r = usbData.readBytes(s_buf, min(sizeof(s_buf), (size_t)(n - got)));
    const int64_t now = esp_timer_get_time();
    if (!r) {
      if (millis() - lastMs > IN_IDLE_TIMEOUT_MS) break;
      if (now - lastUs > 2000) vTaskDelay(1);  // долго пусто — отдать CPU (IDLE, task WDT)
      continue;
    }
    if (!got) tFirst = now;
    tLast = now;
    lastUs = now;
    lastMs = millis();
    crc = esp_rom_crc32_le(crc, s_buf, r);
    uart_write_bytes(PORT, s_buf, r);
    got += r;
  }
  reportDone(got, crc, tLast - tFirst);
}

// n псевдослучайных байт -> UART1: без USB, только UART и приём
static void doGen(uint32_t n) {
  resetRx();
  uint32_t x = 0x12345678, crc = 0, sent = 0;
  const int64_t t0 = esp_timer_get_time();
  while (sent < n) {
    const size_t k = min(sizeof(s_buf), (size_t)(n - sent));
    for (size_t i = 0; i + 4 <= k; i += 4) {  // xorshift32
      x ^= x << 13;
      x ^= x >> 17;
      x ^= x << 5;
      memcpy(s_buf + i, &x, 4);
    }
    crc = esp_rom_crc32_le(crc, s_buf, k);
    uart_write_bytes(PORT, s_buf, k);
    sent += k;
  }
  reportDone(sent, crc, esp_timer_get_time() - t0);
}

static char s_line[160];
static size_t s_len = 0;

static void handleLine(char *cmd) {
  if (!strncmp(cmd, "PING ", 5)) {
    usbData.printf("PONG %s\n", cmd + 5);
  } else if (!strncmp(cmd, "BAUD ", 5)) {
    const uint32_t baud = strtoul(cmd + 5, nullptr, 10);
    uart_wait_tx_done(PORT, pdMS_TO_TICKS(100));
    uart_set_baudrate(PORT, baud);
    uint32_t real = 0;
    uart_get_baudrate(PORT, &real);
    resetRx();
    usbData.printf("OK %u\n", (unsigned)real);
    Serial0.printf("[bench] UART1 %u бод (запрошено %u)\n", (unsigned)real, (unsigned)baud);
  } else if (!strncmp(cmd, "TX ", 3)) {
    doTx(strtoul(cmd + 3, nullptr, 10));
  } else if (!strncmp(cmd, "GEN ", 4)) {
    doGen(strtoul(cmd + 4, nullptr, 10));
  } else {
    usbData.printf("ERR %s\n", cmd);
  }
}

void setup() {
  Serial0.begin(115200);
  delay(300);
  Serial0.println("\n=== C6 BRIDGE BENCH ===");
  if (!uartBegin(115200)) {
    Serial0.println("[err] UART1 не запущен");
    return;
  }
  xTaskCreate(rxTask, "rx", 4096, nullptr, 5, nullptr);
  Serial0.printf("[ready] UART1 TX GPIO%d -> RX GPIO%d (перемычка), heap=%u\n", PIN_TX, PIN_RX,
                 (unsigned)ESP.getFreeHeap());
}

void loop() {
  while (usbData.available()) {
    const int c = usbData.read();
    if (c == '\n' || c == '\r') {
      if (s_len) {
        s_line[s_len] = 0;
        handleLine(s_line);
        s_len = 0;
      }
    } else if (s_len < sizeof(s_line) - 1) {
      s_line[s_len++] = (char)c;
    }
  }
  delay(1);
}
