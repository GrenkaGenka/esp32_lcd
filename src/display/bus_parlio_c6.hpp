// ============================================================
// LovyanGFX: шина 8080 8 бит на PARLIO TX ESP32-C6 (в LovyanGFX 1.2.32 параллельной шины для C6 нет)
//   данные — TXD[0..7], WR — выход тактов PARLIO, CS — сигнал valid (TXD[15]) с инверсией, DC — GPIO.
// Такт PARLIO на C6, по всей видимости, идёт и между передачами: CS через valid активен только пока идут данные,
// поэтому лишние фронты WR панель не принимает. DC меняется только после конца всех передач.
// Длина передачи PARLIO на C6 — кратно 4 байтам: на 1 байте (команда) драйвер IDF 5.5 зависает в
// parlio_tx_do_transaction (`while (!parlio_ll_tx_is_ready)`), а сам предупреждает о «may cause unexpected
// behavior» для длины не кратно 32 бит. Поэтому короткие передачи (< BB_MAX) и хвосты 1–3 байта длинных
// выводятся ногодрыгом: пины на время переключаются матрицей GPIO с PARLIO на регистры GPIO.
// Кэш — два буфера по CACHE_SIZE: пока один уходит по DMA, заполняется второй. Заливка (writeDataRepeat) —
// один буфер с узором, отправленный нужное число раз. writeBytes(use_dma) из памяти DMA — без копии: буфер
// не трогать до wait() (как pushImageDMA в LovyanGFX). Чтения нет (RD на шилде не подключён).
// Конца передачи задача ждёт на семафоре из прерывания конца, а не опросом: ядро у C6 одно, приёму USB нужен CPU.
// ============================================================
#pragma once

#include <sdkconfig.h>
#if defined(CONFIG_IDF_TARGET_ESP32C6)

#define LGFX_USE_V1
#include <LovyanGFX.hpp>

#include <driver/gpio.h>
#include <driver/parlio_tx.h>
#include <esp_heap_caps.h>
#include <esp_memory_utils.h>
#include <esp_rom_gpio.h>
#include <esp_rom_sys.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <soc/gpio_reg.h>
#include <soc/gpio_sig_map.h>

class Bus_ParlioC6 : public lgfx::IBus {
 public:
  struct config_t {
    uint32_t freq_write = 20000000;
    int8_t pin_wr = -1, pin_rs = -1, pin_cs = -1;  // все пины шины < 32: ногодрыг пишет один регистр GPIO
    int8_t pin_data[8] = {-1, -1, -1, -1, -1, -1, -1, -1};
    // Сила выхода данных, WR и CS. На перемычках к шилду сильный фронт звенит: с GPIO_DRIVE_CAP_3 сбои в случайных
    // местах даже на 10 МГц (лишний строб WR), с GPIO_DRIVE_CAP_0 чисто и на 20 МГц
    gpio_drive_cap_t drive = GPIO_DRIVE_CAP_0;
  };

  static constexpr uint32_t SRC_HZ = 240000000;  // PARLIO_CLK_SRC_PLL_F240M
  // Кэш и узор заливки — только для рисования LovyanGFX (кадры JPEG идут из полос tft35_parlio без копии); малые —
  // ради кучи под Wi-Fi в espdisp: заливка экрана — 40 передач вместо 10 (+~0.5 мс)
  static constexpr size_t CACHE_SIZE = 4096;
  static constexpr size_t REPEAT_SIZE = 7680;       // кратно 2, 3 и 4
  static constexpr size_t MAX_CHUNK = 65532;        // PARLIO_LL_TX_MAX_BYTES_PER_FRAME 0xFFFF, кратно 4
  static constexpr size_t QUEUE_DEPTH = 16;
  static constexpr size_t BB_MAX = 64;              // короче — ногодрыгом: команды, параметры, короткие линии

  // Делитель от 240 МГц только целый: 30, 24, 20, 17.14, 15 … МГц. Наибольшая частота <= hz
  static uint32_t realHz(uint32_t hz) {
    uint32_t div = (SRC_HZ + hz - 1) / (hz ? hz : 1);
    if (div < 2) div = 2;
    return SRC_HZ / div;
  }

  const config_t &config(void) const { return _cfg; }
  void config(const config_t &cfg) { _cfg = cfg; }

  lgfx::bus_type_t busType(void) const override { return lgfx::bus_parallel8; }

