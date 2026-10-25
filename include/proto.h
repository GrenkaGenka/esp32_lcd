// ============================================================
// Протокол ESPD v1: ПК <-> ESP32-C6 (PLAN.md, раздел 3.2)
// Пара на ПК: host/espdisp/proto.py — менять синхронно!
//
// Пакет = PktHdr (16 Б) + payload[len] + CRC32 (4 Б, zlib/IEEE, по hdr+payload)
// На последовательном канале: COBS(пакет) + 0x00 — разделитель, ресинхронизация по нулю.
// По UDP: один пакет = одна датаграмма (без COBS). FRAME больше ESPD_UDP_FRAG режется на фрагменты:
//   frag_idx/frag_cnt, payload каждого (кроме последнего) ровно ESPD_UDP_FRAG байт,
//   смещение = frag_idx * ESPD_UDP_FRAG; x/y/w/h/enc одинаковые во всех фрагментах.
// Все поля little-endian.
// ============================================================
#pragma once

#include <stdint.h>

#define ESPD_MAGIC0 'E'
#define ESPD_MAGIC1 'D'
#define ESPD_VERSION 1

enum EspdType : uint8_t {
  ESPD_HELLO = 1,   // ПК -> ESP: запрос CAPS
  ESPD_CAPS = 2,    // ESP -> ПК: EspdCaps
  ESPD_FRAME = 3,   // ПК -> ESP: область кадра (x, y, w, h, enc), payload — пиксели
  ESPD_ACK = 4,     // ESP -> ПК: EspdAck по каждому FRAME
  ESPD_STATS = 5,   // ESP -> ПК: EspdStats раз в секунду
  ESPD_CONFIG = 6,  // ПК -> ESP: EspdConfig, в ответ CAPS
  ESPD_PING = 7,    // ПК -> ESP: payload возвращается в PONG
  ESPD_PONG = 8,
};

enum EspdEnc : uint8_t {
  ESPD_ENC_RAW565 = 0,  // RGB565 big-endian, w*h*2 байт
  ESPD_ENC_JPEG = 1,    // baseline JPEG ровно w×h
};

enum EspdAckStatus : uint8_t {
  ESPD_ACK_OK = 0,
  ESPD_ACK_DECODE_ERROR = 1,  // кадр повреждён / не тот размер
  ESPD_ACK_DROPPED = 2,       // пришёл более свежий кадр — этот не показан
};

#pragma pack(push, 1)
struct EspdHdr {
  uint8_t magic[2];
  uint8_t version;
  uint8_t type;      // EspdType
  uint16_t frame_id;
  uint8_t frag_idx;  // фрагментация (для UDP); по USB всегда 0/1
  uint8_t frag_cnt;
  uint8_t x, y, w, h;  // ≤ 162 — помещается в uint8
  uint8_t enc;         // EspdEnc
  uint8_t flags;
  uint16_t len;  // длина payload
};

struct EspdCaps {
  uint16_t width, height;  // текущий размер с учётом поворота
  uint8_t rotation;
  uint8_t enc_mask;    // 1 << EspdEnc
  uint8_t rx_buffers;  // сколько кадров устройство может держать
  uint8_t reserved;
  uint32_t max_payload;
  char profile[24];
  char firmware[16];
};

struct EspdAck {
  uint16_t frame_id;
  uint8_t status;     // EspdAckStatus
  uint8_t free_bufs;  // свободных приёмных буферов после этого кадра
  uint32_t decode_us; // декод + вывод на дисплей
};

struct EspdStats {
  uint32_t uptime_ms;
  uint32_t frames_shown;
  uint32_t frames_dropped;  // вытеснены более свежими / нет буфера
  uint32_t crc_errors;
  uint32_t framing_errors;  // COBS / длина / magic
  uint32_t rx_bytes;        // за всё время
  uint32_t free_heap;
  uint16_t fps_x100;        // показанных кадров/с за последнюю секунду ×100
  uint16_t udp_lost;        // UDP: кадров, собранных не полностью (потеря фрагмента), с переполнением
};

struct EspdConfig {
  uint8_t rotation;  // 0..3
  uint8_t reserved[3];
};
#pragma pack(pop)

static_assert(sizeof(EspdHdr) == 16, "EspdHdr must be 16 bytes");

static constexpr uint32_t ESPD_CRC_SIZE = 4;
// Максимальный payload: полный кадр GRAM ST7735 132×162 RGB565
static constexpr uint32_t ESPD_MAX_PAYLOAD = 132 * 162 * 2;
static constexpr uint32_t ESPD_MAX_PACKET = sizeof(EspdHdr) + ESPD_MAX_PAYLOAD + ESPD_CRC_SIZE;

// UDP: порт устройства и размер фрагмента (16 + 1400 + 4 = 1420 Б — без IP-фрагментации при MTU 1500)
static constexpr uint16_t ESPD_UDP_PORT = 5005;
static constexpr uint16_t ESPD_UDP_FRAG = 1400;
