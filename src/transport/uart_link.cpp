#include "uart_link.h"

#include <driver/uart.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>

namespace UartLink {

static constexpr uart_port_t PORT = UART_NUM_0;
static constexpr int PIN_TX = 1, PIN_RX = 3;  // UART0 -> мост USB-UART на плате

static SemaphoreHandle_t s_txMutex = nullptr;
static QueueHandle_t s_events = nullptr;
static uint32_t s_overflows = 0;
static RxStats s_stats = {};

bool begin(uint32_t baud, size_t rx_buf) {
  uart_config_t cfg = {};
  cfg.baud_rate = (int)baud;
  cfg.data_bits = UART_DATA_8_BITS;
  cfg.parity = UART_PARITY_DISABLE;
  cfg.stop_bits = UART_STOP_BITS_1;
  cfg.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
  cfg.source_clk = UART_SCLK_DEFAULT;
  // Очередь событий глубже: драйвер кладёт в неё и UART_DATA (по событию на порцию в 96 Б), а переполнение
  // случается, когда rx_task как раз отстал, — в короткой очереди оно терялось и не считалось
  if (uart_driver_install(PORT, (int)rx_buf, 4096, 64, &s_events, 0) != ESP_OK) return false;
  if (uart_param_config(PORT, &cfg) != ESP_OK) return false;
  if (uart_set_pin(PORT, PIN_TX, PIN_RX, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE) != ESP_OK) return false;
  // Прерывание по 96 байтам FIFO из 128 (запас 32 Б на задержку ISR) или по паузе в 4 символа
  uart_set_rx_full_threshold(PORT, 96);
  uart_set_rx_timeout(PORT, 4);
  s_txMutex = xSemaphoreCreateRecursiveMutex();
  return s_txMutex != nullptr;
}

// Очередь событий драйвера читаем ради счёта потерь. Документация советует при переполнении сбросить вход
// (uart_flush_input) — но это выбрасывает и целые принятые кадры, лежащие в кольце (до 16 КБ), и ломает соседние
// кадры. Пакет, в который попала дыра, всё равно не пройдёт CRC; COBS найдёт следующий 0x00 сам.
// -DESPD_UART_FLUSH_ON_OVF=1 возвращает сброс (для сравнения при замерах).
#ifndef ESPD_UART_FLUSH_ON_OVF
#define ESPD_UART_FLUSH_ON_OVF 0
#endif
static void drainEvents() {
  uart_event_t e;
  while (xQueueReceive(s_events, &e, 0) == pdTRUE) {
    switch (e.type) {
      case UART_FIFO_OVF:
        s_stats.fifoOvf++;
        s_overflows++;
        if (ESPD_UART_FLUSH_ON_OVF) uart_flush_input(PORT);
        break;
      case UART_BUFFER_FULL:
        s_stats.ringFull++;
        s_overflows++;
        if (ESPD_UART_FLUSH_ON_OVF) uart_flush_input(PORT);
        break;
      case UART_PARITY_ERR:
      case UART_FRAME_ERR:
      case UART_BREAK:
        s_stats.lineErr++;
        break;
      default:
        break;
    }
  }
}

size_t read(uint8_t *dst, size_t n, uint32_t timeout_ms) {
  drainEvents();
  size_t avail = 0;
  uart_get_buffered_data_len(PORT, &avail);
  if (avail > s_stats.ringPeak) s_stats.ringPeak = avail;
  if (!avail) {
    // uart_read_bytes ждёт ровно n байт — ждём один, остальное забираем без ожидания
    int r = uart_read_bytes(PORT, dst, 1, pdMS_TO_TICKS(timeout_ms));
    if (r <= 0) return 0;
    uart_get_buffered_data_len(PORT, &avail);
    if (!avail || n == 1) return 1;
    r = uart_read_bytes(PORT, dst + 1, avail < n - 1 ? avail : n - 1, 0);
    return 1 + (r > 0 ? r : 0);
  }
  int r = uart_read_bytes(PORT, dst, avail < n ? avail : n, 0);
  return r > 0 ? r : 0;
}

size_t write(const uint8_t *src, size_t n, uint32_t timeout_ms) {
  (void)timeout_ms;  // uart_write_bytes ждёт места в кольце TX; линия не останавливается — ПК читает всегда
  lockTx();
  int r = uart_write_bytes(PORT, src, n);
  unlockTx();
  return r > 0 ? r : 0;
}

void lockTx() { xSemaphoreTakeRecursive(s_txMutex, portMAX_DELAY); }
void unlockTx() { xSemaphoreGiveRecursive(s_txMutex); }

uint32_t rxOverflows() { return s_overflows; }

RxStats takeStats(bool resetPeak) {
  drainEvents();
  RxStats r = s_stats;
  if (resetPeak) s_stats.ringPeak = 0;
  return r;
}

}  // namespace UartLink