  bool init(void) override {
    release();
    gpio_config_t io = {};
    io.pin_bit_mask = 1ULL << _cfg.pin_rs;
    io.mode = GPIO_MODE_OUTPUT;
    gpio_config(&io);
    _dc = 1;
    gpio_set_level((gpio_num_t)_cfg.pin_rs, _dc);
    // Таблица ногодрыга: байт -> маска линий данных
    _dataMask = 0;
    for (int c = 0; c < 256; c++) {
      uint32_t m = 0;
      for (int i = 0; i < 8; i++)
        if (c & (1 << i)) m |= 1u << _cfg.pin_data[i];
      _tbl[c] = m;
    }
    _dataMask = _tbl[255];
    _wrMask = 1u << _cfg.pin_wr;
    _csMask = 1u << _cfg.pin_cs;
    for (auto &c : _cache) {
      c = (uint8_t *)heap_caps_malloc(CACHE_SIZE, MALLOC_CAP_DMA);
      if (!c) return false;
    }
    _repeat = (uint8_t *)heap_caps_malloc(REPEAT_SIZE, MALLOC_CAP_DMA);
    if (!_repeat) return false;
    _repeatBytes = 0;
    if (!_doneSem) _doneSem = xSemaphoreCreateBinary();
    if (!_doneSem) return false;
    return createUnit();
  }

  void release(void) override {
    deleteUnit();
    for (auto &c : _cache) {
      heap_caps_free(c);
      c = nullptr;
    }
    heap_caps_free(_repeat);
    _repeat = nullptr;
    for (auto &d : _dmaBuf) {
      heap_caps_free(d.p);
      d = {};
    }
    _idx = 0;
  }

  uint32_t getClock(void) const override { return realHz(_cfg.freq_write); }

  void setClock(uint32_t hz) override {
    if (_cfg.freq_write == hz) return;
    _cfg.freq_write = hz;
    if (_unit) {  // частота задаётся при создании блока
      flush();
      waitAll();
      deleteUnit();
      createUnit();
    }
  }

  void beginTransaction(void) override {}
  void endTransaction(void) override {
    flush();
    waitAll();
  }

  void wait(void) override {
    flush();
    waitAll();
  }
  bool busy(void) const override { return _idx || (int32_t)(_done - _issued) < 0; }

  void initDMA(void) override {}
  void addDMAQueue(const uint8_t *data, uint32_t length) override { writeBytes(data, length, true, true); }
  void execDMAQueue(void) override { flush(); }

  // Два буфера по очереди; отдаём только тот, чья прошлая передача закончилась
  uint8_t *getDMABuffer(uint32_t length) override {
    _dmaFlip ^= 1;
    auto &d = _dmaBuf[_dmaFlip];
    waitSeq(d.seq);
    length = (length + 3) & ~3u;
    if (d.len < length) {
      heap_caps_free(d.p);
      d.p = (uint8_t *)heap_caps_malloc(length, MALLOC_CAP_DMA);
      d.len = d.p ? length : 0;
    }
    return d.p;
  }

  void flush(void) override {
    if (!_idx) return;
    _cacheSeq[_cur] = out(_cache[_cur], _idx);
    _cur ^= 1;
    _idx = 0;
    waitSeq(_cacheSeq[_cur]);  // второй буфер кэша мог ещё уходить
  }

  bool writeCommand(uint32_t data, uint_fast8_t bit_length) override {
    setDc(0);
    put(data, bit_length >> 3);
    return true;
  }

  void writeData(uint32_t data, uint_fast8_t bit_length) override {
    setDc(1);
    put(data, bit_length >> 3);
  }

  void writeDataRepeat(uint32_t data, uint_fast8_t bit_length, uint32_t count) override {
    setDc(1);
    const uint32_t bytes = bit_length >> 3;
    uint32_t total = bytes * count;
    if (total <= 512) {  // короткая линия — в кэш, отдельная передача дороже
      while (count--) put(data, bytes);
      return;
    }
    flush();
    // Узор в буфере повторов: перезаписать, только если цвет другой (и после конца прошлых передач из него)
    const uint32_t pat = data & ((bytes >= 4) ? 0xFFFFFFFFu : ((1u << (bytes * 8)) - 1));
    if (_repeatBytes != bytes || _repeatPat != pat) {
      waitSeq(_repeatSeq);
      for (size_t i = 0; i + bytes <= REPEAT_SIZE; i += bytes)
        for (uint32_t b = 0; b < bytes; b++) _repeat[i + b] = (uint8_t)(pat >> (8 * b));
      _repeatBytes = bytes;
      _repeatPat = pat;
    }
    const size_t step = REPEAT_SIZE - REPEAT_SIZE % bytes;  // каждая порция начинается с начала узора
    while (total) {
      const size_t n = total < step ? total : step;
      _repeatSeq = out(_repeat, n);
      total -= n;
    }
  }

