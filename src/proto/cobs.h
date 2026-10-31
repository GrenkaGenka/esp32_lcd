// ============================================================
// COBS: потоковый декодер и кодер (Consistent Overhead Byte Stuffing)
// Пакет на проводе: COBS(data) + 0x00. Ноль внутри данных не встречается,
// поэтому после любого мусора приёмник синхронизируется на следующем 0x00.
// Портируемый C++ без зависимостей от Arduino.
// ============================================================
#pragma once

#include <stddef.h>
#include <stdint.h>

class CobsDecoder {
 public:
  enum Result { NONE, PACKET, ERROR };

  void setBuffer(uint8_t *buf, size_t cap) {
    _out = buf;
    _cap = cap;
    reset();
  }

  void reset() {
    _len = 0;
    _remaining = 0;
    _zeroPending = false;
    _overflow = false;
    _started = false;
  }

  // Подать один байт. PACKET — в буфере готов пакет длиной length();
  // ERROR — пакет битый (обрезан/не влез), декодер уже сброшен.
  Result feed(uint8_t b) {
    if (b == 0) {
      bool ok = _started && _remaining == 0 && !_overflow && _len > 0;
      size_t len = _len;
      reset();
      _lastLen = len;
      if (ok) return PACKET;
      return len || _started ? ERROR : NONE;  // пустые разделители подряд — не ошибка
    }
    _started = true;
    if (_remaining == 0) {  // кодовый байт
      if (_zeroPending) put(0);
      _remaining = b - 1;
      _zeroPending = (b != 0xFF);
    } else {
      put(b);
      _remaining--;
    }
    return NONE;
  }

  size_t length() const { return _lastLen; }

  // Между пакетами (после разделителя, байт следующего ещё не было): буфер можно заменить
  bool idle() const { return !_started; }

 private:
  void put(uint8_t b) {
    if (_len < _cap) _out[_len++] = b;
    else _overflow = true;
  }

  uint8_t *_out = nullptr;
  size_t _cap = 0, _len = 0, _lastLen = 0;
  uint8_t _remaining = 0;
  bool _zeroPending = false, _overflow = false, _started = false;
};

// Кодирует src[n] в dst; возвращает длину без завершающего 0x00.
// dst должен вмещать n + n/254 + 2 байт.
static inline size_t cobsEncode(const uint8_t *src, size_t n, uint8_t *dst) {
  size_t codePos = 0, out = 1;
  uint8_t code = 1;
  for (size_t i = 0; i < n; i++) {
    if (src[i] == 0) {
      dst[codePos] = code;
      codePos = out++;
      code = 1;
    } else {
      dst[out++] = src[i];
      if (++code == 0xFF) {
        dst[codePos] = code;
        codePos = out++;
        code = 1;
      }
    }
  }
  dst[codePos] = code;
  return out;
}
