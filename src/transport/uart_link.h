// ============================================================
// UART0 (USB-UART мост на плате, например CP2102): канал данных с ПК вместо USB Serial/JTAG
// Тот же интерфейс, что у UsbJtagLink — espdisp выбирает канал при сборке.
//
// Драйвер ESP-IDF: прерывание перекладывает FIFO (128 Б) в кольцевой буфер rx_buf.
// Аппаратного управления потоком на DevKit нет (выведены только TX/RX): данные теряются,
// если кольцо переполнено — его размер должен покрывать паузы задачи приёма. CRC пакета это ловит.
// UART0 занят каналом: логи — в другой UART (см. espdisp_main.cpp).
// ============================================================
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace UartLink {

// baud — скорость UART0 (у ПК та же: host --baud), rx_buf — размер кольцевого буфера приёма, байт
bool begin(uint32_t baud, size_t rx_buf = 16384);

// Читает до n байт, ждёт первого байта не дольше timeout_ms. Возвращает число байт.
size_t read(uint8_t *dst, size_t n, uint32_t timeout_ms);

// Пишет n байт (с мьютексом — можно из разных задач). Возвращает записанное.
size_t write(const uint8_t *src, size_t n, uint32_t timeout_ms = 50);

// Взять/отдать мьютекс записи, чтобы отправить пакет несколькими write() целиком
void lockTx();
void unlockTx();

// Сколько раз кольцо приёма переполнялось (данные потеряны) — диагностика
uint32_t rxOverflows();

// Диагностика приёма. Накопительные счётчики — с begin(); ringPeak — пик байт в кольце с прошлого takeStats(true).
// Вызывать из той же задачи, что read() (rx_task): счётчики обновляет read()
struct RxStats {
  uint32_t fifoOvf;   // переполнение FIFO 128 Б: прерывание не успело — байты потеряны
  uint32_t ringFull;  // кольцо приёма полно: rx_task не читал — байты потеряны
  uint32_t lineErr;   // ошибки кадра / чётности / break на линии (скорость не сошлась, помехи)
  uint32_t ringPeak;
};
RxStats takeStats(bool resetPeak);

}  // namespace UartLink
