// ============================================================
// Фаза 0 — диагностика окружения и железа ESP32-C3 SuperMini
// Порты:
//   Serial   -> UART0, GPIO21/20 (внешний USB-UART адаптер) — логи
//   usbData  -> нативный USB Serial/JTAG (USB-C платы)    — канал данных
// Команды по любому порту: "info", "ping", "echo <текст>"
// ============================================================

#include <Arduino.h>
#include <HWCDC.h>
#include <esp_chip_info.h>
#include <esp_flash.h>
#include <esp_heap_caps.h>
#include <esp_idf_version.h>
#include <esp_mac.h>
#include <esp_system.h>

#include "board_pins.h"

// При ARDUINO_USB_CDC_ON_BOOT=0 глобального объекта нет — создаём свой
HWCDC usbData;

static const char *resetReasonStr(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_POWERON:   return "POWERON";
    case ESP_RST_EXT:       return "EXT";
    case ESP_RST_SW:        return "SW";
    case ESP_RST_PANIC:     return "PANIC";
    case ESP_RST_INT_WDT:   return "INT_WDT";
    case ESP_RST_TASK_WDT:  return "TASK_WDT";
    case ESP_RST_WDT:       return "WDT";
    case ESP_RST_DEEPSLEEP: return "DEEPSLEEP";
    case ESP_RST_BROWNOUT:  return "BROWNOUT";
    case ESP_RST_USB:       return "USB";
    case ESP_RST_JTAG:      return "JTAG";
    default:                return "OTHER";
  }
}

static void printInfo(Print &out) {
  esp_chip_info_t chip;
  esp_chip_info(&chip);

  uint32_t flashSize = 0;
  esp_flash_get_size(NULL, &flashSize);

  uint8_t mac[6];
  esp_read_mac(mac, ESP_MAC_WIFI_STA);

  out.println("===== DIAG INFO =====");
  out.printf("Chip:        %s rev v%d.%d, cores=%d\n", ESP.getChipModel(),
             chip.revision / 100, chip.revision % 100, chip.cores);
  out.printf("Features:    %s%s%s%s\n",
             (chip.features & CHIP_FEATURE_WIFI_BGN) ? "WiFi " : "",
             (chip.features & CHIP_FEATURE_BLE) ? "BLE " : "",
             (chip.features & CHIP_FEATURE_IEEE802154) ? "802.15.4 " : "",
             (chip.features & CHIP_FEATURE_EMB_PSRAM) ? "EMB_PSRAM" : "");
  out.printf("CPU:         %lu MHz\n", (unsigned long)getCpuFrequencyMhz());
  out.printf("Flash:       %lu MB, %lu MHz, mode=%d\n",
             (unsigned long)(flashSize / (1024 * 1024)),
             (unsigned long)(ESP.getFlashChipSpeed() / 1000000),
             (int)ESP.getFlashChipMode());
  out.printf("PSRAM:       %lu B\n", (unsigned long)ESP.getPsramSize());
  out.printf("Heap:        total=%lu free=%lu min_free=%lu max_block=%lu\n",
             (unsigned long)ESP.getHeapSize(), (unsigned long)ESP.getFreeHeap(),
             (unsigned long)ESP.getMinFreeHeap(), (unsigned long)ESP.getMaxAllocHeap());
  out.printf("DMA-capable: free=%lu max_block=%lu\n",
             (unsigned long)heap_caps_get_free_size(MALLOC_CAP_DMA),
             (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_DMA));
  out.printf("Sketch:      %lu B used, %lu B free\n",
             (unsigned long)ESP.getSketchSize(), (unsigned long)ESP.getFreeSketchSpace());
  out.printf("IDF:         %s\n", esp_get_idf_version());
  out.printf("Arduino:     %d.%d.%d\n", ESP_ARDUINO_VERSION_MAJOR,
             ESP_ARDUINO_VERSION_MINOR, ESP_ARDUINO_VERSION_PATCH);
  out.printf("MAC (STA):   %02X:%02X:%02X:%02X:%02X:%02X\n",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  out.printf("Reset:       %s\n", resetReasonStr(esp_reset_reason()));
  out.printf("USB plugged: %s, CDC open: %s\n",
             HWCDC::isPlugged() ? "yes" : "no", HWCDC::isConnected() ? "yes" : "no");
  out.println("=====================");
}

// Простой построчный разбор команд для каждого порта
struct LineReader {
  char buf[128];
  size_t len = 0;

  // Возвращает true, когда собрана полная строка
  bool feed(Stream &in) {
    while (in.available()) {
      char c = (char)in.read();
      if (c == '\r') continue;
      if (c == '\n') {
        buf[len] = '\0';
        len = 0;
        return true;
      }
      if (len < sizeof(buf) - 1) buf[len++] = c;
    }
    return false;
  }
};

static LineReader uartReader, usbReader;

static void handleCommand(const char *cmd, Print &out, const char *portName) {
  Serial.printf("[cmd] %s: '%s'\n", portName, cmd);
  if (strcmp(cmd, "info") == 0) {
    printInfo(out);
  } else if (strcmp(cmd, "ping") == 0) {
    out.printf("pong %lu\n", (unsigned long)millis());
  } else if (strncmp(cmd, "echo ", 5) == 0) {
    out.println(cmd + 5);
  } else {
    out.println("unknown cmd (info | ping | echo <text>)");
  }
}

void setup() {
  Serial.begin(115200);  // UART0 -> GPIO21/20
  pinMode(PIN_LED, OUTPUT);
  usbData.setRxBufferSize(4096);
  usbData.begin();
  delay(300);

  Serial.println("\n=== DIAG (UART0) ===");
  printInfo(Serial);
  usbData.println("=== DIAG (USB Serial/JTAG) ===");
}

void loop() {
  if (uartReader.feed(Serial)) handleCommand(uartReader.buf, Serial, "UART");
  if (usbReader.feed(usbData)) handleCommand(usbReader.buf, usbData, "USB");

  // Сердцебиение: мигаем синим светодиодом и пишем в оба порта
  static uint32_t lastBeat = 0;
  static uint32_t beat = 0;
  uint32_t now = millis();
  if (now - lastBeat >= 2000) {
    lastBeat = now;
    beat++;
    digitalWrite(PIN_LED, (beat & 1) ? LOW : HIGH);  // горит при LOW
    Serial.printf("[uart] beat=%lu up=%lus heap=%lu\n", (unsigned long)beat,
                  (unsigned long)(now / 1000), (unsigned long)ESP.getFreeHeap());
    if (HWCDC::isConnected())
      usbData.printf("[usb] beat=%lu up=%lus\n", (unsigned long)beat, (unsigned long)(now / 1000));
  }
}
