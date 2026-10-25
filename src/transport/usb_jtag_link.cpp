#include "usb_jtag_link.h"

#include <Arduino.h>
#include <esp_intr_alloc.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/stream_buffer.h>
#include <hal/usb_serial_jtag_ll.h>
#include <soc/interrupts.h>

namespace UsbJtagLink {

static constexpr uint32_t PKT = 64;  // размер bulk-пакета / FIFO

static StreamBufferHandle_t s_rx = nullptr;
static SemaphoreHandle_t s_txMutex = nullptr;
static intr_handle_t s_intr = nullptr;
static volatile bool s_paused = false;
static volatile uint32_t s_pauses = 0;

static void IRAM_ATTR isr(void *) {
  uint32_t st = usb_serial_jtag_ll_get_intsts_mask();
  if (!(st & USB_SERIAL_JTAG_INTR_SERIAL_OUT_RECV_PKT)) return;

  BaseType_t woken = pdFALSE;
  if (xStreamBufferSpacesAvailable(s_rx) < PKT) {
    // Нет места: оставить пакет в FIFO (хост получит NAK) и замолчать до read()
    usb_serial_jtag_ll_disable_intr_mask(USB_SERIAL_JTAG_INTR_SERIAL_OUT_RECV_PKT);
    s_paused = true;
    s_pauses = s_pauses + 1;
    return;
  }
  usb_serial_jtag_ll_clr_intsts_mask(USB_SERIAL_JTAG_INTR_SERIAL_OUT_RECV_PKT);
  uint8_t buf[PKT];
  int n = usb_serial_jtag_ll_read_rxfifo(buf, PKT);
  if (n > 0) xStreamBufferSendFromISR(s_rx, buf, n, &woken);
  if (woken) portYIELD_FROM_ISR();
}

bool begin(size_t rx_buf) {
  if (s_rx) return true;
  // Триггер 1 Б: read() просыпается сразу, ждать полного блока не нужно
  s_rx = xStreamBufferCreate(rx_buf, 1);
  s_txMutex = xSemaphoreCreateRecursiveMutex();
  if (!s_rx || !s_txMutex) return false;
  usb_serial_jtag_ll_disable_intr_mask(USB_SERIAL_JTAG_LL_INTR_MASK);
  usb_serial_jtag_ll_clr_intsts_mask(USB_SERIAL_JTAG_LL_INTR_MASK);
  if (esp_intr_alloc(ETS_USB_SERIAL_JTAG_INTR_SOURCE, ESP_INTR_FLAG_LEVEL1, isr, nullptr, &s_intr) != ESP_OK)
    return false;
  usb_serial_jtag_ll_ena_intr_mask(USB_SERIAL_JTAG_INTR_SERIAL_OUT_RECV_PKT);
  return true;
}

size_t read(uint8_t *dst, size_t n, uint32_t timeout_ms) {
  size_t got = xStreamBufferReceive(s_rx, dst, n, pdMS_TO_TICKS(timeout_ms));
  // Освободили место — снять паузу; если пакет ждёт в FIFO, ISR сработает сразу
  if (s_paused && xStreamBufferSpacesAvailable(s_rx) >= PKT) {
    s_paused = false;
    usb_serial_jtag_ll_ena_intr_mask(USB_SERIAL_JTAG_INTR_SERIAL_OUT_RECV_PKT);
  }
  return got;
}

size_t write(const uint8_t *src, size_t n, uint32_t timeout_ms) {
  lockTx();
  size_t done = 0;
  uint32_t t0 = millis();
  while (done < n) {
    if (usb_serial_jtag_ll_txfifo_writable()) {
      done += usb_serial_jtag_ll_write_txfifo(src + done, n - done);
      t0 = millis();
    } else {
      usb_serial_jtag_ll_txfifo_flush();
      if (millis() - t0 > timeout_ms) break;
      taskYIELD();
    }
  }
  usb_serial_jtag_ll_txfifo_flush();
  unlockTx();
  return done;
}

void lockTx() { xSemaphoreTakeRecursive(s_txMutex, portMAX_DELAY); }
void unlockTx() { xSemaphoreGiveRecursive(s_txMutex); }

uint32_t rxPauses() { return s_pauses; }

}  // namespace UsbJtagLink