  void writePixels(lgfx::pixelcopy_t *pc, uint32_t length) override {
    setDc(1);
    const uint32_t bytes = pc->dst_bits >> 3;
    uint32_t index = 0;
    while (length) {
      if (_idx & 3) flush();  // fp_copy пишет пиксели целиком — начало буфера кэша выровнено
      uint32_t n = (CACHE_SIZE - _idx) / bytes;
      if (!n) {
        flush();
        continue;
      }
      if (n > length) n = length;
      // fp_copy(dst, index, last): dst[index..last) — сдвигаем dst так, чтобы писать с _idx
      pc->fp_copy(_cache[_cur] + _idx - index * bytes, index, index + n, pc);
      _idx += n * bytes;
      index += n;
      length -= n;
      if (_idx >= CACHE_SIZE) flush();
    }
  }

  void writeBytes(const uint8_t *data, uint32_t length, bool dc, bool use_dma) override {
    setDc(dc);
    if (use_dma && length >= 256 && esp_ptr_dma_capable(data) && !((uintptr_t)data & 3)) {
      flush();
      uint32_t seq = 0;
      while (length) {
        const size_t n = length < MAX_CHUNK ? length : MAX_CHUNK;
        seq = out(data, n);
        data += n;
        length -= n;
      }
      for (auto &d : _dmaBuf)
        if (d.p && data > d.p && data <= d.p + d.len) d.seq = seq;
      return;
    }
    while (length) {
      size_t n = CACHE_SIZE - _idx;
      if (n > length) n = length;
      memcpy(_cache[_cur] + _idx, data, n);
      _idx += n;
      data += n;
      length -= n;
      if (_idx >= CACHE_SIZE) flush();
    }
  }

  void beginRead(void) override {}
  void endRead(void) override {}
  uint32_t readData(uint_fast8_t) override { return 0; }
  bool readBytes(uint8_t *, uint32_t, bool) override { return false; }
  void readPixels(void *, lgfx::pixelcopy_t *, uint32_t) override {}

  // Счётчики для замеров: передач DMA поставлено; выводов ногодрыгом
  uint32_t issued(void) const { return _issued; }
  uint32_t bitbanged(void) const { return _bbCount; }

  // Пауза ногодрыга: повторов записи данных до фронта WR (~25 нс каждая). 1–2 записи не хватило: на шилде
  // фронт 0 -> 1 части линий медленный, MADCTL терял биты MX/MY (зеркальная картинка)
  void setBitbangHold(uint32_t n) { _bbHold = n; }
  uint32_t bitbangHold(void) const { return _bbHold; }

  // Отладка: вызывается в циклах ожидания шины (программный анализатор в tft35c6test, команда sniff)
  void setWaitHook(void (*hook)(void *), void *ctx) {
    _hook = hook;
    _hookCtx = ctx;
  }

 private:
  struct DmaBuf {
    uint8_t *p = nullptr;
    uint32_t len = 0;
    uint32_t seq = 0;
  };

