// ============================================================
// USB Serial/JTAG как Stream — прямое чтение FIFO через LL, без прерываний.
//
// Зачем: Arduino HWCDC в ISR кладёт приём в очередь FreeRTOS по 1 байту и
// выбрасывает байты при переполнении (HWCDC.cpp: xQueueSendFromISR в цикле),
// т.е. ~160 КБ/с и потери. Здесь FIFO читается только когда приложение готово
// принять данные: пока FIFO не вычитан, железо отвечает хосту NAK — это и есть
// управление потоком, данные не теряются.
//
// Ограничения: не использовать вместе с HWCDC / usb_serial_jtag_driver
// (не вызывать HWCDC::begin()); опрос — из одной задачи.
// ============================================================
#pragma once

#include <Arduino.h>
#include <hal/usb_serial_jtag_ll.h>

class UsbJtagStream : public Stream {
 public:
  // Сколько байт можно прочитать без ожидания (из уже вычитанного пакета)
  int available() override {
    fill();
    return (int)(_len - _pos);
  }

  int read() override {
    fill();
    return _pos < _len ? _buf[_pos++] : -1;
  }

  int peek() override {
    fill();
    return _pos < _len ? _buf[_pos] : -1;
  }

  // Массовое чтение: отдаёт остаток текущего пакета, затем читает FIFO напрямую
  size_t readBytes(uint8_t *dst, size_t n) {
    size_t got = 0;
    while (got < n) {
      if (_pos < _len) {
        size_t k = min(n - got, (size_t)(_len - _pos));
        memcpy(dst + got, _buf + _pos, k);
        _pos += k;
        got += k;
        continue;
      }
      if (!usb_serial_jtag_ll_rxfifo_data_available()) break;
      size_t k = min(n - got, (size_t)64);
      got += usb_serial_jtag_ll_read_rxfifo(dst + got, k);
    }
    return got;
  }
  size_t readBytes(char *dst, size_t n) override { return readBytes((uint8_t *)dst, n); }

  size_t write(uint8_t c) override { return write(&c, 1); }

  // Запись с ожиданием места в TX FIFO (таймаут — если хост не читает порт)
  size_t write(const uint8_t *src, size_t n) override {
    size_t done = 0;
    uint32_t t0 = millis();
    while (done < n) {
      if (usb_serial_jtag_ll_txfifo_writable()) {
        done += usb_serial_jtag_ll_write_txfifo(src + done, n - done);
        t0 = millis();
      } else {
        usb_serial_jtag_ll_txfifo_flush();
        if (millis() - t0 > _txTimeoutMs) break;
      }
    }
    usb_serial_jtag_ll_txfifo_flush();
    return done;
  }

  void flush() override { usb_serial_jtag_ll_txfifo_flush(); }

  void setTxTimeoutMs(uint32_t ms) { _txTimeoutMs = ms; }

 private:
  void fill() {
    if (_pos < _len || !usb_serial_jtag_ll_rxfifo_data_available()) return;
    _len = usb_serial_jtag_ll_read_rxfifo(_buf, sizeof(_buf));
    _pos = 0;
  }

  uint8_t _buf[64];
  uint32_t _len = 0, _pos = 0;
  uint32_t _txTimeoutMs = 100;
};
