// ============================================================
// TFT ST7735 Minimal Debug — ESP32-C3 SuperMini
// Подключение:
//   Дисплей  -> ESP32-C3 GPIO (те же номера, что на ESP32-C6-DevKitC-1)
//   SCL/SCK  -> GPIO 6
//   SDA/MOSI -> GPIO 7
//   RES/RST  -> GPIO 3
//   DC/A0    -> GPIO 4
//   CS       -> GPIO 10   (GPIO18/19 = USB D-/D+, на гребёнку SuperMini не выведены)
//   BL/LED   -> VCC напрямую (управление недоступно на этом модуле)
//   VCC      -> 3.3V
//   GND      -> GND
// ============================================================

#include <Arduino.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7735.h>
#include <SPI.h>

// --- Пины ---
#define TFT_SCK   6
#define TFT_MOSI  7
#define TFT_RST   3
#define TFT_DC    4
#define TFT_CS    10

// --- Вариант 1: Аппаратный SPI (быстрый) ---
// Требует явного SPI.begin() перед initR()
Adafruit_ST7735 tft = Adafruit_ST7735(TFT_CS, TFT_DC, TFT_RST);

// --- Вариант 2: Программный SPI (медленный, но надёжный для отладки) ---
// Раскомментируй эту строку и закомментируй строку выше если аппаратный не работает:
// Adafruit_ST7735 tft = Adafruit_ST7735(TFT_CS, TFT_DC, TFT_MOSI, TFT_SCK, TFT_RST);

// Цвета для циклического переключения
const uint16_t COLORS[] = {
  ST77XX_RED,
  ST77XX_GREEN,
  ST77XX_BLUE,
  ST77XX_YELLOW,
  ST77XX_CYAN,
  ST77XX_MAGENTA,
};
const uint8_t NUM_COLORS = sizeof(COLORS) / sizeof(COLORS[0]);
uint8_t colorIndex = 0;

void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println("\n=== ST7735 TFT Debug Start ===");

  // Явная инициализация SPI2 с нужными пинами (обязательно для ESP32-C3/C6!)
  SPI.begin(TFT_SCK, -1, TFT_MOSI, TFT_CS);  // SCK, MISO(нет), MOSI, SS

  // Сброс дисплея вручную (дополнительная надёжность)
  pinMode(TFT_RST, OUTPUT);
  digitalWrite(TFT_RST, LOW);
  delay(100);
  digitalWrite(TFT_RST, HIGH);
  delay(100);

  // Инициализация дисплея
  // INITR_BLACKTAB  — 128x160, чёрная рамка (попробуй первым)
  // INITR_GREENTAB  — 128x160, зелёная рамка
  // INITR_144GREENTAB — 128x128
  tft.initR(INITR_BLACKTAB);
  tft.setRotation(0);  // 0=портрет

  Serial.printf("Дисплей инициализирован: %d x %d\n", tft.width(), tft.height());

  // Тест: залить чёрным — если экран стал чёрным, SPI работает!
  tft.fillScreen(ST77XX_BLACK);
  delay(300);

  // Приветствие
  tft.fillScreen(ST77XX_BLUE);
  tft.setTextColor(ST77XX_WHITE);
  tft.setTextSize(1);
  tft.setCursor(5, 10);
  tft.println("ST7735 OK!");
  tft.setCursor(5, 25);
  tft.println("ESP32-C3");
  tft.setCursor(5, 40);
  tft.setTextColor(ST77XX_YELLOW);
  tft.println("Debug Mode");

  // Увеличить скорость SPI до максимума ST7735 (27 МГц)
  // Ставить после initR(), не до!
  tft.setSPISpeed(27000000);

  Serial.printf("SPI speed set to 27 MHz\n");
  Serial.println("Setup done. Blink loop starting...");
  delay(2000);
}

uint32_t frameCount = 0;
uint32_t lastFpsTime = 0;

void loop() {
  uint32_t t0 = millis();

  uint16_t color = COLORS[colorIndex];
  colorIndex = (colorIndex + 1) % NUM_COLORS;

  tft.fillScreen(color);
  tft.setTextColor(ST77XX_BLACK);
  tft.setTextSize(2);
  tft.setCursor(5, tft.height() / 2 - 8);
  tft.printf("#%d", colorIndex);

  frameCount++;

  // Вывод FPS каждую секунду в Serial
  uint32_t now = millis();
  if (now - lastFpsTime >= 1000) {
    Serial.printf("FPS: %lu  |  Frame: %lu  |  Frame time: %lums\n",
                  frameCount, frameCount, now - t0);
    frameCount = 0;
    lastFpsTime = now;
  }

  delay(500);
}