  bool createUnit(void) {
    parlio_tx_unit_config_t c = {};
    c.clk_src = PARLIO_CLK_SRC_DEFAULT;
    c.clk_in_gpio_num = GPIO_NUM_NC;
    c.output_clk_freq_hz = realHz(_cfg.freq_write);
    _tailUs = 1 + 3000000 / c.output_clk_freq_hz;
    c.data_width = 8;
    for (int i = 0; i < PARLIO_TX_UNIT_MAX_DATA_WIDTH; i++)
      c.data_gpio_nums[i] = i < 8 ? (gpio_num_t)_cfg.pin_data[i] : GPIO_NUM_NC;
    c.clk_out_gpio_num = (gpio_num_t)_cfg.pin_wr;
    c.valid_gpio_num = (gpio_num_t)_cfg.pin_cs;
    c.trans_queue_depth = QUEUE_DEPTH;
    c.max_transfer_size = MAX_CHUNK;
    c.shift_edge = PARLIO_SHIFT_EDGE_NEG;  // данные — по спаду WR, панель защёлкивает по фронту
    c.bit_pack_order = PARLIO_BIT_PACK_ORDER_LSB;
    c.flags.invert_valid_out = 1;  // CS активен низким
    esp_err_t e = parlio_new_tx_unit(&c, &_unit);
    if (e != ESP_OK) {
      esp_rom_printf("[parlio] new_tx_unit: %s\n", esp_err_to_name(e));
      _unit = nullptr;
      return false;
    }
    parlio_tx_event_callbacks_t cbs = {};
    cbs.on_trans_done = onDone;
    e = parlio_tx_unit_register_event_callbacks(_unit, &cbs, this);
    if (e == ESP_OK) e = parlio_tx_unit_enable(_unit);
    if (e != ESP_OK) {
      esp_rom_printf("[parlio] callbacks/enable: %s\n", esp_err_to_name(e));
      return false;
    }
    _done = _issued;
    // Выход разрешён и для ногодрыга (сигнал SIG_GPIO_OUT_IDX берёт разрешение из GPIO_ENABLE)
    REG_WRITE(GPIO_ENABLE_W1TS_REG, _dataMask | _wrMask | _csMask);
    for (int8_t p : _cfg.pin_data) gpio_set_drive_capability((gpio_num_t)p, _cfg.drive);
    gpio_set_drive_capability((gpio_num_t)_cfg.pin_wr, _cfg.drive);
    gpio_set_drive_capability((gpio_num_t)_cfg.pin_cs, _cfg.drive);
    return true;
  }

  void deleteUnit(void) {
    if (!_unit) return;
    parlio_tx_unit_wait_all_done(_unit, 1000);
    parlio_tx_unit_disable(_unit);
    parlio_del_tx_unit(_unit);
    _unit = nullptr;
  }

  static bool IRAM_ATTR onDone(parlio_tx_unit_handle_t, const parlio_tx_done_event_data_t *, void *ctx) {
    auto *self = (Bus_ParlioC6 *)ctx;
    self->_done = self->_done + 1;  // пишет только ISR; счётчик — до выдачи семафора
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(self->_doneSem, &woken);
    return woken == pdTRUE;
  }

  // Вывод n байт: кратная 4 часть (если n >= BB_MAX) — DMA, остальное — ногодрыгом после конца DMA.
  // p выровнен на 4. Возвращает номер последней передачи DMA — для ожидания конкретного буфера
  uint32_t out(const uint8_t *p, size_t n) {
    const size_t body = n >= BB_MAX ? (n & ~(size_t)3) : 0;
    uint32_t seq = _issued;
    if (body) seq = send(p, body);
    if (n > body) {
      waitIdle();
      bitbang(p + body, n - body);
    }
    return seq;
  }

  // Передачи не ставятся в очередь: следующую драйвер запустил бы прямо из прерывания конца предыдущей,
  // а запуск сбрасывает такт и FIFO — пропадает фронт WR последнего байта (замер sniff на 5 кГц: 255 байт из 256,
  // поток после стыка сдвинут на байт — зелёные полосы). Поэтому — только после конца прошлой и паузы waitIdle
  uint32_t send(const void *p, size_t n) {
    waitIdle();
    parlio_transmit_config_t t = {};
    t.idle_value = 0;
    const esp_err_t e = parlio_tx_unit_transmit(_unit, p, n * 8, &t);
    if (e != ESP_OK) {  // передачи не будет: не ждать её конца
      esp_rom_printf("[parlio] transmit %u B: %s\n", (unsigned)n, esp_err_to_name(e));
      return _issued;
    }
    return ++_issued;
  }

  // Шина свободна (waitAll). Пины данных, WR и CS — на регистры GPIO, байты по одному, затем обратно на PARLIO.
  // ILI9486: tWRL >= 15 нс, tDST >= 10 нс — с запасом на медленные фронты (_bbHold)
  void bitbang(const uint8_t *p, size_t n) {
    ++_bbCount;
    REG_WRITE(GPIO_OUT_W1TS_REG, _wrMask | _csMask);  // WR и CS высокие до переключения матрицы
    for (int i = 0; i < 8; i++) esp_rom_gpio_connect_out_signal(_cfg.pin_data[i], SIG_GPIO_OUT_IDX, false, false);
    esp_rom_gpio_connect_out_signal(_cfg.pin_wr, SIG_GPIO_OUT_IDX, false, false);
    esp_rom_gpio_connect_out_signal(_cfg.pin_cs, SIG_GPIO_OUT_IDX, false, false);
    REG_WRITE(GPIO_OUT_W1TC_REG, _csMask);
    while (n--) {
      const uint32_t v = _tbl[*p++];
      REG_WRITE(GPIO_OUT_W1TC_REG, _dataMask | _wrMask);
      for (uint32_t k = 0; k <= _bbHold; k++) REG_WRITE(GPIO_OUT_W1TS_REG, v);  // повторы — задержка до фронта
      if (_hook) _hook(_hookCtx);  // отладка: WR низкий, данные выставлены
      REG_WRITE(GPIO_OUT_W1TS_REG, _wrMask);
      for (uint32_t k = 0; k < _bbHold / 2; k++) REG_WRITE(GPIO_OUT_W1TS_REG, _wrMask);  // WR высокий, удержание
      if (_hook) _hook(_hookCtx);
    }
    REG_WRITE(GPIO_OUT_W1TS_REG, _csMask);
    for (int i = 0; i < 8; i++) esp_rom_gpio_connect_out_signal(_cfg.pin_data[i], PARL_TX_DATA0_IDX + i, false, false);
    esp_rom_gpio_connect_out_signal(_cfg.pin_wr, PARL_TX_CLK_OUT_IDX, false, false);
    esp_rom_gpio_connect_out_signal(_cfg.pin_cs, PARL_TX_DATA15_IDX, true, false);  // valid, инверсия: CS
  }

 public:  // ожидания — и для вывода кадра полосами (tft35_parlio.hpp)
  // Передача 64 КБ на 20 МГц — 3.3 мс; дольше 100 мс — колбэк конца не пришёл: лог и выход, не зависать.
  // Ожидание блокирует задачу на семафоре конца (лишняя выдача — только лишний круг проверки)
  bool seqDone(uint32_t seq) const { return (int32_t)(_done - seq) >= 0; }
  void waitSeq(uint32_t seq) {
    const int64_t t0 = esp_timer_get_time();
    const bool block = !_hook && xTaskGetSchedulerState() == taskSCHEDULER_RUNNING && !xPortInIsrContext();
    while (!seqDone(seq)) {
      if (_hook) _hook(_hookCtx);
      else if (block) xSemaphoreTake(_doneSem, pdMS_TO_TICKS(20));
      if (esp_timer_get_time() - t0 > (_hook ? 2000000 : 100000)) {
        esp_rom_printf("[parlio] timeout: issued %u done %u wait %u\n", (unsigned)_issued, (unsigned)_done,
                       (unsigned)seq);
        _done = seq;
        return;
      }
    }
  }
  void waitAll(void) { waitSeq(_issued); }

  // Конец передачи + 3 такта шины: колбэк конца может прийти раньше фронта WR последнего байта
  void waitIdle(void) {
    waitAll();
    const int64_t t = esp_timer_get_time() + _tailUs;
    while (esp_timer_get_time() < t)
      if (_hook) _hook(_hookCtx);
  }

 private:
  void setDc(uint_fast8_t level) {
    if (_dc == level) return;
    flush();
    waitIdle();  // DC меняется, только когда на шине ничего не идёт
    _dc = level;
    gpio_set_level((gpio_num_t)_cfg.pin_rs, level);
  }

  void put(uint32_t data, uint32_t bytes) {
    if (_idx + bytes > CACHE_SIZE) flush();
    uint8_t *c = _cache[_cur] + _idx;
    for (uint32_t b = 0; b < bytes; b++, data >>= 8) c[b] = (uint8_t)data;
    _idx += bytes;
  }

  config_t _cfg;
  parlio_tx_unit_handle_t _unit = nullptr;
  uint8_t *_cache[2] = {nullptr, nullptr};
  uint32_t _cacheSeq[2] = {0, 0};
  uint32_t _cur = 0, _idx = 0;
  uint8_t *_repeat = nullptr;
  uint32_t _repeatBytes = 0, _repeatPat = 0, _repeatSeq = 0;
  DmaBuf _dmaBuf[2];
  uint32_t _dmaFlip = 0;
  uint32_t _issued = 0;
  volatile uint32_t _done = 0;
  SemaphoreHandle_t _doneSem = nullptr;
  uint_fast8_t _dc = 1;
  uint32_t _tbl[256];
  uint32_t _dataMask = 0, _wrMask = 0, _csMask = 0;
  uint32_t _bbCount = 0;
  uint32_t _bbHold = 8;
  uint32_t _tailUs = 1;
  void (*_hook)(void *) = nullptr;
  void *_hookCtx = nullptr;
};

#endif  // CONFIG_IDF_TARGET_ESP32C6
